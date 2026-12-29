// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <GLES2/gl2.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <flutter_texture_registrar.h>
#include <shell/platform/embedder/embedder.h>
#include "flutter_desktop_vk_texture.h"

struct FlutterDesktopEngineState;

struct GL_TEXTURE_2D_DESC {
  /// Target texture of the active texture unit (example GL_TEXTURE_2D or
  /// GL_TEXTURE_RECTANGLE).
  uint32_t target;
  /// The name of the texture.
  uint32_t name;
  /// The texture format (example GL_RGBA8).
  uint32_t format;

  uint32_t width;
  uint32_t height;
  size_t visible_width;
  size_t visible_height;
  void (*release_callback)(void* release_context);
  void* release_context;

  // Pixel-buffer mode. When |pixel_buffer_callback| is non-null the embedder
  // owns the GL texture named by |name| (lazy-allocated on first upload from
  // the raster thread); for GPU-surface mode the plugin owns the GL texture
  // and this pair stays null.
  FlutterDesktopPixelBufferTextureCallback pixel_buffer_callback;
  void* pixel_buffer_user_data;

  // VkImage mode (|kFlutterDesktopGpuSurfaceTypeVkImage|). When set, the
  // GL fields above are unused and the embedder owns no GPU resource.
  std::shared_ptr<VkImageTexture> vk_image;

  // Per-frame GL mode (|kFlutterDesktopGpuSurfaceTypeGlTexture2DPerFrame|).
  // When set, the GL fields above are unused: the producer names the texture
  // again at each resolve, and the embedder owns no GPU resource.
  std::shared_ptr<PerFrameTexture> gl_per_frame;
};

// State associated with the texture registrar.
struct FlutterDesktopTextureRegistrar {
  // The engine that backs this registrar.
  FlutterDesktopEngineState* engine;

  std::mutex texture_mutex;

  std::unordered_map<int64_t, std::unique_ptr<GL_TEXTURE_2D_DESC>>
      texture_registry;

  // A |kFlutterDesktopGpuSurfaceTypeGlTexture2D| texture used to be known by
  // its GL name, which the driver hands out again once the texture is
  // deleted (plugins #350).  Its id now comes from the embedder's counter,
  // and this maps the GL name to that id so a plugin that still shows or
  // unregisters the texture by name keeps working.  Under |texture_mutex|.
  std::unordered_map<int64_t, int64_t> gl_name_alias;
  // Set once the engine has asked for a frame by GL name, to warn only once.
  std::atomic<bool> gl_name_alias_warned{false};

  // Latched by ~FlutterView before m_state destructs. Plugin streaming
  // threads (e.g. video_player gstreamer handoff) keep firing texture
  // callbacks past the point where m_state (and the engine_state /
  // view_controller this registrar points at) have been freed; without
  // this gate they deref dangling pointers and SEGV. Texture-callback
  // entry points in flutter_desktop.cc check this flag and return early.
  std::atomic<bool> shutting_down{false};

  // Texture make/clear-current accounting, under |span_mutex|.  A plugin
  // thread opens a span with a successful FlutterDesktopTextureMakeCurrent
  // and closes it with FlutterDesktopTextureClearCurrent.  |in_calls| counts
  // make/clear calls still inside the backend.  Teardown waits for both to
  // reach zero so no plugin thread holds a context current when the
  // backend destroys EGL.  The backend has one texture context, which can be
  // current on one thread at a time: |context_owner| is the thread that has
  // it, or is making it current, and |context_current| says which of the two.
  // |context_waiters| are the threads waiting for it, first come first served:
  // a thread drawing without a pause would otherwise keep others out.
  // Only texture_span.cc touches these.
  std::mutex span_mutex;
  std::condition_variable span_cv;
  int open_spans{0};
  int in_calls{0};
  std::thread::id context_owner;
  bool context_current{false};
  std::deque<std::thread::id> context_waiters;
};

// Resolve a registered external texture for the Flutter engine's
// |gl_external_texture_frame_callback|. For pixel-buffer textures this
// invokes the plugin callback, lazily allocates the embedder-owned GL
// texture, and uploads the pixel data. For GPU-surface textures it returns
// the plugin-owned GL texture unchanged. Must be called with the raster GL
// context current. Returns false if |texture_id| is not registered or the
// plugin callback produced no frame.
bool PopulateExternalGlTextureFrame(
    FlutterDesktopTextureRegistrar* texture_registrar,
    int64_t texture_id,
    size_t width,
    size_t height,
    FlutterOpenGLTexture* texture_out);

// Resolve a registered VkImage external texture for the Flutter engine's
// |FlutterVulkanRendererConfig::external_texture_frame_callback|. Looks the
// texture up under the registrar mutex, then resolves it with no registrar
// lock held (see ResolveVkImageTexture). Returns false if |texture_id| is not
// a registered VkImage texture or the plugin produced no usable frame.
bool PopulateExternalVulkanTextureFrame(
    FlutterDesktopTextureRegistrar* texture_registrar,
    int64_t texture_id,
    size_t width,
    size_t height,
    FlutterVulkanExternalTexture* texture_out);

// |FlutterVulkanTextureFrameCallback| shared by the Vulkan backends.
// |user_data| is the |FlutterDesktopEngineState| passed to
// FlutterEngineInitialize.
bool ExternalVulkanTextureFrameCallback(
    void* user_data,
    int64_t texture_id,
    size_t width,
    size_t height,
    FlutterVulkanExternalTexture* texture_out);
