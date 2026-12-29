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
//
// The backend has one texture context for all plugins, and EGL lets one thread
// at a time have it current.  A span therefore belongs to its thread, and
// another thread's make waits for the clear.  Do not wait for another thread
// between the two calls: it may be the one waiting here.

// How long a make waits for another thread's span.  Setting up a video builds
// shaders in one, which takes a slow board a few hundred milliseconds.
inline constexpr std::chrono::milliseconds kTextureContextWait{1000};

// Before the backend's TextureMakeCurrent.  Waits up to |timeout| for another
// thread's span to close.  Returns false if it did not, which |timed_out|
// reports, or once shutdown has begun; the caller must then not call the
// backend, nor touch the registrar, which shutdown may have freed.  A thread
// that already has the context does not wait, and its one clear closes the
// span.
bool TextureSpanEnterMake(
    FlutterDesktopTextureRegistrar* texture_registrar,
    std::chrono::milliseconds timeout = kTextureContextWait,
    bool* timed_out = nullptr);

// After the backend's TextureMakeCurrent, with its result.
void TextureSpanLeaveMake(FlutterDesktopTextureRegistrar* texture_registrar,
                          bool made_current);

// Before the backend's TextureClearCurrent.  Returns false only when shutdown
// has begun and this thread has no span open: a clear that closes one is always
// allowed, since it is what lets BeginTextureShutdown finish.
bool TextureSpanEnterClear(FlutterDesktopTextureRegistrar* texture_registrar);

// After the backend's TextureClearCurrent.  Closes this thread's span; a clear
// without one, as after a failed make, leaves another thread's alone.
void TextureSpanLeaveClear(FlutterDesktopTextureRegistrar* texture_registrar);

// Whether the calling thread has a span open.
bool TextureSpanIsMine(FlutterDesktopTextureRegistrar* texture_registrar);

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
