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

#include "backend/drm_kms_egl/gl_cursor.h"

#include <array>

#include "backend/drm_kms_egl/gl_state_guard.h"
#include "logging.h"

namespace homescreen {

namespace {

constexpr char kVertexShader[] =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  v_uv = a_uv;\n"
    "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

constexpr char kFragmentShader[] =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "void main() {\n"
    "  gl_FragColor = texture2D(u_tex, v_uv);\n"
    "}\n";

GLuint CompileShader(const GLenum type, const char* src) {
  const GLuint sh = glCreateShader(type);
  glShaderSource(sh, 1, &src, nullptr);
  glCompileShader(sh);
  GLint ok = GL_FALSE;
  glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
  if (ok != GL_TRUE) {
    char log[512] = {};
    glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
    ihs::log::error("[GlCursor] shader compile failed: {}", log);
    glDeleteShader(sh);
    return 0;
  }
  return sh;
}

}  // namespace

void GlCursor::ApplyShapeToTexture() {
  if (!ApplyPendingShape() || texture_ == 0) {
    return;
  }
  glBindTexture(GL_TEXTURE_2D, texture_);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(w_),
               static_cast<GLsizei>(h_), 0, GL_RGBA, GL_UNSIGNED_BYTE,
               rgba_.data());
  glBindTexture(GL_TEXTURE_2D, 0);
}

bool GlCursor::EnsureGl() {
  if (gl_ready_) {
    return true;
  }
  if (gl_failed_) {
    return false;
  }

  const GLuint vs = CompileShader(GL_VERTEX_SHADER, kVertexShader);
  const GLuint fs = CompileShader(GL_FRAGMENT_SHADER, kFragmentShader);
  if (vs == 0 || fs == 0) {
    if (vs != 0) {
      glDeleteShader(vs);
    }
    if (fs != 0) {
      glDeleteShader(fs);
    }
    gl_failed_ = true;
    return false;
  }

  program_ = glCreateProgram();
  glAttachShader(program_, vs);
  glAttachShader(program_, fs);
  glLinkProgram(program_);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint linked = GL_FALSE;
  glGetProgramiv(program_, GL_LINK_STATUS, &linked);
  if (linked != GL_TRUE) {
    char log[512] = {};
    glGetProgramInfoLog(program_, sizeof(log), nullptr, log);
    ihs::log::error("[GlCursor] program link failed: {}", log);
    glDeleteProgram(program_);
    program_ = 0;
    gl_failed_ = true;
    return false;
  }

  a_pos_ = glGetAttribLocation(program_, "a_pos");
  a_uv_ = glGetAttribLocation(program_, "a_uv");
  u_tex_ = glGetUniformLocation(program_, "u_tex");
  if (a_pos_ < 0 || a_uv_ < 0 || u_tex_ < 0) {
    // A driver that dropped one of these would turn the GLuint casts below
    // into out-of-range attribute indices; bail instead.
    ihs::log::error("[GlCursor] shader attribute/uniform location missing");
    glDeleteProgram(program_);
    program_ = 0;
    gl_failed_ = true;
    return false;
  }

  glGenTextures(1, &texture_);
  glBindTexture(GL_TEXTURE_2D, texture_);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(w_),
               static_cast<GLsizei>(h_), 0, GL_RGBA, GL_UNSIGNED_BYTE,
               rgba_.data());
  glBindTexture(GL_TEXTURE_2D, 0);

  gl_ready_ = true;
  return true;
}

void GlCursor::Draw(const uint32_t fb_w,
                    const uint32_t fb_h,
                    const DisplayRotation* rotation,
                    const GLuint fbo,
                    const bool top_first) {
  if (!Visible()) {
    return;
  }
  if (fb_w == 0 || fb_h == 0 || !EnsureGl()) {
    return;
  }
  ApplyShapeToTexture();

  const auto fw = static_cast<float>(fb_w);
  const auto fh = static_cast<float>(fb_h);
  const auto w = static_cast<float>(w_ * scale_);
  const auto h = static_cast<float>(h_ * scale_);
  const auto x0 = static_cast<float>(x_.load(std::memory_order_relaxed) -
                                     hot_x_ * static_cast<int32_t>(scale_));
  const auto y0 = static_cast<float>(y_.load(std::memory_order_relaxed) -
                                     hot_y_ * static_cast<int32_t>(scale_));
  const float x1 = x0 + w;
  const float y1 = y0 + h;

  // Pixel space (top-left origin, y-down) → NDC. The window framebuffer shows
  // the Flutter scene upright, so top-left pixel (0,0) maps to NDC (-1, +1).
  // A GPU-turned panel takes each corner through the turn first, which turns
  // the quad, and the sprite on it, with the picture.
  auto ndc = [fw, fh, rotation, top_first](const float x, const float y) {
    double px = x;
    double py = y;
    if (rotation != nullptr) {
      rotation->ToPanel(x, y, &px, &py);
    }
    const float down = static_cast<float>(py) / fh * 2.0F - 1.0F;
    return std::array<float, 2>{static_cast<float>(px) / fw * 2.0F - 1.0F,
                                top_first ? down : -down};
  };
  const auto tl = ndc(x0, y0);
  const auto bl = ndc(x0, y1);
  const auto tr = ndc(x1, y0);
  const auto br = ndc(x1, y1);

  // Triangle strip: TL, BL, TR, BR. Texture V=0 is the top (arrow tip row).
  const std::array<float, 16> verts = {
      tl[0], tl[1], 0.0F, 0.0F,  // TL
      bl[0], bl[1], 0.0F, 1.0F,  // BL
      tr[0], tr[1], 1.0F, 0.0F,  // TR
      br[0], br[1], 1.0F, 1.0F,  // BR
  };

  // Put every piece of GL state the draw touches back as the engine left it.
  const ScopedGlState saved({a_pos_, a_uv_});

  // --- our draw ---
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glViewport(0, 0, static_cast<GLsizei>(fb_w), static_cast<GLsizei>(fb_h));
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_CULL_FACE);
  glDisable(GL_STENCIL_TEST);
  glEnable(GL_BLEND);
  glBlendEquation(GL_FUNC_ADD);
  glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);  // premultiplied "over"

  glUseProgram(program_);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, texture_);
  glUniform1i(u_tex_, 0);

  glBindBuffer(GL_ARRAY_BUFFER, 0);  // client-array vertex pointers
  glEnableVertexAttribArray(static_cast<GLuint>(a_pos_));
  glEnableVertexAttribArray(static_cast<GLuint>(a_uv_));
  glVertexAttribPointer(static_cast<GLuint>(a_pos_), 2, GL_FLOAT, GL_FALSE,
                        4 * sizeof(float), verts.data());
  glVertexAttribPointer(static_cast<GLuint>(a_uv_), 2, GL_FLOAT, GL_FALSE,
                        4 * sizeof(float), verts.data() + 2);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void GlCursor::Destroy() {
  if (texture_ != 0) {
    glDeleteTextures(1, &texture_);
    texture_ = 0;
  }
  if (program_ != 0) {
    glDeleteProgram(program_);
    program_ = 0;
  }
  gl_ready_ = false;
}

}  // namespace homescreen
