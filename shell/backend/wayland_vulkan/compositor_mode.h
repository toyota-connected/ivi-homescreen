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

#include <optional>
#include <string_view>

namespace wl_vulkan {

/**
 * @brief How wayland-vulkan presents: through the compositor (Flutter backing
 * stores, one per layer) or through the root surface (one image a frame).
 *
 * Engines before 3.52 cannot turn a Vulkan backing store into an Impeller
 * render target: embedder.cc logs "Unimplemented", "Could not create a surface
 * from an embedder provided render target", and the window stays empty
 * (flutter/flutter#187525, fixed by #193003, first in 3.52.0-0.1.pre).  So
 * under Impeller the compositor is taken only when the engine in use is found
 * to have that code (ihs::vulkan::EngineRendersImpellerIntoStores), as on
 * drm-kms-vulkan.
 */
enum class CompositorMode {
  kAuto,  // the compositor, but the root surface under Impeller on an engine
          // that cannot render it into a backing store
  kOn,    // the compositor, whatever the engine
  kOff,   // the root surface
};

/// "auto", "on" or "off"; unset or empty is auto.  nullopt for anything else.
inline std::optional<CompositorMode> ParseCompositorMode(
    const std::optional<std::string_view> text) {
  if (!text.has_value() || text->empty() || *text == "auto") {
    return CompositorMode::kAuto;
  }
  if (*text == "on") {
    return CompositorMode::kOn;
  }
  if (*text == "off") {
    return CompositorMode::kOff;
  }
  return std::nullopt;
}

/// Whether to hand the engine the compositor.  |built| is BUILD_COMPOSITOR:
/// without it there is nothing to hand over.  |engine_can| is whether the
/// engine renders Impeller into Vulkan backing stores.
inline bool UsesCompositor(const CompositorMode mode,
                           const bool impeller,
                           const bool built,
                           const bool engine_can) {
  if (!built || mode == CompositorMode::kOff) {
    return false;
  }
  return mode == CompositorMode::kOn || !impeller || engine_can;
}

}  // namespace wl_vulkan
