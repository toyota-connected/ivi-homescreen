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
#include <vector>

#include <binary_messenger.h>
#include <encodable_value.h>
#include <method_channel.h>

class FlutterView;
struct OutputReport;

// The ihs/platform method channel (#991): what an app can learn from the
// shell about the host it runs on. Registered on every engine; the
// per-view display methods of #953 and the backlight of #956 join it later.
//
//   getSystemInfo  -> {os: {...}, shell: {...}}   fixed while the shell runs
//   getMemoryInfo  -> {total, available, ...}     a snapshot, in bytes
//   getNetworkInfo -> {interfaces, defaultRoutes, dnsServers}   a snapshot
//   getOutput({viewId}) -> one view's output (#953); viewId defaults to 0
//   getOutputs     -> [every view's output], view 0 first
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
  static constexpr char kEventOutputChanged[] = "outputChanged";

  IhsPlatformHandler(flutter::BinaryMessenger* messenger, FlutterView* view);

  // The replies, built from the host's own files; public for tests.
  [[nodiscard]] static flutter::EncodableMap SystemInfo(
      const FlutterView* view);
  [[nodiscard]] static flutter::EncodableMap MemoryInfo();
  [[nodiscard]] static flutter::EncodableMap NetworkInfo();
  [[nodiscard]] static flutter::EncodableMap OutputMap(const OutputReport& r);

  // Platform thread: tell the app its views' outputs changed.
  void OutputsChanged(const std::vector<OutputReport>& reports) const;

 private:
  std::unique_ptr<flutter::MethodChannel<>> channel_;
  // The view whose engine this channel serves. Null in headless mode.
  FlutterView* view_;
};
