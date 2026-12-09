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

#ifndef IHS_IHS_VERSION_H_
#define IHS_IHS_VERSION_H_

#include <stdint.h>

/*
 * The ihs_shared ABI version, laid out as (major << 16) | minor.
 *
 * Additive changes (new entry points; new trailing struct fields behind a
 * leading struct_size) bump the minor. Breaking changes bump the major and the
 * library SOVERSION. A plugin built against an older minor keeps working
 * against a newer library; a plugin requiring a newer major is rejected at
 * ihs_get_api().
 *
 * A minor also marks a relaxed rule a plugin may want to rely on: 1.11 allows
 * a retired buffer id to be submitted again (see ihs_pv_retire_buffer). 1.17
 * lets a requirement name a preferred kind instead of inferring one from the
 * mask (see IhsPvRequirements::preferred_kind). 1.20 honors
 * IHS_PV_FRAME_BOTTOM_UP, so a GL producer can submit its rows bottom-up
 * instead of blitting them (see IhsFrameFlags). 1.22 honors it on every
 * backend and never scans such a frame out. 1.23 reports when the shell takes a
 * view's frame for the next refresh (IhsPvCapabilities::latch_lead_ns). 1.24
 * adds FlutterDesktopTextureBeginWork/EndWork, so a plugin doing Vulkan work
 * on the shell's device can keep teardown from destroying it underneath. 1.25
 * reports how long a view's frame takes from the take to the screen
 * (IhsPvCapabilities::latch_to_display_ns). 1.26 adds
 * ihs_pv_texture_registrar, so a library with no plugin registrar can
 * register an external texture. 1.27 adds the per-frame GL texture type
 * (kFlutterDesktopGpuSurfaceTypeGlTexture2DPerFrame in
 * flutter_texture_registrar.h) and has ihs_pv_egl_context answer on
 * headless-egl; an older shell refuses the type at registration. 1.28 adds
 * ihs_pv_flutter_frame_clock: when the engine's frames begin, for a texture
 * producer pacing to them. 1.29 draws a platform view in whichever Flutter
 * view shows it when one engine has several (one per output); before it, a
 * platform view outside view 0 was left out or not reported presented, so a
 * plugin should keep to view 0 against an older shell. Its frames are reported
 * presented per view: at the flip of that view's output on DRM, and at the
 * present on Wayland, whose added views have no presentation feedback.
 * 1.30 adds ihs_pv_flutter_view_frame_clock: the clock of the display showing
 * a given view, for a texture producer pacing to a display other than view
 * 0's. 1.31 adds IhsPvCreateInfo::view_id: the Flutter view expected to show
 * a platform view, or IHS_PV_VIEW_UNKNOWN; existing factories need no change.
 */
#define IHS_SHARED_ABI_MAJOR 1u
#define IHS_SHARED_ABI_MINOR 31u
#define IHS_SHARED_ABI_VERSION \
  ((IHS_SHARED_ABI_MAJOR << 16) | IHS_SHARED_ABI_MINOR)

#define IHS_ABI_MAJOR(v) ((uint32_t)(v) >> 16)
#define IHS_ABI_MINOR(v) ((uint32_t)(v) & 0xffffu)

#endif /* IHS_IHS_VERSION_H_ */
