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

#include <memory>
#include <optional>
#include <vector>

#include <binary_messenger.h>
#include <encodable_value.h>
#include <method_channel.h>

#include "platform/homescreen/backlight.h"

class FlutterView;
struct OutputReport;

// The ihs/platform method channel (#991): what an app can learn from the
// shell about the host it runs on, and the display each view is on (#953,
// #956). Registered on every engine.
//
//   getSystemInfo  -> {os: {...}, shell: {...}}   fixed while the shell runs
//   getMemoryInfo  -> {total, available, ...}     a snapshot, in bytes
//   getNetworkInfo -> {interfaces, defaultRoutes, dnsServers}   a snapshot
//   getOutput({viewId}) -> one view's output (#953); viewId defaults to 0
//   getOutputs     -> [every view's output], view 0 first
//   setPixelRatio({viewId, ratio}) -> that view's output, at the new ratio
//   resetPixelRatio({viewId})      -> the same, back at the config's ratio
//
// A ratio the app sets is that view's alone. It wins over [view] pixel_ratio
// and reference_dpi, and outlasts a mode change or hotplug, until reset.
// Its bounds are kMinPixelRatio..kMaxPixelRatio.
//
//   resize({viewId, width, height}) -> null, once asked for
//   resetSize({viewId})             -> the same, back to the config's size
//
// in physical px, 1..kMaxExtent. Neither is done when the reply comes:
// outputChanged reports the size the view got. drm-kms-egl frames view 0 at
// that size on its mode, clamped to it; a Wayland window resizes itself
// unless it is fullscreen or maximized. Otherwise not_supported.
//
//   setBacklight({viewId, level}) -> that view's output, at the new level
//
// An output's report carries backlight: {level, max, writable} when the view
// has one, on the DRM backends: the view on the connector a
// /sys/class/backlight device's sysfs parent is, and, for a device that is no
// connector's, the one view on a panel connector (eDP, LVDS, DSI, DPI). Of
// several, firmware before platform before raw. On Wayland the compositor
// owns the display, and no view has one. The level is read when the report
// is sent, and left as the app set it when the shell exits. writable is false
// once a setBacklight has been refused, until one succeeds.
//
// and sends outputChanged({outputs: [...]}) when what the engine is told about
// a view's display changes: a mode, a hotplug, a pixel ratio.
//
// Keys a host cannot answer are left out rather than sent as null.
class IhsPlatformHandler {
 public:
  static constexpr char kChannelName[] = "ihs/platform";
  static constexpr char kMethodGetSystemInfo[] = "getSystemInfo";
  static constexpr char kMethodGetMemoryInfo[] = "getMemoryInfo";
  static constexpr char kMethodGetNetworkInfo[] = "getNetworkInfo";
  static constexpr char kMethodGetOutput[] = "getOutput";
  static constexpr char kMethodGetOutputs[] = "getOutputs";
  static constexpr char kMethodSetPixelRatio[] = "setPixelRatio";
  static constexpr char kMethodResetPixelRatio[] = "resetPixelRatio";
  static constexpr char kMethodResize[] = "resize";
  static constexpr char kMethodResetSize[] = "resetSize";
  static constexpr int64_t kMaxExtent = 16384;
  static constexpr char kMethodSetBacklight[] = "setBacklight";
  static constexpr char kEventOutputChanged[] = "outputChanged";
  static constexpr double kMinPixelRatio = 0.25;
  static constexpr double kMaxPixelRatio = 8.0;

  IhsPlatformHandler(flutter::BinaryMessenger* messenger, FlutterView* view);

  // The replies, built from the host's own files; public for tests.
  [[nodiscard]] static flutter::EncodableMap SystemInfo(
      const FlutterView* view);
  [[nodiscard]] static flutter::EncodableMap MemoryInfo();
  [[nodiscard]] static flutter::EncodableMap NetworkInfo();
  [[nodiscard]] static flutter::EncodableMap OutputMap(
      const OutputReport& r,
      const std::optional<ihs::backlight::Level>& backlight = std::nullopt);

  // The one view on a panel connector, if there is one, and only when the
  // shell drives the display (@p drm). A backlight that is no connector's
  // goes to it. Public for tests.
  [[nodiscard]] static std::optional<int64_t> BacklightViewId(
      const std::vector<OutputReport>& reports,
      bool drm);

  // The backlight of view @p view_id among @p devices: see
  // ihs::backlight::ForOutput. Public for tests.
  [[nodiscard]] static std::optional<ihs::backlight::Device> BacklightFor(
      int64_t view_id,
      const std::vector<OutputReport>& reports,
      bool drm,
      const std::vector<ihs::backlight::Device>& devices);

  // A setPixelRatio ratio: a finite number within the bounds. Public for
  // tests.
  [[nodiscard]] static bool ValidPixelRatio(double ratio);

  // Platform thread: tell the app its views' outputs changed.
  void OutputsChanged(const std::vector<OutputReport>& reports) const;

 private:
  // The backlight view @p view_id has, if any, given every view's report.
  [[nodiscard]] std::optional<ihs::backlight::Device> BacklightOf(
      int64_t view_id,
      const std::vector<OutputReport>& reports) const;
  // @p device's level, and whether its last set was refused.
  [[nodiscard]] std::optional<ihs::backlight::Level> LevelOf(
      const ihs::backlight::Device& device) const;
  // OutputMap of @p r with its backlight.
  [[nodiscard]] flutter::EncodableMap ReportMap(
      const OutputReport& r,
      const std::vector<OutputReport>& reports) const;
  void SetBacklight(const flutter::MethodCall<>& call,
                    std::unique_ptr<flutter::MethodResult<>> result);
  void Resize(const flutter::MethodCall<>& call,
              std::unique_ptr<flutter::MethodResult<>> result,
              bool reset) const;
  void SetPixelRatio(const flutter::MethodCall<>& call,
                     std::unique_ptr<flutter::MethodResult<>> result,
                     bool reset) const;

  std::unique_ptr<flutter::MethodChannel<>> channel_;
  // The view whose engine this channel serves. Null in headless mode.
  FlutterView* view_;
  // Made on the first setBacklight. Platform thread.
  std::unique_ptr<ihs::backlight::Setter> backlight_setter_;
};
