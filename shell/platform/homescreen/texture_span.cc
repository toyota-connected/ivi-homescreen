// Copyright 2026 Toyota Connected North America
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "texture_span.h"

#include <mutex>

#include "flutter_desktop_texture_registrar.h"

bool TextureSpanEnterMake(FlutterDesktopTextureRegistrar* texture_registrar) {
  std::scoped_lock lock(texture_registrar->span_mutex);
  if (texture_registrar->shutting_down.load(std::memory_order_acquire)) {
    return false;
  }
  ++texture_registrar->in_calls;
  return true;
}

void TextureSpanLeaveMake(FlutterDesktopTextureRegistrar* texture_registrar,
                          const bool made_current) {
  {
    std::scoped_lock lock(texture_registrar->span_mutex);
    --texture_registrar->in_calls;
    if (made_current) {
      ++texture_registrar->open_spans;
    }
  }
  texture_registrar->span_cv.notify_all();
}

bool TextureSpanEnterClear(FlutterDesktopTextureRegistrar* texture_registrar) {
  std::scoped_lock lock(texture_registrar->span_mutex);
  if (texture_registrar->shutting_down.load(std::memory_order_acquire) &&
      texture_registrar->open_spans == 0) {
    return false;
  }
  ++texture_registrar->in_calls;
  return true;
}

void TextureSpanLeaveClear(FlutterDesktopTextureRegistrar* texture_registrar) {
  {
    std::scoped_lock lock(texture_registrar->span_mutex);
    --texture_registrar->in_calls;
    if (texture_registrar->open_spans > 0) {
      --texture_registrar->open_spans;
    }
  }
  texture_registrar->span_cv.notify_all();
}

bool TextureWorkBegin(FlutterDesktopTextureRegistrar* texture_registrar) {
  std::scoped_lock lock(texture_registrar->span_mutex);
  if (texture_registrar->shutting_down.load(std::memory_order_acquire)) {
    return false;
  }
  ++texture_registrar->open_spans;
  return true;
}

void TextureWorkEnd(FlutterDesktopTextureRegistrar* texture_registrar) {
  {
    std::scoped_lock lock(texture_registrar->span_mutex);
    if (texture_registrar->open_spans > 0) {
      --texture_registrar->open_spans;
    }
  }
  texture_registrar->span_cv.notify_all();
}

bool BeginTextureShutdown(FlutterDesktopTextureRegistrar* texture_registrar,
                          const std::chrono::milliseconds timeout) {
  std::unique_lock lock(texture_registrar->span_mutex);
  texture_registrar->shutting_down.store(true, std::memory_order_release);
  return texture_registrar->span_cv.wait_for(lock, timeout, [&] {
    return texture_registrar->open_spans == 0 &&
           texture_registrar->in_calls == 0;
  });
}
