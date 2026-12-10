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

#include "platform/homescreen/platform_info.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/in.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

// Older glibc headers (bullseye's 2.31) lack it; the value is the kernel's.
#ifndef ARPHRD_CAN
#define ARPHRD_CAN 280
#endif

namespace ihs::platform_info {

namespace {

// A /proc or /sys file is small; read it whole. Unset if it cannot be read,
// which for some sysfs attributes (carrier on a down link) is the answer.
std::optional<std::string> ReadFile(const std::string& path) {
  std::ifstream in(path);
  if (!in) {
    return std::nullopt;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  if (in.bad()) {
    return std::nullopt;
  }
  return ss.str();
}

std::string_view Trim(std::string_view s) {
  const auto ws = " \t\r\n";
  const auto b = s.find_first_not_of(ws);
  if (b == std::string_view::npos) {
    return {};
  }
  return s.substr(b, s.find_last_not_of(ws) - b + 1);
}

template <typename T>
std::optional<T> ParseInt(std::string_view s, int base = 10) {
  s = Trim(s);
  T v{};
  const auto* end = s.data() + s.size();
  const auto [p, ec] = std::from_chars(s.data(), end, v, base);
  if (ec != std::errc() || p != end) {
    return std::nullopt;
  }
  return v;
}

// Calls @p fn(line) for each line of @p text.
template <typename Fn>
void ForEachLine(std::string_view text, Fn&& fn) {
  while (!text.empty()) {
    const auto nl = text.find('\n');
    fn(text.substr(0, nl));
    if (nl == std::string_view::npos) {
      break;
    }
    text.remove_prefix(nl + 1);
  }
}

// Splits on runs of whitespace.
std::vector<std::string_view> Fields(std::string_view line) {
  std::vector<std::string_view> out;
  size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
      ++i;
    }
    const size_t b = i;
    while (i < line.size() && line[i] != ' ' && line[i] != '\t') {
      ++i;
    }
    if (i > b) {
      out.push_back(line.substr(b, i - b));
    }
  }
  return out;
}

// "MemTotal:  16314880 kB" -> bytes. A line without the kB unit is a count
// (HugePages_Total), not a size, and none of those are read.
void ReadKbFields(
    std::string_view text,
    const std::map<std::string_view, std::optional<uint64_t>*>& want) {
  ForEachLine(text, [&](std::string_view line) {
    const auto colon = line.find(':');
    if (colon == std::string_view::npos) {
      return;
    }
    const auto it = want.find(line.substr(0, colon));
    if (it == want.end()) {
      return;
    }
    const auto f = Fields(line.substr(colon + 1));
    if (f.size() != 2 || f[1] != "kB") {
      return;
    }
    if (const auto kb = ParseInt<uint64_t>(f[0])) {
      *it->second = *kb * 1024;
    }
  });
}

std::string Ipv4FromProcHex(std::string_view hex) {
  // /proc/net/route prints the network-order address as a host integer, so
  // the parsed value is the in_addr as stored, on either endianness.
  const auto v = ParseInt<uint32_t>(hex, 16);
  if (!v) {
    return {};
  }
  in_addr a{};
  a.s_addr = *v;
  char buf[INET_ADDRSTRLEN] = {};
  return inet_ntop(AF_INET, &a, buf, sizeof buf) != nullptr ? buf : "";
}

std::string Ipv6FromProcHex(std::string_view hex) {
  if (hex.size() != 32) {
    return {};
  }
  in6_addr a{};
  for (size_t i = 0; i < 16; ++i) {
    const auto b = ParseInt<uint8_t>(hex.substr(i * 2, 2), 16);
    if (!b) {
      return {};
    }
    a.s6_addr[i] = *b;
  }
  char buf[INET6_ADDRSTRLEN] = {};
  return inet_ntop(AF_INET6, &a, buf, sizeof buf) != nullptr ? buf : "";
}

int PrefixOf(const sockaddr* mask) {
  if (mask == nullptr) {
    return 0;
  }
  int bits = 0;
  if (mask->sa_family == AF_INET) {
    in_addr a{};
    std::memcpy(&a, &reinterpret_cast<const sockaddr_in*>(mask)->sin_addr,
                sizeof a);
    bits = __builtin_popcount(static_cast<uint32_t>(a.s_addr));
  } else if (mask->sa_family == AF_INET6) {
    in6_addr a{};
    std::memcpy(&a, &reinterpret_cast<const sockaddr_in6*>(mask)->sin6_addr,
                sizeof a);
    for (const uint8_t b : a.s6_addr) {
      bits += __builtin_popcount(b);
    }
  }
  return bits;
}

// Addresses of the host's own interfaces, by interface name.
std::map<std::string, std::vector<Address>> HostAddresses() {
  std::map<std::string, std::vector<Address>> out;
  ifaddrs* list = nullptr;
  if (getifaddrs(&list) != 0) {
    return out;
  }
  for (const ifaddrs* i = list; i != nullptr; i = i->ifa_next) {
    if (i->ifa_addr == nullptr || i->ifa_name == nullptr) {
      continue;
    }
    const int family = i->ifa_addr->sa_family;
    char buf[INET6_ADDRSTRLEN] = {};
    const void* src = nullptr;
    if (family == AF_INET) {
      src = &reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr;
    } else if (family == AF_INET6) {
      src = &reinterpret_cast<const sockaddr_in6*>(i->ifa_addr)->sin6_addr;
    } else {
      continue;
    }
    if (inet_ntop(family, src, buf, sizeof buf) == nullptr) {
      continue;
    }
    out[i->ifa_name].push_back(
        {family == AF_INET ? "ipv4" : "ipv6", buf, PrefixOf(i->ifa_netmask)});
  }
  freeifaddrs(list);
  return out;
}

}  // namespace

