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

#include <EGL/egl.h>

#include <algorithm>
#include <cctype>
#include <string_view>

namespace ihs::egl {

// Whether the EGL of @p vendor (EGL_VENDOR) destroys, at process exit, the
// gbm_device a display was made from.
//
// The native display belongs to the application, and nothing hands it to EGL
// to destroy. The Vivante EGL destroys it anyway, from an exit handler, so an
// application that destroyed it after eglTerminate -- the order the
// specification allows -- has it destroyed twice, and the second writes into
// freed memory. Seen up to at least driver 6.4.11.p4.
[[nodiscard]] inline bool VendorDestroysGbmDeviceAtExit(
    const std::string_view vendor) {
  constexpr std::string_view kVivante = "vivante";
  return std::search(vendor.begin(), vendor.end(), kVivante.begin(),
                     kVivante.end(), [](const char a, const char b) {
                       return std::tolower(static_cast<unsigned char>(a)) == b;
                     }) != vendor.end();
}

// The same, for an initialized @p display. Ask before eglTerminate: the
// vendor string cannot be read after it.
[[nodiscard]] inline bool DestroysGbmDeviceAtExit(const EGLDisplay display) {
  if (display == EGL_NO_DISPLAY) {
    return false;
  }
  const char* vendor = eglQueryString(display, EGL_VENDOR);
  return vendor != nullptr && VendorDestroysGbmDeviceAtExit(vendor);
}

}  // namespace ihs::egl
