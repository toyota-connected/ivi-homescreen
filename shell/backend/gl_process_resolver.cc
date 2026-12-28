/*
 * Copyright 2020-2022 Toyota Connected North America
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

#include "gl_process_resolver.h"
#include "logging/logging.h"

#include <EGL/egl.h>
#include <dlfcn.h>

#include <cassert>
#include <cstdlib>
#include <cstring>

#include "logging.h"

namespace {
// Whether eglGetProcAddress answers for core GL functions too.  Without EGL 1.5
// or the extension it need not, and may return a stub that does nothing.
bool EglReturnsCoreFunctions() {
  EGLDisplay display = eglGetCurrentDisplay();
  if (display == EGL_NO_DISPLAY) {
    return false;
  }
  const char* version = eglQueryString(display, EGL_VERSION);
  if (version != nullptr) {
    // "1.5 ...", or "1.5".
    char* end = nullptr;
    const long major = std::strtol(version, &end, 10);
    const long minor = *end == '.' ? std::strtol(end + 1, nullptr, 10) : 0;
    if (major > 1 || (major == 1 && minor >= 5)) {
      return true;
    }
  }
  const char* extensions = eglQueryString(display, EGL_EXTENSIONS);
  return extensions != nullptr &&
         std::strstr(extensions, "EGL_KHR_get_all_proc_addresses") != nullptr;
}
}  // namespace

int EglProcessResolver::GetHandle(const std::string& lib, void** out_handle) {
  *out_handle = nullptr;

  const auto handle = dlopen(lib.c_str(), RTLD_LAZY | RTLD_LOCAL);
#if !defined(NDEBUG)
  if (handle) {
    IHS_DEBUG("dlopen: {}", lib);
  }
#endif

  if (handle == nullptr) {
    return -1;
  }

  *out_handle = handle;

  return 1;
}

EglProcessResolver::EglProcessResolver() {
  for (const auto& name : kGlSoNames) {
    void* handle = nullptr;
    if (GetHandle(name, &handle) == 1) {
      m_handles.emplace_back(handle, name);
    } else {
      ihs::log::critical("{}: Library not found", name);
      assert(false);
    }
  }
}

void* EglProcessResolver::process_resolver(const char* name) const {
  if (name == nullptr) {
    ihs::log::error("gl_proc_resolver for nullptr; ignoring");
    return nullptr;
  }

  void* address;

  // First for GL: libGLESv2's own entry points only jump on to these, on every
  // call.
  if (std::strncmp(name, "gl", 2) == 0 && EglReturnsCoreFunctions()) {
    address = reinterpret_cast<void*>(eglGetProcAddress(name));
    if (address) {
      return address;
    }
  }

  for (auto& handle : m_handles) {
    address = dlsym(handle.first, name);
    if (address) {
      IHS_TRACE("{} : {}", name, handle.second);
      return address;
    }
  }
  IHS_TRACE("** eglGetProcAddress({})", name);
  address = reinterpret_cast<void*>(eglGetProcAddress(name));

  if (address) {
    return address;
  }

  ihs::log::error("process_resolver: could not resolve symbol \"{}\"", name);
  return nullptr;
}