OsRelease ParseOsRelease(std::string_view text) {
  OsRelease out;
  ForEachLine(text, [&](std::string_view line) {
    line = Trim(line);
    if (line.empty() || line.front() == '#') {
      return;
    }
    const auto eq = line.find('=');
    if (eq == std::string_view::npos) {
      return;
    }
    const auto key = line.substr(0, eq);
    std::string_view value = line.substr(eq + 1);
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') &&
        value.back() == value.front()) {
      value = value.substr(1, value.size() - 2);
    }
    // Undo the shell escapes os-release allows inside double quotes.
    std::string v;
    for (size_t i = 0; i < value.size(); ++i) {
      if (value[i] == '\\' && i + 1 < value.size()) {
        ++i;
      }
      v.push_back(value[i]);
    }
    if (key == "ID") {
      out.id = std::move(v);
    } else if (key == "VERSION_ID") {
      out.version_id = std::move(v);
    } else if (key == "PRETTY_NAME") {
      out.pretty_name = std::move(v);
    }
  });
  return out;
}

OsRelease ReadOsRelease(const std::string& root) {
  for (const char* path : {"/etc/os-release", "/usr/lib/os-release"}) {
    if (const auto text = ReadFile(root + path)) {
      return ParseOsRelease(*text);
    }
  }
  return {};
}

void ParseMeminfo(std::string_view text, MemoryInfo& out) {
  ReadKbFields(text, {{"MemTotal", &out.total},
                      {"MemAvailable", &out.available},
                      {"SwapTotal", &out.swap_total},
                      {"SwapFree", &out.swap_free},
                      {"CmaTotal", &out.cma_total},
                      {"CmaFree", &out.cma_free}});
}

void ParseProcStatus(std::string_view text, MemoryInfo& out) {
  ReadKbFields(text, {{"VmRSS", &out.rss}, {"VmHWM", &out.peak_rss}});
}

MemoryInfo ReadMemoryInfo(const std::string& root) {
  MemoryInfo out;
  if (const auto text = ReadFile(root + "/proc/meminfo")) {
    ParseMeminfo(*text, out);
  }
  if (const auto text = ReadFile(root + "/proc/self/status")) {
    ParseProcStatus(*text, out);
  }
  return out;
}

std::string InterfaceType(const int arphrd, const bool wireless) {
  switch (arphrd) {
    case ARPHRD_ETHER:
      return wireless ? "wireless" : "ethernet";
    case ARPHRD_LOOPBACK:
      return "loopback";
    case ARPHRD_CAN:
      return "can";
    default:
      return "other";
  }
}

