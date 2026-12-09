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

/*
 * SHELL-ONLY host seam for the platform-view surface. This is NOT part of the
 * plugin ABI (docs/PLUGIN_ABI.md) — an out-of-tree plugin sees only
 * ihs/platform_view.h. It is the private contract between libihs_shared and the
 * one in-process shell that owns the backend, the compositor, and the
 * PlatformViewRegistry.
 *
 * libihs_shared is a thin forwarder: the plugin-facing ihs_pv_* entry points
 * carry no state of their own beyond the pure best-to-floor negotiate scoring;
 * everything else delegates to the host the shell installs. The shell's
 * PlatformViewRegistry is the single owner of the id->view lifecycle — an
 * ihs_pv plugin's factory becomes an ordinary registry factory, and its view an
 * ordinary registry-owned PlatformView, so there is no second registry and no
 * lifecycle vtable back into libihs_shared.
 *
 *   plugin  --ihs_pv_*-->  libihs_shared  --IhsPvHost-->  shell
 *
 * @view is the opaque handle the shell's factory handed the plugin;
 * libihs_shared passes it straight back through. The shell registers exactly
 * one host per process. Everything here is platform-thread only, matching
 * ihs/platform_view.h.
 */

#ifndef IHS_PLATFORM_VIEW_HOST_H_
#define IHS_PLATFORM_VIEW_HOST_H_

#include <stddef.h>
#include <stdint.h>

