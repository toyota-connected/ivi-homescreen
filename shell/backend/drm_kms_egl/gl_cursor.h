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

#include <GLES2/gl2.h>

#include "display/cursor_sprite.h"
#include "view/display_rotation.h"

namespace homescreen {

// GL-composited mouse cursor for the drm_kms_egl backend -- the fallback used
// when the display controller exposes no hardware cursor plane (e.g. i.MX
// LCDIF, which has a single primary plane) or no XCursor theme is available.
// The sprite (CursorSprite) is uploaded as a GLES2 texture and drawn as a
// blended quad into the window framebuffer (FBO 0) at the end of each Present,
// on top of the rendered Flutter scene. An additional output's is drawn into
// that output's own scanout buffer (DrmCompositor::PresentOwnComposite).
//
// Threading: as CursorSprite. Draw()/Destroy() run on the rasterizer thread
// with the EGL context current -- Draw() from the backend's Present() just
// before eglSwapBuffers, Destroy() from the backend teardown while the context
// is still current. A queued shape is uploaded on the next Draw().
class GlCursor final : public CursorSprite {
 public:
  GlCursor() = default;
  ~GlCursor() override = default;

  // Rasterizer thread, EGL context current, FBO 0 holding the rendered frame.
  // Composites the cursor over it. No-op until the cursor is visible.
  // @p rotation: FBO 0 is a panel the frame was turned onto on the GPU, so
  // the sprite is turned with it from render to panel space. Null draws it as
  // is, which is also right for a plane rotation applied after FBO 0.
  // @p fbo is drawn into instead of FBO 0 when set; @p top_first says its
  // first row is the picture's top, as in a buffer KMS scans out directly.
  void Draw(uint32_t fb_w,
            uint32_t fb_h,
            const DisplayRotation* rotation = nullptr,
            GLuint fbo = 0,
            bool top_first = false);

  // Whether a frame drawn now shows the cursor. Any thread.
  [[nodiscard]] bool Showing() const { return Visible(); }

  // Rasterizer thread, EGL context current. Release GL objects.
  void Destroy();

 private:
  bool EnsureGl();

  // Take a queued shape and re-upload the GL texture. No-op when none is
  // queued.
  void ApplyShapeToTexture();

  GLuint program_{0};
  GLuint texture_{0};
  GLint a_pos_{-1};
  GLint a_uv_{-1};
  GLint u_tex_{-1};
  bool gl_ready_{false};
  bool gl_failed_{false};
};

}  // namespace homescreen