std::vector<Route> ParseIpv4DefaultRoutes(std::string_view text) {
  constexpr unsigned kRtfUp = 0x1;
  std::vector<Route> out;
  ForEachLine(text, [&](std::string_view line) {
    // Iface Destination Gateway Flags RefCnt Use Metric Mask ...
    const auto f = Fields(line);
    if (f.size() < 8 || f[0] == "Iface") {
      return;
    }
    const auto dest = ParseInt<uint32_t>(f[1], 16);
    const auto mask = ParseInt<uint32_t>(f[7], 16);
    const auto flags = ParseInt<unsigned>(f[3], 16);
    if (!dest || !mask || !flags || *dest != 0 || *mask != 0 ||
        (*flags & kRtfUp) == 0) {
      return;
    }
    out.push_back({"ipv4", Ipv4FromProcHex(f[2]), std::string(f[0])});
  });
  return out;
}

std::vector<Route> ParseIpv6DefaultRoutes(std::string_view text) {
  const std::string_view kZero("00000000000000000000000000000000");
  std::vector<Route> out;
  ForEachLine(text, [&](std::string_view line) {
    // dest dest_len src src_len next_hop metric refcnt use flags iface
    const auto f = Fields(line);
    if (f.size() < 10 || f[0] != kZero || f[1] != "00" || f[4] == kZero) {
      return;
    }
    out.push_back({"ipv6", Ipv6FromProcHex(f[4]), std::string(f[9])});
  });
  return out;
}

std::vector<std::string> ParseResolvConf(std::string_view text) {
  std::vector<std::string> out;
  ForEachLine(text, [&](std::string_view line) {
    const auto f = Fields(line);
    if (f.size() >= 2 && f[0] == "nameserver") {
      out.emplace_back(f[1]);
    }
  });
  return out;
}

NetworkInfo ReadNetworkInfo(const std::string& root) {
  NetworkInfo out;
  namespace fs = std::filesystem;
  const fs::path net = root + "/sys/class/net";
  auto addresses = root.empty() ? HostAddresses()
                                : std::map<std::string, std::vector<Address>>{};
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(net, ec)) {
    const std::string name = entry.path().filename().string();
    const fs::path dir = net / name;
    Interface itf;
    itf.name = name;
    const auto type = ReadFile((dir / "type").string());
    const bool wireless =
        fs::exists(dir / "wireless", ec) || fs::exists(dir / "phy80211", ec);
    itf.type =
        InterfaceType(type ? ParseInt<int>(*type).value_or(-1) : -1, wireless);
    if (const auto mac = ReadFile((dir / "address").string())) {
      const auto m = Trim(*mac);
      if (!m.empty() && m != "00:00:00:00:00:00") {
        itf.mac = std::string(m);
      }
    }
    if (const auto flags = ReadFile((dir / "flags").string())) {
      std::string_view f = Trim(*flags);
      if (f.substr(0, 2) == "0x") {
        f.remove_prefix(2);
      }
      itf.up = (ParseInt<unsigned>(f, 16).value_or(0) & IFF_UP) != 0;
    }
    if (const auto carrier = ReadFile((dir / "carrier").string())) {
      if (const auto c = ParseInt<int>(*carrier)) {
        itf.carrier = *c != 0;
      }
    }
    if (const auto speed = ReadFile((dir / "speed").string())) {
      if (const auto s = ParseInt<int64_t>(*speed); s && *s > 0) {
        itf.speed_mbps = *s;
      }
    }
    if (const auto mtu = ReadFile((dir / "mtu").string())) {
      itf.mtu = ParseInt<int64_t>(*mtu);
    }
    if (auto it = addresses.find(name); it != addresses.end()) {
      itf.addresses = std::move(it->second);
    }
    out.interfaces.push_back(std::move(itf));
  }
  std::sort(
      out.interfaces.begin(), out.interfaces.end(),
      [](const Interface& a, const Interface& b) { return a.name < b.name; });
  if (const auto text = ReadFile(root + "/proc/net/route")) {
    out.default_routes = ParseIpv4DefaultRoutes(*text);
  }
  if (const auto text = ReadFile(root + "/proc/net/ipv6_route")) {
    for (auto& r : ParseIpv6DefaultRoutes(*text)) {
      out.default_routes.push_back(std::move(r));
    }
  }
  if (const auto text = ReadFile(root + "/etc/resolv.conf")) {
    out.dns_servers = ParseResolvConf(*text);
  }
  return out;
}

}  // namespace ihs::platform_info
