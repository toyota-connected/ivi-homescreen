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

// Watches the order of two calls in this test program: a buffer locked from a
// gbm_surface has to go back before eglDestroySurface, since a driver keeps
// the state gbm_surface_release_buffer touches in the EGL surface. These
// definitions come before the libraries' own, which they call.
//
// Defines functions, so include it from one source file of a program.

#include <EGL/egl.h>
#include <dlfcn.h>
#include <gbm.h>

namespace scanout_order {

// Counts while it lives; without one the calls just pass through.
class Watch {
 public:
  Watch() { active_ = this; }
  ~Watch() { active_ = nullptr; }
  Watch(const Watch&) = delete;
  Watch& operator=(const Watch&) = delete;

  static Watch* Active() { return active_; }

  int returned = 0;       // buffers given back
  int returned_late = 0;  // the same, after an EGL surface was destroyed
  bool surface_gone = false;

 private:
  static inline Watch* active_ = nullptr;
};

}  // namespace scanout_order

extern "C" __attribute__((visibility("default"))) void
gbm_surface_release_buffer(gbm_surface* surface, gbm_bo* bo) {
  if (auto* watch = scanout_order::Watch::Active(); watch != nullptr) {
    ++watch->returned;
    if (watch->surface_gone) {
      // Not passed on: it would touch what the driver has freed.
      ++watch->returned_late;
      return;
    }
  }
  static const auto next =
      reinterpret_cast<decltype(&gbm_surface_release_buffer)>(
          dlsym(RTLD_NEXT, "gbm_surface_release_buffer"));
  next(surface, bo);
}

extern "C" __attribute__((visibility("default"))) EGLBoolean EGLAPIENTRY
eglDestroySurface(EGLDisplay display, EGLSurface surface) {
  static const auto next = reinterpret_cast<decltype(&eglDestroySurface)>(
      dlsym(RTLD_NEXT, "eglDestroySurface"));
  if (auto* watch = scanout_order::Watch::Active(); watch != nullptr) {
    watch->surface_gone = true;
  }
  return next(display, surface);
}