#include "ihs/ihs_export.h"
#include "ihs/platform_view.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Operations libihs_shared forwards to the shell. The shell implements each and
 * passes @user_data (its host context) back to every call. All are invoked on
 * the platform thread. A NULL entry means the capability is absent —
 * libihs_shared reports it to the plugin as unsupported / no-registry.
 *
 *   register_factory/unregister_factory
 *                 install the plugin's factory in the shell's
 *                 PlatformViewRegistry. When Flutter creates a view of that
 *                 type the registry (not libihs_shared) invokes the factory,
 *                 owns the returned view, and drives resize/touch/dispose into
 *                 the plugin's IhsPvCallbacks directly.
 *   query_capabilities/vulkan_context/egl_context
 *                 fill the out struct from the active Backend.
 *   grant         reserve the negotiated surface path for @view and write the
 *                 kind-specific payload back through the out-params (which the
 *                 shell caches on the view for the accessors below).
 *
 *                 @format is in/out as of 1.15: a host may replace the
 *                 modifier with one it can actually honor for @kind, and
 *                 ihs_pv_negotiate reports back what it returns, so the grant
 *                 describes the buffer the producer will really allocate.
 *                 DRM_PLANE is the case that needs it -- the modifier is
 *                 negotiated against what the shell can import, which on a
 *                 tiler is disjoint from what a plane scans out (#642). A host
 *                 with no opinion leaves it untouched.
 *
 *                 Payloads:
 *                   DRM_PLANE     -> *out_drm_plane_id
 *                   SOFTWARE_SHM  -> *out_shm_fd, *out_shm_stride: slot
 *                                    0 of grant_shm_slots
 *                   TEXTURE_*     -> no pull-side payload (the plugin submits)
 *   revoke        release whatever grant reserved for @view.
 *   grant_drm_plane_id/grant_shm_fd
 *                 read back the cached grant payload for @view.
 *   submit        hand a produced frame for @view to the compositor present
 *                 path.
 *   assets_path   absolute path to the running bundle's flutter_assets
 *                 directory, or NULL if the engine has not resolved one.
 *                 Borrowed and owned by the shell; valid for the engine's
 *                 lifetime. A plugin that loads its own assets by relative
 *                 path needs this: unlike the compositor-surface entry point,
 *                 which is handed the directory at initialize(), nothing in
 *                 the platform-view path told a plugin where the bundle is.
 */
typedef struct IhsPvHost {
  size_t struct_size;
  void* user_data;

  int (*register_factory)(void* user_data,
                          const char* view_type,
                          IhsPvFactory factory,
                          void* factory_user_data);
  void (*unregister_factory)(void* user_data, const char* view_type);

  int (*query_capabilities)(void* user_data, IhsPvCapabilities* out);
  int (*vulkan_context)(void* user_data, IhsVulkanContext* out);
  int (*egl_context)(void* user_data, IhsEglContext* out);

  int (*grant)(void* user_data,
               IhsPlatformView* view,
               uint32_t kind,
               IhsFormatModifier* format,
               uint32_t* out_drm_plane_id,
               int* out_shm_fd,
               size_t* out_shm_stride);
  void (*revoke)(void* user_data, IhsPlatformView* view);
  uint32_t (*grant_drm_plane_id)(void* user_data, IhsPlatformView* view);
  int (*grant_shm_fd)(void* user_data,
                      IhsPlatformView* view,
                      size_t* out_stride);

  int (*submit)(void* user_data,
                IhsPlatformView* view,
                const IhsFrame* frame,
                int acquire_fence_fd,
                int* out_release_fence_fd);

  /* Appended after the initial layout; read only when struct_size covers it. */
  const char* (*assets_path)(void* user_data);

  /* Appended after assets_path; read only when struct_size covers it. Queue
   * @fn(@task_user_data) on the platform thread, and answer whether the
   * calling thread is that thread. See ihs_pv_post_platform_task. */
  int (*post_platform_task)(void* user_data,
                            IhsPvTaskFn fn,
                            void* task_user_data);
  int (*is_platform_thread)(void* user_data);

  /* Appended after is_platform_thread; read only when struct_size covers it.
   * Drop the imports cached for @buffer_id. See ihs_pv_retire_buffer. */
  int (*retire_buffer)(void* user_data,
                       IhsPlatformView* view,
                       uint32_t buffer_id);

  /* Appended after retire_buffer; read only when struct_size covers it.
   * Takes a list libihs_shared has already validated: a non-NULL @layers when
   * @layer_count is non-zero, at most IHS_PV_MAX_LAYERS, each layer and frame
   * with a sound struct_size, and @out_release_fence_fds (when not NULL)
   * already set to -1. The host owns every fd in it from here, on every path.
   * See ihs_pv_submit_layers. */
  int (*submit_layers)(void* user_data,
                       IhsPlatformView* view,
                       const IhsLayer* layers,
                       size_t layer_count,
                       uint64_t seq,
                       int* out_release_fence_fds);

  /* Appended after submit_layers; read only when struct_size covers it.
   * Schedule this view's renegotiate callback on the platform thread. Called
   * from any thread. See ihs_pv_request_renegotiate. Added in 1.18. */
  int (*request_renegotiate)(void* user_data, IhsPlatformView* view);

  /* Appended after request_renegotiate; read only when struct_size covers it.
   * The buffers of @view's SOFTWARE_SHM grant. See ihs_pv_grant_shm_slots.
   * Added in 1.19. */
  size_t (*grant_shm_slots)(void* user_data,
                            IhsPlatformView* view,
                            int* out_fds,
                            size_t max_fds,
                            size_t* out_stride);

  /* Appended after grant_shm_slots; read only when struct_size covers it.
   * The engine's external-texture registrar, or NULL when the engine is not
   * running or cannot sample one. See ihs_pv_texture_registrar. Added in
   * 1.26. */
  struct FlutterDesktopTextureRegistrar* (*texture_registrar)(void* user_data);

  /* Appended after texture_registrar; read only when struct_size covers it.
   * Called with a validated @out: non-NULL, with a struct_size that reaches
   * flags. Any thread, so it must not dereference @user_data's engine. See
   * ihs_pv_flutter_frame_clock. Added in 1.28. */
  int (*flutter_frame_clock)(void* user_data, IhsFlutterFrameClock* out);

  /* Appended after flutter_frame_clock; read only when struct_size covers it.
   * Called with a validated @out and a @view_id that is not negative; the
   * same thread rules as flutter_frame_clock. See
   * ihs_pv_flutter_view_frame_clock. Added in 1.30. */
  int (*flutter_view_frame_clock)(void* user_data,
                                  int64_t view_id,
                                  IhsFlutterFrameClock* out);
} IhsPvHost;

/*
 * Install (or replace) the shell's host. @host is borrowed for the process
 * lifetime (the shell keeps it alive) and may be NULL to detach (headless
 * teardown). Platform-thread only; call once at startup after the backend and
 * PlatformViewRegistry exist.
 */
IHS_EXPORT void ihs_pv_set_host(const IhsPvHost* host);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* IHS_PLATFORM_VIEW_HOST_H_ */
