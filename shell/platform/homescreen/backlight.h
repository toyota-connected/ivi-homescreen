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

#pragma once

// The screen backlight the ihs/platform channel reports and sets (#956): the
// kernel backlight class only, /sys/class/backlight/<dev>. Nothing here runs
// at start-up; the channel asks on demand.

#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ihs::backlight {

struct Device {
  std::string name;  // the sysfs name, e.g. "10-0045"
  std::string path;  // <root>/<name>
  std::string type;  // "firmware" | "platform" | "raw" | as the kernel says
  uint32_t max = 0;  // max_brightness, > 0
  // The DRM connector the device's sysfs parent is ("eDP-1" for
  // .../drm/card0/card0-eDP-1), as a GPU driver's raw backlight has; empty
  // for one that is not a connector's, as firmware (ACPI) and I2C panel
  // backlights are.
  std::string connector;
};

struct Level {
  uint32_t level = 0;
  uint32_t max = 0;
  // False once a set has been refused, until one succeeds; true before any
  // set, since only trying tells (logind can set what the shell's user may
  // not write, and a writable file can still fail, as an I2C error does).
  bool writable = true;
};

// The devices with max_brightness > 0. None is the normal case for an HDMI or
// DP monitor.
std::vector<Device> List(const std::string& root = "/sys/class/backlight");

// The best of @p devices: by type firmware, platform, raw, then any other, the
// order the kernel's ABI document gives, and by name within a type.
std::optional<Device> Best(const std::vector<Device>& devices);

// The best of List(@p root).
std::optional<Device> Find(const std::string& root = "/sys/class/backlight");

// The backlight of the output on connector @p output: the best of the devices
// whose parent is that connector, and, when @p sole_panel (it is the one
// output on a panel connector), of those that are no connector's. A device
// that is another connector's is never it, so two panels each get their own.
// Matched by connector name, not card: two cards with a backlit panel on the
// same connector name get none on either.
std::optional<Device> ForOutput(std::string_view output,
                                bool sole_panel,
                                const std::vector<Device>& devices);

// actual_brightness when the driver has it, else brightness.
std::optional<Level> Read(const Device& device);

// A connector a backlit panel is on: eDP, LVDS, DSI or DPI. The first version
// gives the backlight to the one view on such a connector.
bool IsPanelConnector(std::string_view connector);

// Sets backlight levels: through logind's Session.SetBrightness on the
// shell's own session first, then by writing <dev>/brightness, which works
// where the shell's user may write it (group video on Raspberry Pi OS).
// logind refuses a session with no seat, as one started over ssh or as a
// system service has; after that refusal only sysfs is tried. Platform
// thread only.
class Setter {
 public:
  // @p use_logind false: sysfs only, for tests.
  explicit Setter(bool use_logind = true);
  ~Setter();
  Setter(const Setter&) = delete;
  Setter& operator=(const Setter&) = delete;

  // @p level must be within 0..device.max. False when both ways failed.
  // The first refusal for a device is a warning, the rest debug, so an app
  // retrying, as a brightness slider does, cannot flood the log.
  bool Set(const Device& device, uint32_t level);

  // Whether the last set of @p device was refused.
  [[nodiscard]] bool Refused(const Device& device) const;

 private:
  bool SetThroughLogind(const Device& device, uint32_t level);

  struct Logind;
  // Null once logind is out of the question.
  std::unique_ptr<Logind> logind_;
  // Paths of devices whose last set was refused.
  std::set<std::string> refused_;
};

}  // namespace ihs::backlight
