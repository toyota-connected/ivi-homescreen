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

#include "input/cursor_position_sink.h"

namespace homescreen {

class DrmCursor;
class ICursorShapeSink;

// What the DRM seat needs to route input to an additional output's view
// ([[view.output]] entries 2..N) and to show the pointer on it.
struct ViewInput {
  int64_t view_id = 0;
  int32_t width = 0;     // render extent: the mode, turned by the rotation
  int32_t height = 0;    // render extent
  int32_t rotation = 0;  // scanout rotation, degrees
  // One of the two, or neither with the cursor disabled. Both are the
  // backend's.
  DrmCursor* cursor = nullptr;               // on the CRTC's cursor plane
  ICursorPositionSink* gl_cursor = nullptr;  // drawn into the frame
  ICursorShapeSink* shape_sink = nullptr;    // whichever is set
  // Placement in the combined pointer space. With neither set the output goes
  // to the right of the ones already placed.
  std::optional<int32_t> layout_x;
  std::optional<int32_t> layout_y;
  // libinput device-name substring of its touch panel; empty for none.
  std::string touch_device;
};

}  // namespace homescreen
