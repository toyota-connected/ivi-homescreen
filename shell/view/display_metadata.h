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

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

#include <shell/platform/embedder/embedder.h>

namespace homescreen {

// The extent a view resolved for itself, and the surface scale it reports that
// extent at. DRM and software adopt their mode's extent, which is already
// physical, at scale 1; a Wayland window reports logical dimensions plus the
// scale its compositor asked for (#150).
struct ViewExtent {
  int32_t width{0};
  int32_t height{0};
  double scale{1.0};
};

// The id of view 0's display, the one every engine publishes.
//
// Every view's FlutterWindowMetricsEvent.display_id has to carry an id that
// was published. dart:ui's FlutterView.display looks the view's display id up
// in the map built from FlutterEngineNotifyDisplayUpdate and dereferences the
// result with `!`:
//
//     return platformDispatcher._displays[_viewConfiguration.displayId]!;
//
// so a view pointing at an id that was never published throws "Null check
// operator used on a null value" the first time anything asks that view for
// its display -- its refresh rate, for instance. That is latent until some
// package does ask: lottie 3.6.0 started scheduling frames at the composition
// rate rather than every vsync, which made it the first thing to notice that
// we published display 1 and told every view it was on display 0.
//
// Nothing in the embedder API reserves any value here; the two sides simply
// have to agree, so they share this constant instead of each spelling out a
// literal.
inline constexpr FlutterEngineDisplayId kPrimaryDisplayId = 1;

// The display a view of one engine is on. Each output an engine drives is a
// display of its own, so view N's is the one after view 0's by N: distinct
// for every view, and the primary's id unchanged.
[[nodiscard]] constexpr FlutterEngineDisplayId DisplayIdForView(
    const int64_t view_id) {
  return kPrimaryDisplayId + static_cast<FlutterEngineDisplayId>(view_id);
}

// The FlutterEngineDisplay a view reports to a running engine.
//
// @p backend_rate_hz is Backend::RefreshRateHz(): the rate the backend's own
// scanout mode paces to, 0 when it drives no scanout. @p display_rate_hz is
// the display's own figure -- the wl_output refresh on Wayland, a
// construction-time default on DRM and software -- so the backend wins
// wherever it has an answer, which is what #732 turned on.
//
// Shared by the start-up notify and every re-notify after an output change, so
// the two cannot report different shapes for the same view (#760).
//
// @p display_id and @p single_display describe where this display sits among
// those the engine is told about: view 0's alone, by default.
[[nodiscard]] inline FlutterEngineDisplay MakeDisplayMetadata(
    const double backend_rate_hz,
    const double display_rate_hz,
    const ViewExtent extent,
    const double pixel_ratio,
    const FlutterEngineDisplayId display_id = kPrimaryDisplayId,
    const bool single_display = true) {
  FlutterEngineDisplay display{};
  display.struct_size = sizeof(FlutterEngineDisplay);
  display.display_id = display_id;
  display.single_display = single_display;
  display.refresh_rate =
      backend_rate_hz > 0.0 ? backend_rate_hz : display_rate_hz;
  display.width = static_cast<size_t>(
      std::lround(static_cast<double>(extent.width) * extent.scale));
  display.height = static_cast<size_t>(
      std::lround(static_cast<double>(extent.height) * extent.scale));
  display.device_pixel_ratio = pixel_ratio * extent.scale;
  return display;
}

// Whether a reported physical size is really an aspect ratio. Some TVs and
// projectors put 16:9 or 16:10 in the EDID size fields (160x90 mm, say),
// which would read as a tiny, very dense panel: a 1080p display "160x90 mm"
// comes out at 305 dpi. These are the values GNOME's Mutter ignores for the
// same reason, in either orientation.
[[nodiscard]] inline bool IsAspectRatioAsSize(const uint32_t width_mm,
                                              const uint32_t height_mm) {
  const uint32_t w = std::max(width_mm, height_mm);
  const uint32_t h = std::min(width_mm, height_mm);
  return (w == 16 && (h == 9 || h == 10)) ||
         (w == 160 && (h == 90 || h == 100)) ||
         (w == 1600 && (h == 900 || h == 1000));
}

// Densities above this fall back to the default ratio. A size outside the
// aspect-ratio list but far too small for the mode (40x30 mm on a 1080p
// display reads as 1119 dpi) is more likely wrong than real. Some panels are
// really that dense -- a 0.7" 1080p microdisplay is about 3000 dpi, a small
// 4K panel about 800 -- and get the default ratio too, with a log line that
// says the density is why.
inline constexpr double kMaxPlausibleDensityDpi = 600.0;

// An output's pixel density, in pixels per inch, from its mode and the
// physical size it reports, taken along the diagonal so the result does not
// depend on which way the panel is turned -- without judging whether the size
// is believable (OutputDensityDpi does). nullopt when either size is 0.
[[nodiscard]] inline std::optional<double> DiagonalDensityDpi(
    const uint32_t width_px,
    const uint32_t height_px,
    const uint32_t width_mm,
    const uint32_t height_mm) {
  if (width_px == 0 || height_px == 0 || width_mm == 0 || height_mm == 0) {
    return std::nullopt;
  }
  const double diagonal_px =
      std::hypot(static_cast<double>(width_px), static_cast<double>(height_px));
  const double diagonal_in = std::hypot(static_cast<double>(width_mm),
                                        static_cast<double>(height_mm)) /
                             25.4;
  return diagonal_px / diagonal_in;
}

// Why a reported physical size cannot give a density, so a log line can say
// which: none reported, an aspect ratio in place of a size, or a size that
// would put the density above kMaxPlausibleDensityDpi -- a microdisplay or a
// small 4K panel can really be that dense, but the default ratio is the safer
// reading.
enum class PhysicalSizeVerdict { kUsable, kNoSize, kAspectRatio, kTooDense };

[[nodiscard]] inline PhysicalSizeVerdict JudgePhysicalSize(
    const uint32_t width_px,
    const uint32_t height_px,
    const uint32_t width_mm,
    const uint32_t height_mm) {
  const std::optional<double> dpi =
      DiagonalDensityDpi(width_px, height_px, width_mm, height_mm);
  if (!dpi.has_value()) {
    return PhysicalSizeVerdict::kNoSize;
  }
  if (IsAspectRatioAsSize(width_mm, height_mm)) {
    return PhysicalSizeVerdict::kAspectRatio;
  }
  if (*dpi > kMaxPlausibleDensityDpi) {
    return PhysicalSizeVerdict::kTooDense;
  }
  return PhysicalSizeVerdict::kUsable;
}

// An output's pixel density for [view] reference_dpi: DiagonalDensityDpi,
// when JudgePhysicalSize finds the size usable; nullopt otherwise.
[[nodiscard]] inline std::optional<double> OutputDensityDpi(
    const uint32_t width_px,
    const uint32_t height_px,
    const uint32_t width_mm,
    const uint32_t height_mm) {
  if (JudgePhysicalSize(width_px, height_px, width_mm, height_mm) !=
      PhysicalSizeVerdict::kUsable) {
    return std::nullopt;
  }
  return DiagonalDensityDpi(width_px, height_px, width_mm, height_mm);
}

// The pixel ratio [view] reference_dpi asks for: the output's density over
// the reference density, so that a panel of the reference density runs at
// 1.0 and a denser one proportionally larger. Rounded to hundredths, so
// panels of the same density get the same ratio despite the millimeter
// rounding in what they report, and kept within [0.25, 8]. nullopt when the
// density is unknown or the reference is not a positive, finite number.
[[nodiscard]] inline std::optional<double> PixelRatioFromDensity(
    const std::optional<double> density_dpi,
    const double reference_dpi) {
  if (!density_dpi.has_value() || !std::isfinite(reference_dpi) ||
      !(reference_dpi > 0.0) || !std::isfinite(*density_dpi) ||
      !(*density_dpi > 0.0)) {
    return std::nullopt;
  }
  const double ratio = std::round(*density_dpi / reference_dpi * 100.0) / 100.0;
  return std::clamp(ratio, 0.25, 8.0);
}

// The pixel ratio for one output, by the same rules as view 0's: a configured
// [view] pixel_ratio wins; otherwise reference_dpi with that output's density;
// otherwise @p fallback. A reference_dpi the density cannot be judged against
// falls back too.
[[nodiscard]] inline double PixelRatioForOutput(
    const std::optional<double> configured,
    const std::optional<double> reference_dpi,
    const std::optional<double> density_dpi,
    const double fallback) {
  if (configured.has_value()) {
    return *configured;
  }
  if (!reference_dpi.has_value()) {
    return fallback;
  }
  return PixelRatioFromDensity(density_dpi, *reference_dpi).value_or(fallback);
}

}  // namespace homescreen
