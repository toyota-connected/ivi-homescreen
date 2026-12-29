// Copyright 2026 Toyota Connected North America
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "texture_span.h"

#include <algorithm>
#include <mutex>
#include <thread>

#include "flutter_desktop_texture_registrar.h"

bool TextureSpanEnterMake(FlutterDesktopTextureRegistrar* texture_registrar,
                          const std::chrono::milliseconds timeout,
                          bool* timed_out) {
  const auto self = std::this_thread::get_id();
  auto& owner = texture_registrar->context_owner;
  auto& waiters = texture_registrar->context_waiters;
  std::unique_lock lock(texture_registrar->span_mutex);
  // First, before anything is changed: plugin threads still call after
  // shutdown.
  if (texture_registrar->shutting_down.load(std::memory_order_acquire)) {
    if (timed_out != nullptr) {
      *timed_out = false;
    }
    return false;
  }
  // Counted while waiting too: shutdown must not free the registrar under it.
  ++texture_registrar->in_calls;
  if (owner != self) {
    waiters.push_back(self);
  }
  const bool free = texture_registrar->span_cv.wait_for(lock, timeout, [&] {
    return texture_registrar->shutting_down.load(std::memory_order_acquire) ||
           owner == self ||
           (owner == std::thread::id{} && waiters.front() == self);
  });
  if (const auto it = std::find(waiters.begin(), waiters.end(), self);
      it != waiters.end()) {
    waiters.erase(it);
  }
  if (!free ||
      texture_registrar->shutting_down.load(std::memory_order_acquire)) {
    if (timed_out != nullptr) {
      *timed_out = !free;
    }
    --texture_registrar->in_calls;
    // Under the lock: shutdown may free the registrar once it sees the count.
    texture_registrar->span_cv.notify_all();
    return false;
  }
  owner = self;
  return true;
}

void TextureSpanLeaveMake(FlutterDesktopTextureRegistrar* texture_registrar,
                          const bool made_current) {
  std::scoped_lock lock(texture_registrar->span_mutex);
  --texture_registrar->in_calls;
  if (!texture_registrar->context_current) {
    if (made_current) {
      texture_registrar->context_current = true;
      ++texture_registrar->open_spans;
    } else {
      texture_registrar->context_owner = {};
    }
  }
  texture_registrar->span_cv.notify_all();
}

bool TextureSpanEnterClear(FlutterDesktopTextureRegistrar* texture_registrar) {
  std::scoped_lock lock(texture_registrar->span_mutex);
  if (texture_registrar->shutting_down.load(std::memory_order_acquire) &&
      texture_registrar->context_owner != std::this_thread::get_id()) {
    return false;
  }
  ++texture_registrar->in_calls;
  return true;
}

void TextureSpanLeaveClear(FlutterDesktopTextureRegistrar* texture_registrar) {
  std::scoped_lock lock(texture_registrar->span_mutex);
  --texture_registrar->in_calls;
  if (texture_registrar->context_owner == std::this_thread::get_id()) {
    if (texture_registrar->context_current) {
      --texture_registrar->open_spans;
    }
    texture_registrar->context_current = false;
    texture_registrar->context_owner = {};
  }
  texture_registrar->span_cv.notify_all();
}

bool TextureSpanIsMine(FlutterDesktopTextureRegistrar* texture_registrar) {
  std::scoped_lock lock(texture_registrar->span_mutex);
  return texture_registrar->context_current &&
         texture_registrar->context_owner == std::this_thread::get_id();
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
  // Threads waiting for the context give up.
  texture_registrar->span_cv.notify_all();
  return texture_registrar->span_cv.wait_for(lock, timeout, [&] {
    return texture_registrar->open_spans == 0 &&
           texture_registrar->in_calls == 0;
  });
}
