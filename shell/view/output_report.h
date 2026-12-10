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

#include <cstdint>
#include <optional>
#include <string>

// One view's output as ihs/platform getOutput reports it (#953): what Flutter
// was last told about the view's display, plus what the shell knows about the
// output that Flutter does not -- its name, physical size and density, and
// where the pixel ratio came from.
struct OutputReport {
  int64_t view_id = 0;
  // Connector or wl_output name; empty when the shell does not know it.
  std::string output;
  // The extent Flutter was given, in physical pixels.
  uint64_t width_px = 0;
  uint64_t height_px = 0;
  double refresh_hz = 0.0;
  // As the output reports it; 0 when it does not, or the shell does not know.
  uint32_t width_mm = 0;
  uint32_t height_mm = 0;
  // From the physical size, when that is usable (see OutputDensityDpi).
  std::optional<double> density_dpi;
  // The ratio Flutter lays out with: the configured or resolved ratio times
  // output_scale.
  double pixel_ratio = 1.0;
  // A Wayland output's integer buffer scale; 1 elsewhere.
  double output_scale = 1.0;
  // "pixel_ratio" (the config), "reference_dpi" (from the output's density),
  // or "default".
  std::string pixel_ratio_source;

  bool operator==(const OutputReport& o) const {
    return view_id == o.view_id && output == o.output &&
           width_px == o.width_px && height_px == o.height_px &&
           refresh_hz == o.refresh_hz && width_mm == o.width_mm &&
           height_mm == o.height_mm && density_dpi == o.density_dpi &&
           pixel_ratio == o.pixel_ratio && output_scale == o.output_scale &&
           pixel_ratio_source == o.pixel_ratio_source;
  }
  bool operator!=(const OutputReport& o) const { return !(*this == o); }
};
