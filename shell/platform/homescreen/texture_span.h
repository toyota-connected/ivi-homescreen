// Copyright 2026 Toyota Connected North America
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <chrono>

struct FlutterDesktopTextureRegistrar;

// Make/clear-current accounting for plugin texture threads.  A plugin opens a
// span with a successful FlutterDesktopTextureMakeCurrent and closes it with
// FlutterDesktopTextureClearCurrent.  Teardown calls BeginTextureShutdown so
// no plugin thread still holds a context current when the backend destroys
// EGL.  The counters live in FlutterDesktopTextureRegistrar; these functions
// are the only code that touches them.

// Before the backend's TextureMakeCurrent.  Returns false once shutdown has
// begun; the caller must then not call the backend.
bool TextureSpanEnterMake(FlutterDesktopTextureRegistrar* texture_registrar);

// After the backend's TextureMakeCurrent, with its result.
void TextureSpanLeaveMake(FlutterDesktopTextureRegistrar* texture_registrar,
                          bool made_current);

// Before the backend's TextureClearCurrent.  Returns false only when shutdown
// has begun and no span is open: a clear that closes an open span is always
// allowed, since it is what lets BeginTextureShutdown finish.
bool TextureSpanEnterClear(FlutterDesktopTextureRegistrar* texture_registrar);

// After the backend's TextureClearCurrent.
void TextureSpanLeaveClear(FlutterDesktopTextureRegistrar* texture_registrar);

// A span for GPU work that needs no context made current: a Vulkan upload on
// the shell's device, or GL on a plugin-owned EGL context that shares with
// the shell's.  Begin returns false once shutdown has begun;
// otherwise the span stays open until End, and BeginTextureShutdown waits for
// it, up to its timeout, before the backend destroys the device.
bool TextureWorkBegin(FlutterDesktopTextureRegistrar* texture_registrar);
void TextureWorkEnd(FlutterDesktopTextureRegistrar* texture_registrar);

// Sets shutting_down, so no new span can open, then waits up to |timeout| for
// open spans and make/clear calls in progress to finish.  Returns false if
// some were still open when the timeout ran out.
bool BeginTextureShutdown(FlutterDesktopTextureRegistrar* texture_registrar,
                          std::chrono::milliseconds timeout);
