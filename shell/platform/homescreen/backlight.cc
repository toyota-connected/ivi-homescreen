/*
 * Copyright 2026 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "platform/homescreen/backlight.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "logging/logging.h"

namespace ihs::backlight {

namespace {

std::optional<std::string> ReadLine(const std::string& path) {
  std::ifstream in(path);
  std::string line;
  if (!in || !std::getline(in, line)) {
    return std::nullopt;
  }
  return line;
}

std::optional<uint32_t> ReadUint(const std::string& path) {
  const auto line = ReadLine(path);
  if (!line.has_value()) {
    return std::nullopt;
  }
  const char* first = line->data();
  const char* last = first + line->size();
  while (last != first && (last[-1] == ' ' || last[-1] == '\n')) {
    --last;
  }
  uint32_t v = 0;
  const auto [end, ec] = std::from_chars(first, last, v);
  if (ec != std::errc() || end != last || first == last) {
    return std::nullopt;
  }
  return v;
}

// The kernel's ABI document: firmware, then platform, then raw.
int TypeRank(const std::string& type) {
  if (type == "firmware") {
    return 0;
  }
  if (type == "platform") {
    return 1;
  }
  if (type == "raw") {
    return 2;
  }
  return 3;
}

// The connector @p device_link is, when it is a DRM connector's directory:
// .../drm/cardN/cardN-<connector>.
std::string ConnectorOf(const std::filesystem::path& device_link) {
  std::error_code ec;
  const auto dir = std::filesystem::canonical(device_link, ec);
  if (ec) {
    return {};
  }
  const std::string base = dir.filename().string();
  const std::string card = dir.parent_path().filename().string();
  if (card.size() < 5 || card.compare(0, 4, "card") != 0 ||
      !std::all_of(card.begin() + 4, card.end(),
                   [](const char c) { return c >= '0' && c <= '9'; }) ||
      dir.parent_path().parent_path().filename() != "drm" ||
      base.size() <= card.size() + 1 ||
      base.compare(0, card.size() + 1, card + "-") != 0) {
    return {};
  }
  return base.substr(card.size() + 1);
}

}  // namespace

std::vector<Device> List(const std::string& root) {
  std::error_code ec;
  std::vector<Device> found;
  for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
    Device d;
    d.name = entry.path().filename().string();
    d.path = entry.path().string();
    const auto max = ReadUint(d.path + "/max_brightness");
    if (!max.has_value() || *max == 0) {
      continue;
    }
    d.max = *max;
    d.type = ReadLine(d.path + "/type").value_or("");
    d.connector = ConnectorOf(entry.path() / "device");
    found.push_back(std::move(d));
  }
  return found;
}

std::optional<Device> Best(const std::vector<Device>& devices) {
  if (devices.empty()) {
    return std::nullopt;
  }
  return *std::min_element(devices.begin(), devices.end(),
                           [](const Device& a, const Device& b) {
                             const int ra = TypeRank(a.type);
                             const int rb = TypeRank(b.type);
                             return ra != rb ? ra < rb : a.name < b.name;
                           });
}

std::optional<Device> Find(const std::string& root) {
  return Best(List(root));
}

std::optional<Device> ForOutput(const std::string_view output,
                                const bool sole_panel,
                                const std::vector<Device>& devices) {
  std::vector<Device> candidates;
  size_t linked = 0;
  for (const auto& d : devices) {
    if (!d.connector.empty() && d.connector == output) {
      candidates.push_back(d);
      ++linked;
    } else if (d.connector.empty() && sole_panel) {
      candidates.push_back(d);
    }
  }
  // Two linked to one name: panels on two cards, and which is this one's
  // needs the card.
  if (output.empty() || linked > 1) {
    return std::nullopt;
  }
  return Best(candidates);
}

std::optional<Level> Read(const Device& device) {
  auto level = ReadUint(device.path + "/actual_brightness");
  if (!level.has_value()) {
    level = ReadUint(device.path + "/brightness");
  }
  if (!level.has_value()) {
    return std::nullopt;
  }
  return Level{std::min(*level, device.max), device.max};
}

bool IsPanelConnector(const std::string_view connector) {
  constexpr std::array<std::string_view, 4> kPrefixes = {"eDP-", "LVDS-",
                                                         "DSI-", "DPI-"};
  return std::any_of(kPrefixes.begin(), kPrefixes.end(),
                     [connector](const std::string_view prefix) {
                       return connector.substr(0, prefix.size()) == prefix;
                     });
}

// libsystemd's sd-bus, opened at run time so the shell needs no build
// dependency on it and runs where it is absent.
struct Setter::Logind {
  // sd_bus_error's public layout.
  struct BusError {
    const char* name;
    const char* message;
    int need_free;
  };
  using OpenSystem = int (*)(void**);
  using CallMethod = int (*)(void*,
                             const char*,
                             const char*,
                             const char*,
                             const char*,
                             BusError*,
                             void**,
                             const char*,
                             ...);
  using SetTimeout = int (*)(void*, uint64_t);
  using ErrorFree = void (*)(BusError*);
  using BusUnref = void* (*)(void*);

  void* lib = nullptr;
  void* bus = nullptr;
  CallMethod call = nullptr;
  ErrorFree error_free = nullptr;
  BusUnref bus_unref = nullptr;

  ~Logind() {
    if (bus != nullptr && bus_unref != nullptr) {
      bus_unref(bus);
    }
    if (lib != nullptr) {
      dlclose(lib);
    }
  }

  // False when sd-bus or the system bus is not there.
  bool Open() {
    lib = dlopen("libsystemd.so.0", RTLD_NOW | RTLD_LOCAL);
    if (lib == nullptr) {
      return false;
    }
    const auto open_system =
        reinterpret_cast<OpenSystem>(dlsym(lib, "sd_bus_open_system"));
    call = reinterpret_cast<CallMethod>(dlsym(lib, "sd_bus_call_method"));
    error_free = reinterpret_cast<ErrorFree>(dlsym(lib, "sd_bus_error_free"));
    bus_unref =
        reinterpret_cast<BusUnref>(dlsym(lib, "sd_bus_flush_close_unref"));
    if (open_system == nullptr || call == nullptr || error_free == nullptr ||
        bus_unref == nullptr || open_system(&bus) < 0) {
      bus = nullptr;
      return false;
    }
    // The platform thread waits on the reply; do not let a stuck logind
    // hold it for sd-bus's default of 25 s. Absent before systemd 240.
    if (const auto set_timeout = reinterpret_cast<SetTimeout>(
            dlsym(lib, "sd_bus_set_method_call_timeout"))) {
      set_timeout(bus, 1'000'000);
    }
    return true;
  }
};

Setter::Setter(const bool use_logind) {
  if (!use_logind) {
    return;
  }
  auto logind = std::make_unique<Logind>();
  if (logind->Open()) {
    logind_ = std::move(logind);
  }
}

Setter::~Setter() = default;

bool Setter::SetThroughLogind(const Device& device, const uint32_t level) {
  if (!logind_) {
    return false;
  }
  Logind::BusError error{};
  const int r =
      logind_->call(logind_->bus, "org.freedesktop.login1",
                    "/org/freedesktop/login1/session/auto",
                    "org.freedesktop.login1.Session", "SetBrightness", &error,
                    nullptr, "ssu", "backlight", device.name.c_str(), level);
  if (r >= 0) {
    logind_->error_free(&error);
    return true;
  }
  // No seat, no session, or no logind: none of which goes away while the
  // shell runs.
  ihs::log::info("[backlight] logind will not set {} ({}); writing sysfs",
                 device.name,
                 error.message != nullptr ? error.message : std::strerror(-r));
  logind_->error_free(&error);
  logind_.reset();
  return false;
}

bool Setter::Refused(const Device& device) const {
  return refused_.count(device.path) != 0;
}

bool Setter::Set(const Device& device, const uint32_t level) {
  if (level > device.max) {
    return false;
  }
  if (SetThroughLogind(device, level)) {
    refused_.erase(device.path);
    return true;
  }
  const std::string path = device.path + "/brightness";
  const char* why = nullptr;
  const int fd = open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
  if (fd < 0) {
    why = std::strerror(errno);
  } else {
    std::array<char, 16> buf{};
    const auto [end, ec] =
        std::to_chars(buf.data(), buf.data() + buf.size(), level);
    const auto len = static_cast<size_t>(end - buf.data());
    const ssize_t n = write(fd, buf.data(), len);
    const int err = errno;
    close(fd);
    if (ec != std::errc() || n != static_cast<ssize_t>(len)) {
      why = n < 0 ? std::strerror(err) : "short write";
    }
  }
  if (why == nullptr) {
    if (refused_.erase(device.path) != 0) {
      ihs::log::info("[backlight] {} takes levels again", path);
    }
    return true;
  }
  if (refused_.insert(device.path).second) {
    ihs::log::warn("[backlight] cannot set {}: {}", path, why);
  } else {
    ihs::log::debug("[backlight] cannot set {}: {}", path, why);
  }
  return false;
}

}  // namespace ihs::backlight
