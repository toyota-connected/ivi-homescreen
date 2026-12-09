/*
 * Copyright 2020 Toyota Connected North America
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

#include <cstdint>
#include <memory>
#include <optional>
#include <variant>

#include <flutter/binary_messenger.h>
#include <flutter/encodable_value.h>
#include <flutter/method_call.h>
#include <flutter/method_channel.h>
#include <flutter/method_result.h>
#include <flutter/standard_method_codec.h>

#include "flutter_homescreen.h"
#include "platform_view_listener.h"

class PlatformViewRegistry;

// The create call's "viewId" (#979): the Flutter view it names, or nullopt
// when it is not a non-negative integer. The standard codec sends an int that
// fits in 32 bits as int32. Inline so a test can reach it without the
// handler's translation unit, which not every test driver links.
[[nodiscard]] inline std::optional<int64_t> CreateViewIdArg(
    const flutter::EncodableValue& value) {
  std::optional<int64_t> id;
  if (const auto* v32 = std::get_if<int32_t>(&value)) {
    id = *v32;
  } else if (const auto* v64 = std::get_if<int64_t>(&value)) {
    id = *v64;
  }
  if (id.has_value() && *id < 0) {
    id.reset();
  }
  return id;
}

// Thin adapter over the flutter/platform_views method channel: it decodes each
// message and forwards to the PlatformViewRegistry, which owns the id->instance
// lifecycle. It holds no view state of its own.
class PlatformViewsHandler {
 public:
  explicit PlatformViewsHandler(flutter::BinaryMessenger* messenger,
                                FlutterDesktopEngineRef engine);

 private:
  // Called when a method is invoked on |channel_|.
  void HandleMethodCall(
      const flutter::MethodCall<flutter::EncodableValue>& method_call,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);

  // Trampolines handed to the generated create dispatch. |context| is the
  // PlatformViewRegistry; a plugin also stores it to call the remove trampoline
  // from its destructor.
  static void PlatformViewAddListener(
      void* context,
      int32_t id,
      const struct platform_view_listener* listener,
      void* listener_context);

  static void PlatformViewRemoveListener(void* context, int32_t id);

  // The MethodChannel used for communication with the Flutter engine.
  std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>> channel_;

  // A reference to the opaque data pointer, if any. Null in headless mode.
  FlutterDesktopEngineRef engine_;

  // Owns the id->instance lifecycle; borrowed from the engine state.
  PlatformViewRegistry* registry_;
};
