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

// Which renderer the forwarded engine switches select.
//
// Engine switches are forwarded verbatim to the engine's command_line_argv, so
// the shell learns the active renderer by reading what it passed on rather than
// by asking the engine. Two things need that answer:
//
//   - wayland_egl gates partial repaint on it. Its buffer-age existing-damage
//     query + eglSwapBuffersWithDamageKHR path is correct only under Skia GL,
//     where the engine both consumes existing damage and reports damage back on
//     present. Impeller GLES queries existing damage and advertises
//     partial-repaint support but reports none on present, so feeding it
//     buffer-age-narrowed damage would let it clip against history the
//     presented buffer never preserved. That backend reports a full repaint
//     whenever Impeller is active.
//
//   - drm_kms_vulkan picks its presentation path on it. The embedder cannot
//     turn a Vulkan backing store into an Impeller render target -- embedder.cc
//     logs "Unimplemented" for kFlutterBackingStoreTypeVulkan -- so under
//     Impeller that backend must offer no compositor and present through the
//     root surface instead.
//
// The parse is a pure function, kept in its own header so it is unit testable
// without an engine and reachable from any backend regardless of which others
// are compiled in.

#include <atomic>
#include <string>
#include <string_view>
#include <vector>

// The flutter tool's spelling of --enable-impeller=false (#957).
inline constexpr std::string_view kEngineSwitchNoImpeller =
    "--no-enable-impeller";

// True if the forwarded engine switches request Impeller. Recognizes the bare
// "--enable-impeller" flag and the "--enable-impeller=<value>" form, read as
// the engine reads it: on for an empty value or "true", off for anything else.
// "--no-enable-impeller", the flutter tool's spelling, is off; the engine does
// not know it, so FlutterView passes it on as "--enable-impeller=false". The
// last matching switch wins.
//
// Free function in the global namespace to match the backend factories that
// call it, which are global-namespace.
inline bool EngineSwitchesEnableImpeller(
    const std::vector<std::string>& switches) {
  constexpr std::string_view kKey = "--enable-impeller";
  bool enabled = false;
  for (const auto& s : switches) {
    const std::string_view v(s);
    if (v == kKey) {
      enabled = true;
    } else if (v == kEngineSwitchNoImpeller) {
      enabled = false;
    } else if (v.size() > kKey.size() && v.substr(0, kKey.size()) == kKey &&
               v[kKey.size()] == '=') {
      const std::string_view value = v.substr(kKey.size() + 1);
      enabled = value.empty() || value == "true";
    }
  }
  return enabled;
}

// The renderer the engine was actually started with, recorded once the view has
// assembled the final switch list and readable from anywhere afterwards.
//
// A backend cannot answer this from its own construction arguments: it is built
// before FlutterView::Initialize assembles command_line_argv, and that assembly
// can add switches of its own (headless-egl turns Impeller on there). Callbacks
// like Backend::GetCompositorConfig take no arguments and run later still, so
// they need somewhere to look it up rather than something to be handed.
namespace ihs::engine_switches {

inline std::atomic<bool>& ImpellerActiveStorage() {
  static std::atomic<bool> active{false};
  return active;
}

// Called once per process by the view, after the switch list is final.
inline void SetImpellerActive(const bool active) {
  ImpellerActiveStorage().store(active, std::memory_order_release);
}

// False until the view has recorded the answer, which is the correct reading
// during startup: nothing has asked the engine to run Impeller yet.
[[nodiscard]] inline bool ImpellerActive() {
  return ImpellerActiveStorage().load(std::memory_order_acquire);
}

}  // namespace ihs::engine_switches
