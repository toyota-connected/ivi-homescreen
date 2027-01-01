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

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <gbm.h>

#include <drm-cxx/core/property_store.hpp>
#include <drm-cxx/modeset/modeset.hpp>
#include <drm-cxx/planes/allocator.hpp>
#include <drm-cxx/planes/output.hpp>
#include <drm-cxx/planes/plane_registry.hpp>

#include <shell/platform/embedder/embedder.h>

#include "config/common.h"

#include <drm-cxx/scene/layer_scene.hpp>
#include <drm-cxx/sync/fence.hpp>

#include "backend/common/flip_arm.h"
#include "backend/common/flip_grace.h"
#include "backend/common/frame_queue_governor.h"
#include "backend/common/late_frame_catch_up.h"
#include "backend/drm_kms_egl/drm_output_context.h"
#include "backend/drm_kms_egl/flip_sink.h"
#include "backend/drm_plane_formats.h"
#include "backend/drm_scanout_memory.h"
#include "backend/wayland_egl/gl_caps.h"
#include "backend/wayland_egl/gl_compositor.h"
#include "view/display_rotation.h"
#include "view/layer_scanout.h"
#include "view/presentation.h"

class DrmBackend;
class DrmOtherCard;
class ICompositorSurface;
namespace homescreen {
class DrmCursor;
class GlCursor;
}  // namespace homescreen
class GbmBackingStoreLayerSource;

// Default pool sizes used by CreateGbmStore. Flutter backing-stores
// rotate among N=3 BOs so direct-scanout never binds the BO that's
// currently being written.
// Composition buffers (`comp_bufs_`) and the background store
// (`bg_store_`) stay single-buffered: the former are already
// multi-buffered at the `comp_idx_` level (kNumCompBufs=2), the latter
// is a single-shot scanout target with no per-frame writes.
inline constexpr size_t kFlutterBsPoolSize = 3;
// With the frame queue: one on screen, one behind the flip, one queued and one
// being drawn. Flutter is handed the same store every frame.
inline constexpr size_t kFlutterBsQueuePoolSize = 4;
inline constexpr size_t kCompBufPoolSize = 1;
inline constexpr size_t kBgStorePoolSize = 1;

// One renderable surface that Flutter composes into via FBO. The pool
// rotates BOs so direct-scanout never binds the BO that's currently
// being written. Each Slot owns the per-frame storage (BO, EGLImage,
// color texture, KMS FB id); the BS-level FBO and depth/stencil
// renderbuffer are shared and rebound across slots.
struct GbmBackingStore {
  // Compile-time upper bound on slots-per-store. Per-instance
  // `pool_size` selects how many are actually allocated; unused slots
  // stay zero-initialized.
  static constexpr size_t kMaxPoolSize = 4;

  // Per-slot state. State drives the rotate in PresentLayers:
  //   Free    — available for next render
  //   Active  — FBO color attachment points here; Flutter is rendering
  //   Pending — atomic-committed; awaiting PAGE_FLIP_EVENT
  struct Slot {
    // Never the same for two buffers, unlike a pointer or an FBO name.
    uint64_t id = 0;
    gbm_bo* bo = nullptr;
    EGLImageKHR egl_image = EGL_NO_IMAGE_KHR;
    GLuint color_tex = 0;
    // Lazily populated by EnsureDrmFbId() on first direct-scanout use
    // and cached for the BO's lifetime — stays 0 on paths that only
    // sample the store as a GL texture (e.g. framed mode, GL fallback),
    // avoiding a per-BO drmModeAddFB2/RmFB syscall pair that never
    // earned its keep.
    uint32_t drm_fb_id = 0;
    enum class State : uint8_t { Free, Active, Pending } state = State::Free;
  };

  // Signals when the GPU has drawn the active slot.  Set before the scene's
  // commit and taken by its acquire (GbmBackingStoreLayerSource), which hands
  // it to the plane as IN_FENCE_FD.  Empty when the frame was finished on the
  // CPU.
  drm::sync::SyncFence acquire_fence;

  std::array<Slot, kMaxPoolSize> pool{};
  size_t pool_size = 1;
  size_t active_idx = 0;

  // Shared across slots: one FBO whose GL_COLOR_ATTACHMENT0 we rebind
  // as the pool rotates, plus a single scratch depth/stencil RB (cleared
  // each frame; need not be multi-buffered).
  GLuint fbo = 0;
  GLuint depth_stencil_rb = 0;
  // Multisampled target Flutter renders into instead of @c fbo, when the
  // compositor enables MSAA (CreateMsaaTarget). Each present resolves it
  // into the active slot through @c fbo, which then has no depth/stencil
  // of its own. Zero when MSAA is off: Flutter renders into @c fbo.
  GLuint msaa_fbo = 0;
  GLuint msaa_color_rb = 0;
  GLuint msaa_depth_stencil_rb = 0;
  // The MSAA target was freed while the store sat idle in the pool, so
  // taking it back builds one again. False on a store whose target could
  // not be built at all, which is never retried.
  bool msaa_released = false;
  // @c msaa_fbo draws into the active slot itself, and the driver resolves as
  // it writes (GL_EXT_multisampled_render_to_texture): no color renderbuffer,
  // and nothing to copy at present.  It moves with the slot, as @c fbo does.
  bool msaa_in_place = false;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format = 0;

  // The slot a queued frame is committed from, while Flutter draws into the
  // active one.  Set only around that commit, under scene_mu_.
  std::optional<size_t> scanout_idx;
  [[nodiscard]] Slot& scanout() noexcept {
    return pool[scanout_idx.value_or(active_idx)];
  }

  [[nodiscard]] Slot& active() noexcept { return pool[active_idx]; }
  [[nodiscard]] const Slot& active() const noexcept { return pool[active_idx]; }
};

// FlutterCompositor for the DRM/KMS backend with hardware-plane overlay
// support.
//
// Each Flutter-rendered layer is a GBM BO that can be scanned out directly
// on a KMS plane (via drm_fb_id) or composited into a composition buffer
// via GL when hardware planes are exhausted.
//
// PresentLayers builds a drm::planes::Output, runs the Allocator to assign
// layers to planes, GL-composites any overflow into a double-buffered
// composition GBM BO, and atomic-commits the result.
class DrmCompositor : public IFlipSink {
 public:
  // `out` carries the geometry of the single output this compositor scans to
  // (its CRTC/connector/mode); the shared EGL/GBM/device come from `backend`.
  // @p card is the output's card when it is not the one `backend` renders on
  // (#1004): commits, planes and framebuffers go there, and the buffers drawn
  // on the backend's GPU are allocated LINEAR and imported. Not owned.
  DrmCompositor(DrmBackend* backend,
                DrmOutputContext out,
                DrmOtherCard* card = nullptr);

  // The card this output is on, or null for the backend's own.
  [[nodiscard]] DrmOtherCard* card() const { return card_; }
  ~DrmCompositor() override;

  DrmCompositor(const DrmCompositor&) = delete;
  DrmCompositor& operator=(const DrmCompositor&) = delete;

  bool CreateBackingStore(const FlutterBackingStoreConfig* config,
                          FlutterBackingStore* out);
  bool CollectBackingStore(const FlutterBackingStore* store);

  // The compositor that created a backing store (from the store's baton), so
  // CollectBackingStore routes back to it -- each compositor owns its own store
  // pool. Null if the store carries no baton. Static: reads only the store.
  static DrmCompositor* OwnerOf(const FlutterBackingStore* store);
  // Flutter starts drawing the frame now. For the root surface, whose buffer is
  // asked for as soon as the frame before is shown: counted from then, every
  // frame would look too slow to catch up after a late one.
  void OnDrawStart();
  // Which buffer Flutter draws @p store into: GbmBackingStore::Slot::id.
  static uint64_t BufferOf(const FlutterBackingStore& store);
  bool PresentLayers(const FlutterLayer** layers, size_t layer_count);

  // How long before the vblank a present latches platform views' buffers: the
  // repaint window, or 0 when this output's presents do not wait for it (the
  // GL fallback at pipeline depth 2). Any thread: the raster thread publishes
  // it on each present.
  [[nodiscard]] uint32_t LatchLeadNs() const {
    return latch_lead_ns_.load(std::memory_order_acquire);
  }

  // additional outputs (not the primary) must not drive the engine's
  // single vsync. Set false on every compositor except view 0's.
  void SetDrivesVsync(bool drives) { drives_vsync_ = drives; }

  // The view this output shows when it is not view 0's, whose flips are then
  // published as that view's clock (ihs_pv_flutter_view_frame_clock, #966).
  // Once, before the compositor presents; 0 (the default) publishes nothing,
  // as view 0's clock is the engine's.
  void SetClockViewId(int64_t view_id) { clock_view_id_ = view_id; }

  // Whether a frame has a platform view in it, which is what the repaint
  // window holds a present for (WaitForRepaintWindow).
  [[nodiscard]] static bool LatchesPlatformViews(const FlutterLayer** layers,
                                                 size_t count);

  // Multi-view present entry. The backend's present_view_callback routes each
  // view to its own output's compositor (DrmBackend::CompositorForView), so
  // whatever view_id arrives here is this compositor's, and it scans out to
  // this compositor's CRTC.
  bool PresentView(int64_t view_id,
                   const FlutterLayer** layers,
                   size_t layer_count);

  void RegisterSurface(FlutterPlatformViewIdentifier id,
                       std::shared_ptr<ICompositorSurface> surface);
  void UnregisterSurface(FlutterPlatformViewIdentifier id);
  // Register every platform view @p other has: an output added to a running
  // engine starts with the views already there (#965).
  void CopySurfacesFrom(const DrmCompositor& other);
  void ResizeSurface(FlutterPlatformViewIdentifier id,
                     int32_t width,
                     int32_t height);

  // Session pause/resume hooks, invoked by DrmBackend from the
  // DrmSession dispatch thread. SetPaused(true) gates the Present*
  // entry points so they ack the frame without touching the kernel;
  // OnResume() clears the pause flag, drops the stale flip-pending
  // latch (no PAGE_FLIP_EVENT will come for the suppressed commits),
  // and forces the next commit to be a full modeset.
  // The connector was reconfigured: @p mode is what it reports now and
  // @p fb_w x @p fb_h the extent the backend has rebuilt its scanout surfaces
  // at. Replaces the output context, recomputes the cached refresh period
  // (derived once at construction, so it would otherwise keep reporting the
  // old cadence), refreshes the MODE_ID blob the modeset and the scene each
  // hold, and re-arms the next commit to carry ALLOW_MODESET. When the extent
  // moved it also rebuilds everything sized to it: the composition buffers,
  // the background store and the framed-mode decision (#765).
  //
  // Raster thread, and the caller owns the flip quiesce. Returns false when
  // the plane path can no longer be driven at this mode; the GL fallback is
  // unaffected either way.
  // @p render_w x @p render_h is the extent Flutter renders at, which a
  // rotation turns onto @p fb_w x @p fb_h; the rotation itself is kept.
  [[nodiscard]] bool OnModeChanged(const drmModeModeInfo& mode,
                                   uint32_t fb_w,
                                   uint32_t fb_h,
                                   uint32_t render_w,
                                   uint32_t render_h);

  void SetPaused(bool paused);
  void OnResume();

  // An additional output whose connector is gone (#1009): its presents are
  // dropped until it is back. Separate from paused_, which a session resume
  // clears for every output, gone or not. On return the caller runs
  // OnResume() first, so the next commit is a full modeset.
  void SetUnplugged(bool unplugged) {
    unplugged_.store(unplugged, std::memory_order_release);
  }
  [[nodiscard]] bool unplugged() const {
    return unplugged_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool paused() const {
    return paused_.load(std::memory_order_acquire);
  }

  // An additional output's connector now reports @p mode: adopt it, at the
  // extents given (as OnModeChanged takes them), at this compositor's next
  // present. Latched rather than applied because adopting an extent frees the
  // buffers the raster thread composites into, and the caller -- the hotplug
  // listener -- is on the platform thread. A second request before that
  // present replaces the first. Not for the primary, whose backend rebuilds
  // its own scanout surfaces and calls OnModeChanged itself (#856).
  // Its card is being given up (#1035): free everything this has on it, the
  // framebuffers and the scene, while the card is still open. What is left is
  // the engine's: the stores it has not collected, and GL objects, which the
  // destructor frees with a context current. Presents nothing after this.
  // The card's flip reader has stopped: its handler looks at the scene.
  void DetachFromCard();
  // Let the last flip land, bounded, before that reader is stopped.
  void WaitForLastFlip() {
    WaitForQueue();
    (void)WaitForPendingFlip();
  }
  // Whether the GPU is still drawing the scene frame committed last, so that
  // its flip has yet to become due.  Any thread.
  [[nodiscard]] bool SceneFencePending() const;
  // Whether the flip in flight is of a scene frame committed with a fence,
  // signaled or not.  Any thread.
  [[nodiscard]] bool FencedFlipPending() const {
    return flip_pending_.load(std::memory_order_acquire) &&
           flip_fenced_.load(std::memory_order_acquire);
  }
  // How much longer the flip of the scene frame committed last may take: all of
  // @p timeout while the GPU draws it, what is left of it since the GPU was
  // done, and none for a frame with no fence.
  [[nodiscard]] std::chrono::nanoseconds FlipGraceLeft(
      std::chrono::nanoseconds timeout) const;
  /// Whether a finished frame waits for the flip before it.
  [[nodiscard]] bool FrameQueued() const {
    return queue_active_.load(std::memory_order_acquire);
  }
  // False for the compositor an output has while its card is given up.
  [[nodiscard]] bool has_crtc() const { return out_.crtc_id() != 0; }
  // Whether the engine still holds a store made here.
  [[nodiscard]] bool HoldsEngineStores() const { return !stores_.empty(); }

  void RequestOutputMode(const drmModeModeInfo& mode,
                         uint32_t fb_w,
                         uint32_t fb_h,
                         uint32_t render_w,
                         uint32_t render_h);

  // Tell the compositor which DRM plane an externally-managed cursor
  // (drm::cursor::Renderer) is armed on, so the scene allocator never
  // disables it. On a CRTC with no dedicated cursor plane the cursor
  // takes an overlay this scene would otherwise treat as unused;
  // without the reservation the disable-unused pass turns it off every
  // commit, fighting the cursor's own commits (flicker on motion).
  // Stored and (re)applied to the LayerScene whenever it is built.
  // plane_id == 0 (legacy cursor path / no cursor) is a no-op.
  void ReserveCursorPlane(uint32_t plane_id);

  // When no plane on this output scans out @fourcc with *@modifier, replace it
  // with one that does and return true. False when it already scans out, when
  // nothing else in the plane's table carries that fourcc, or when there are
  // no planes to ask. Backs Backend::ReconcileScanoutModifier -- see there for
  // why a scanout grant cannot take the import side's answer.
  // Not const: the plane table is built on demand, because a grant is served
  // before the first present builds it the usual way.
  [[nodiscard]] bool ReconcileScanoutModifier(uint32_t fourcc,
                                              uint64_t* modifier);

  // Give the compositor the HW cursor so it stages the cursor plane into its
  // own atomic commits (DrmCursor::Stage) instead of the cursor committing each
  // move itself. A move with no frame coming to carry it gets a commit of its
  // own, from a cursor thread: never while a frame is presenting or a flip is
  // in flight, so at most one per vblank and never in a frame's way. Used
  // where a commit per move contends with the compositor's flips: nvidia-drm,
  // and a cursor off the legacy path (DrmCursor::commits_atomically). nullptr
  // (the default) keeps the self-committing path. The pointer is owned by
  // DrmBackend and outlives the compositor. Once, before the first present.
  void SetCursor(homescreen::DrmCursor* cursor);

  // An additional output's cursor with no plane to go on: frames it shows on
  // are composited, with it on top (PresentOwnComposite). The backend's, and
  // set before the engine runs. The primary's is drawn by DrmBackend::Present.
  void SetGlCursor(homescreen::GlCursor* cursor) { gl_cursor_ = cursor; }

  // Per-flip-complete work for the atomic plane path. Called by
  // DrmBackend::UnifiedPageFlipHandler on the platform task runner
  // thread when planes_active() returns true. Just clears
  // flip_pending_ and records the frame completion; baton return
  // happens in the unified handler.
  void OnFlipComplete();
  // IFlipSink: this compositor armed the flip (a scene/atomic commit registered
  // it as user_data). Routes to its own completion so one backend's flip reader
  // can serve several compositors (one per output).
  void OnFlipEvent(unsigned int sequence,
                   unsigned int tv_sec,
                   unsigned int tv_usec) override;

  // The backend's legacy Present() flip committed under @p serial (see
  // DrmBackend::last_present_serial) is on screen: report the platform views
  // it showed. Flip thread.
  void OnLegacyFlipPresented(uint64_t serial,
                             unsigned int sequence,
                             unsigned int tv_sec,
                             unsigned int tv_usec);

  // Queried by DrmBackend::SetVsyncBaton to decide whether a baton
  // arriving from Flutter can wait for the asio flip monitor to
  // deliver it (yes, if a flip is in flight) or must be kicked
  // inline (no, if the pipeline is idle — otherwise the baton would
  // never reach Flutter).
  [[nodiscard]] bool IsFlipPending() const {
    return flip_pending_.load(std::memory_order_acquire);
  }

  // Stall recovery only: clear the commit latch because the flip it describes
  // is never going to complete. Returns true iff it was set, so the caller can
  // report that it actually recovered something. Anything else clearing this
  // latch is the #649 bug -- only the flip event may, or this.
  bool ClearStalledFlip() {
    const bool was = flip_pending_.exchange(false, std::memory_order_acq_rel);
    WakeFlipWaiters();
    return was;
  }

 private:
  struct StoreBaton {
    DrmCompositor* owner;
    GbmBackingStore* store;
    // Borrowed LayerBufferSource adapter — owned by the LayerScene
    // once add_layer() consumes it; nullptr after that. CreateBackingStore
    // constructs it; PresentLayers moves it into the scene the first
    // time the store appears in a FlutterLayer.
    // CollectBackingStore destroys the wrapper if it never reached the
    // scene (e.g. the store retired before its first Present).
    std::unique_ptr<GbmBackingStoreLayerSource> scene_source;
  };

  bool InitEglExtensions();
  // Enumerate planes and build the format table. DRM only -- no GL context
  // needed, unlike InitPlaneAllocator which wraps it. Idempotent.
  bool EnsurePlaneFormats();
  bool InitPlaneAllocator();
  // The buffers the plane path draws every frame into, if it does.
  bool InitCompositionBuffers();
  // Framed-mode setup: pick an overlay plane for the letterboxed
  // composition buffer, cache its property IDs plus the primary plane's,
  // and create a mode-sized opaque "background" GBM store that the
  // primary plane scans out while the overlay carries the framed content.
  // See PresentFramed for the rationale (amdgpu DC rejects partial
  // primary-plane coverage, so primary must always cover the full CRTC).
  bool InitFramedMode();
  void EnsureGlCapsProbed();
  void DestroyGbmStore(GbmBackingStore& store) const;
  void DestroyStoreSlot(GbmBackingStore::Slot& slot) const;
  // @p force_scanout requests GBM_BO_USE_SCANOUT even before
  // planes_available_ is set — needed for stores created during
  // InitPlaneAllocator (the REFLECT_Y probe / direct-overlay BG), which
  // must be KMS-importable but run before the caller flips the flag.
  // Without it gbm may pick a render-only tiled modifier that AddFB2
  // rejects.
  bool CreateGbmStore(GbmBackingStore& store,
                      uint32_t w,
                      uint32_t h,
                      uint32_t format,
                      size_t pool_size = 1,
                      bool force_scanout = false) const;
  // One buffer of a store's pool, with the texture the FBO draws into.  On a
  // failure what there is of it stays for DestroyGbmStore.
  [[nodiscard]] bool CreateStoreSlot(GbmBackingStore& store,
                                     size_t i,
                                     bool force_scanout = false) const;
  uint32_t ImportBoAsFb(gbm_bo* bo) const;
  // Lazily import the store's BO as a DRM framebuffer on first direct-
  // scanout use. Returns true when @c store.drm_fb_id is non-zero on
  // return (already cached or freshly imported). Backing stores that
  // only participate in GL composition never invoke this — no AddFB2
  // per frame on framed-mode / GL-fallback paths.
  bool EnsureDrmFbId(GbmBackingStore& store) const;
  // Give a Flutter backing store a multisampled color and depth/stencil
  // target of msaa_samples_ samples, and drop the single-sample
  // depth/stencil @c store.fbo no longer needs. False (and the store left
  // single-sample) when the target cannot be built or resolved.
  bool CreateMsaaTarget(GbmBackingStore& store);
  // Multisample @p store in place; see GbmBackingStore::msaa_in_place.
  bool AttachMsaaInPlace(GbmBackingStore& store) const;
  // Frees the single-sample depth/stencil of a store that has an MSAA target.
  static void ReleaseDepthStencil(GbmBackingStore& store);
  using FramebufferTextureMultisampleFn =
      void (*)(GLenum, GLenum, GLenum, GLuint, GLint, GLsizei);
  using RenderbufferStorageMultisampleFn =
      void (*)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
  // Both null without GL_EXT_multisampled_render_to_texture.
  FramebufferTextureMultisampleFn framebuffer_texture_multisample_{nullptr};
  RenderbufferStorageMultisampleFn renderbuffer_storage_multisample_ext_{
      nullptr};
  // A resolve into a scanout buffer failed once and drawing in place worked.
  bool msaa_in_place_{false};
  // Free the multisampled target. @c store.fbo is left with no depth/stencil;
  // CreateMsaaTarget or AttachDepthStencil gives it one again.
  static void ReleaseMsaaTarget(GbmBackingStore& store);
  // Free the MSAA target of every store still in store_pool_ when a frame
  // presents, which that frame did not use.
  void ReleaseIdleMsaaTargets();
  // Give @c store.fbo, which must be bound, a single-sample depth/stencil
  // renderbuffer.
  void AttachDepthStencil(GbmBackingStore& store) const;
  // Resolve every multisampled backing store in this frame into its active
  // slot, before any path scans the slot out or composites it.
  void ResolveMsaaStores(const FlutterLayer** layers, size_t layer_count) const;

  // Composite @p src_tex into @p target_fbo at the given destination rect.
  // Always a textured quad, never glBlitFramebuffer: a backing store here is
  // a linear scanout BO, and a GPU that renders tiled may copy one on the CPU
  // to blit from it. v3d does whenever the blit flips or drops alpha, which
  // one to FBO 0 or with flip_y always does: 8-10 ms a frame on a Pi 5.
  //
  // @p flip_y must be true whenever the destination FBO is an EGLImage-
  // backed GBM BO scanned out directly by KMS (e.g. @c comp_bufs_): KMS
  // reads memory top-down while GL's window convention has y=0 at the
  // bottom, so Flutter-top-down content lands upside-down without a flip.
  // Leave false for gbm_surface FBO 0 where Mesa already matches NDC y=-1
  // to screen-bottom.
  void CompositeLayerIntoFbo(GLuint target_fbo,
                             GLuint src_tex,
                             GLsizei src_w,
                             GLsizei src_h,
                             GLint dst_x,
                             GLint dst_y,
                             GLsizei dst_w,
                             GLsizei dst_h,
                             bool blend,
                             bool flip_y = false,
                             // YUV imports (planar or packed) are bound to
                             // GL_TEXTURE_EXTERNAL_OES and need the external
                             // sampler; see ICompositorSurface.
                             bool external = false) const;

  bool WaitForPendingFlip() const;
  // Wake whoever waits for the flip, after flip_pending_ or paused_ changed.
  void WakeFlipWaiters() const;
  // A fence for all GL work queued so far.  Empty if the driver has none to
  // give.
  [[nodiscard]] drm::sync::SyncFence CreateRenderFence() const;
  // Fence this frame's backing stores for the scene to pass on to their
  // planes.  False if that is not possible; the caller then waits for the GPU.
  [[nodiscard]] bool FenceSceneFrame(
      const std::vector<GbmBackingStore*>& stores);
  // Its flip has landed: count how long it took, and drop its fence.
  void RetireSceneFence();
  // The same for a frame shown with a page flip, which has no in-fence: leaves
  // a vblank out when quick frames stay a refresh behind.
  void CatchUpPageFlip();
  // Then hold until the repaint window before the next vblank opens, so a
  // producer buffer that lands meanwhile makes that vblank. See
  // backend/common/repaint_window.h. Only for a frame with a platform view in
  // it (@p latches): nothing else is latched late, the flip lands on the same
  // vblank either way, and the hold is Flutter's raster thread's, which then
  // cannot start its next frame (#980).
  //
  // @p scene_held: the caller holds scene_mu_. A flip that lands during the
  // hold then has what it took off screen handed back at once, not when the
  // hold ends: that is most of a refresh sooner, and a producer with a short
  // ring would otherwise wait on it.
  void WaitForRepaintWindow(bool latches, bool scene_held = false);

  // Fire the platform-view scanout releases held since the last present, now
  // that WaitForPendingFlip has confirmed their displacing flip completed.
  void DrainDeferredScanoutReleases();

  // Return every backing-store slot the release pipeline is tracking to Free,
  // for the cases where the flips that would have freed them are never coming:
  // a VT switch-out dropped them, or their store is about to be rebuilt at a
  // new extent.
  void ReleaseAllSlots();

  // Records that a platform view was GL-composited this present, queueing the
  // frame it just sampled for release once this present's flip completes. See
  // the definition for why the GL path needs this at all, and why it is the
  // sampled frame rather than the one it displaced.
  void NoteGlComposited(const std::shared_ptr<ICompositorSurface>& surface);
  // The same for one layer of a layered surface, naming its frame directly.
  void NoteGlComposited(const std::shared_ptr<ICompositorSurface>& surface,
                        const ICompositorSurface::GlLayerTexture& texture);

  // GL-composite every layer of a layered platform view into @p target_fbo --
  // any surface GetLayerCount != 1, or whose one layer is cropped, placed,
  // rotated or opaque -- queueing each drawn frame's release. @p layer0 is
  // layer 0's texture when the caller already took it (SingleLayerTexture),
  // and is drawn instead of importing again. False when there was nothing to
  // draw, in which case the caller treats the view as it would a surface with
  // no texture.
  bool CompositeLayeredSurface(
      GLuint target_fbo,
      const std::shared_ptr<ICompositorSurface>& surface,
      const FlutterLayer* layer,
      GLint fb_height,
      bool target_top_first,
      bool blend,
      const ICompositorSurface::GlLayerTexture* layer0,
      const DisplayRotation* rotation = nullptr);

  // The display turned on the GPU (#848): set when --drm-rotation is non-zero.
  // Every present then goes through the GL composite with each layer drawn
  // turned onto the panel, since no plane here is asked to rotate. Nullopt
  // otherwise.
  [[nodiscard]] std::optional<DisplayRotation> GpuRotation() const;

  // Layer 0's texture for a one-layer surface, else nullopt. Imports
  // the layer's latest frame (it calls GetLayerGlTexture), so raster thread
  // only -- and once per surface per present: the draw uses what this
  // returns. A second import in the same present replaced a frame nothing had
  // drawn, so no release was ever queued for it and its producer waited for
  // good.
  static std::optional<ICompositorSurface::GlLayerTexture> SingleLayerTexture(
      const ICompositorSurface& surface);

  // True for a texture the single-texture code paths draw as they always
  // have: whole across the view, not opaque, on a view with no clip, full
  // opacity and no rotation, skew, mirror or perspective.
  static bool IsWholeImage(
      const std::optional<ICompositorSurface::GlLayerTexture>& t,
      const FlutterLayer& layer);

  // Post-first-commit sanity probe. Confirms the kernel actually honored
  // the modeset by reading CRTC.ACTIVE + primary plane.FB_ID via
  // drmModeObjectGetProperties, then samples vblank sequence across ~2
  // refresh periods to confirm scanout is ticking. Logs a loud error for
  // any mismatch — the "commit returned success but the pipe isn't
  // running" case that otherwise surfaces only as a stalled PresentLayers
  // down the line.
  // The vblank half waits, so it runs on a thread of its own.
  void VerifyPipeRunning();
  static void VerifyVblankAdvances(int fd, uint32_t crtc_id, uint32_t vrefresh);
  void WaitForVblankCheck() const {
    if (vblank_check_.valid()) {
      vblank_check_.wait();
    }
  }

  // Stage the HW cursor plane into `req` so the cursor rides this atomic
  // commit instead of self-committing (see DrmCompositor::SetCursor /
  // DrmCursor::Stage). Returns true when the cursor's first plane-enable
  // needs DRM_MODE_ATOMIC_ALLOW_MODESET this frame (caller must then
  // commit blocking). No-op returning false when no cursor is staged.
  bool StageCursorInto(drm::AtomicRequest& req);

  // Shared post-commit settle for the atomic plane paths. A blocking
  // commit (the initial modeset, or a cursor first-enable) produces no
  // PAGE_FLIP_EVENT: clear flip_pending_ and return the vsync baton
  // inline; the genuine first modeset also latches plane_mode_set_ and
  // verifies the pipe. A steady-state nonblock flip arms flip_pending_.
  void SettleAtomicCommit(ScopedFlipArm& arm, bool blocking);

  // GL fallback: composites all layers into FBO 0 and calls
  // DrmBackend::Present(). Used when the plane allocator isn't
  // available or when all layers need composition anyway.
  //
  // @p from_line defaults to the caller's line, so a tally can say which of
  // the many bail-outs actually takes frames off the scene path -- which the
  // call count alone does not tell you, and which decides whether narrowing
  // any single one of them is worth doing. Costs an immediate per call site
  // and nothing at runtime unless the trace is on.
  bool PresentViaGlFallback(const FlutterLayer** layers,
                            size_t count,
                            int from_line = __builtin_LINE());

  // A secondary output's GL composite. PresentViaGlFallback's target, FBO 0,
  // is the primary output's window surface, so a secondary used to drop the
  // frame there. It draws every layer, turned when the output is rotated,
  // into comp_bufs_ and commits that on its own CRTC's primary plane.
  bool PresentOwnComposite(const FlutterLayer** layers, size_t count);
  // Builds what PresentOwnComposite needs on first use: the plane registry,
  // the modeset, the primary plane's properties and scanout-capable
  // composition buffers. False when this CRTC cannot be driven that way.
  // After an extent change freed the buffers, rebuilds those alone.
  bool EnsureOwnComposite();
  // comp_bufs_ at the output's extent, scanout-capable with FB ids. A no-op
  // while they are valid. GL context current. On failure there are none.
  bool EnsureCompositionBuffers();

  // Draws @p layers into @p fbo, @p target_h rows tall, each turned by @p rot
  // from render space onto it. @p top_first: the target is stored top row
  // first, as a buffer KMS scans out directly is; FBO 0 of the window
  // surface is not. Returns whether anything was drawn.
  bool CompositeLayersTurned(GLuint fbo,
                             GLint target_h,
                             bool top_first,
                             const DisplayRotation& rot,
                             const FlutterLayer** layers,
                             size_t count);
  // Blends only what Flutter painted of overlay store @p store, drawn for
  // @p layer, into @p fbo as DrawTurned does; @p rot null for none. Everything
  // outside the paint region is transparent, so the rest would blend to
  // nothing. False, with nothing drawn, when the whole store has to be: no
  // paint region, or a store not drawn at its own size.
  bool DrawPaintedStore(GLuint fbo,
                        GLint target_h,
                        bool top_first,
                        const DisplayRotation* rot,
                        const GbmBackingStore& store,
                        const FlutterLayer& layer);
  // One texture across render rect @p dst, turned onto @p fbo. @p uv maps the
  // rect to the texture (see UvAffine).
  void DrawTurned(GLuint fbo,
                  GLint target_h,
                  bool top_first,
                  const DisplayRotation& rot,
                  GLuint tex,
                  const RectI& dst,
                  UvAffine uv,
                  bool blend,
                  bool external);

  // Tally one GL-fallback entry against its call site, and every
  // kFallbackTraceWindow entries log the running distribution. No-op unless
  // IVI_DRM_FALLBACK_TRACE (or the IVI_PROFILE umbrella) is set.
  void NoteGlFallbackSite(int from_line);

  // Whether the call-site tally is on. Resolved once per process.
  static bool FallbackTraceEnabled();

  // Log the tally, tagged @p when ("running" per window, "final" at teardown).
  // "none" when nothing was tallied -- a run below the window would otherwise
  // print nothing, leaving zero indistinguishable from a near-miss.
  void LogGlFallbackSites(const char* when) const;

  // Framed-mode present path. Composites every Flutter layer into the
  // mode-independent composition buffer (same pixel work as the GL
  // fallback) and atomic-commits a two-plane layout: primary plane
  // covers the full CRTC with a persistent opaque BG FB, overlay plane
  // scans out the composition buffer centered on the CRTC. Bypasses the
  // drm-cxx Allocator entirely — its "composition layer → primary"
  // convention can't produce a partial-coverage primary and amdgpu DC
  // rejects that anyway.
  bool PresentFramed(const FlutterLayer** layers, size_t count);
  // Draws every layer into @p comp.  Whether it drew any.
  bool CompositeFramed(const GbmBackingStore& comp,
                       const FlutterLayer** layers,
                       size_t count);
  // The store that can go on the framed overlay as it is, if this frame is
  // one.  Null for a frame to composite.
  [[nodiscard]] GbmBackingStore* FramedDirectStore(const FlutterLayer** layers,
                                                   size_t count) const;

  // Non-framed present path driven by drm::scene::LayerScene. Walks
  // FlutterLayer[], syncs the scene's layer membership against it via
  // find_by_identity_tag / add_layer / remove_layer keyed on the
  // backing-store baton pointer, updates DisplayParams via
  // set_*_if_changed setters, and runs scene_->commit() in place of
  // the manual AtomicRequest + Allocator path. CommitReport.placements
  // is inspected: any layer reported Composited routes the frame
  // through PresentViaGlFallback instead (the GL composite path is
  // materially faster than drm-cxx's CompositeCanvas over uncached
  // GBM read-back). Platform-view layers force the same fallback —
  // platform-view→scene plumbing is not wired in this revision.
  bool PresentLayersViaScene(const FlutterLayer** layers, size_t count);

  // Direct-overlay setup: pick the REFLECT_Y-capable overlay for the
  // backing-store scanout, cache its property IDs plus the primary
  // plane's (the BG target), and create the mode-sized opaque BG store.
  // Mirrors InitFramedMode's plane selection but requires the overlay
  // to advertise both the BS format and REFLECT_Y. Returns false (→
  // fall back to the scene_ path) if no suitable overlay exists or the
  // BG store can't be created. See direct_overlay_mode_ / the class
  // comment for the rationale.
  bool InitDirectOverlay();

  // Authoritative REFLECT_Y-on-primary probe. The rotation-property enum
  // bitmask (PlaneSupportsReflectY) is unreliable: vc4 (and amdgpu DC)
  // primaries advertise REFLECT_Y yet the kernel rejects it at commit
  // with EINVAL. This runs a one-shot TEST_ONLY atomic commit binding
  // the opaque BG to the primary with ROTATE_0|REFLECT_Y; if that TEST
  // fails but the same commit with plain ROTATE_0 passes, REFLECT_Y is
  // the culprit and the primary genuinely can't do it. Sets up bg_store_
  // as the probe FB (reused by InitDirectOverlay). Returns the verdict;
  // on an inconclusive probe (both variants fail) returns @p enum_hint.
  bool ProbePrimaryReflectY(uint32_t primary_id, bool enum_hint);

  // Direct-overlay present path. Zero-copy analogue of PresentFramed:
  // pins the opaque BG to the primary (full CRTC) and atomic-commits
  // the single Flutter backing store directly on the overlay with
  // REFLECT_Y, no GL composite. Falls back to PresentViaGlFallback for
  // any frame that isn't exactly one backing-store layer (multi-layer /
  // platform-view frames are a follow-on).
  bool PresentDirectOverlay(const FlutterLayer** layers, size_t count);

  DrmBackend* backend_;
  // Another card's, for an output that is not on the backend's (#1004). The
  // helpers below read it in place of backend_'s device and plane list.
  DrmOtherCard* card_ = nullptr;
  [[nodiscard]] const drm::Device& card_device() const;
  [[nodiscard]] int card_fd() const;
  [[nodiscard]] std::vector<uint32_t> ReservedPlanesOnCard() const;
  void ReservePlanesOnCard(const std::vector<uint32_t>& planes) const;

  // Geometry of the output this compositor scans out to (CRTC/connector/mode).
  // Read for every per-output value instead of backend_ (which knows only one
  // output), so N compositors can share one backend's EGL/GBM across N CRTCs.
  DrmOutputContext out_;

  // Whether this output's flips drive the engine's vsync. One engine has one
  // vsync source, so the primary output (view 0) drives it and additional
  // outputs do not, to avoid double-delivering the baton. Default true
  // (the sole compositor of a single-output view).
  bool drives_vsync_ = true;
  // See SetClockViewId.
  int64_t clock_view_id_ = 0;

  // EGL image extensions.
  PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR_ = nullptr;
  PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR_ = nullptr;
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES_ = nullptr;

  // EGL native-fence sync. Used on the direct-scanout path to hand the
  // kernel an `IN_FENCE_FD` so it waits for Flutter's GPU writes to
  // retire before scanning the BO.
  // Required on drivers that don't insert implicit dma-fence on commit
  // (notably nvidia-drm). If the extension is missing, the path falls
  // back to a synchronous glFinish before commit (correctness preserved
  // at the cost of a per-frame stall).
  PFNEGLCREATESYNCKHRPROC eglCreateSyncKHR_ = nullptr;
  PFNEGLDESTROYSYNCKHRPROC eglDestroySyncKHR_ = nullptr;
  PFNEGLDUPNATIVEFENCEFDANDROIDPROC eglDupNativeFenceFDANDROID_ = nullptr;
  bool has_native_fence_sync_ = false;

  GlCaps gl_caps_{};
  bool gl_caps_probed_{false};
  std::future<void> vblank_check_;

  // Samples per pixel in the target Flutter renders into: [global]
  // msaa_samples, clamped to GL_MAX_SAMPLES; 0 when MSAA is off, as it is when
  // the key is unset and always is under Skia. Impeller's OpenGL ES backend
  // anti-aliases geometry only through MSAA, and it renders a single-sample
  // backing store with none, so every edge it draws is aliased. The Windows
  // embedder does the same (flutter/flutter#190256).
  GLsizei msaa_samples_{0};

  // Says once, at info, which modifier a platform-view buffer imported with.
  // The producer allocates independently of the primary plane, so this is
  // where a tiled buffer meets a display that can only scan out linear.
  mutable bool pv_modifier_logged_{false};
  std::unique_ptr<GlCompositor> gl_compositor_;

  std::unordered_map<StoreBaton*, std::unique_ptr<GbmBackingStore>> stores_;

  // Idle backing stores awaiting re-use. CollectBackingStore moves a
  // retired store here instead of destroying it; the next matching
  // CreateBackingStore pops it. Keeps GBM BO + EGLImage + GL FBO/tex/RB
  // (and, if already imported, the KMS FB) alive across Flutter's
  // Create/Collect churn. Linear-scan match on (w, h, format) is fine —
  // in practice the pool holds 1–2 entries of a single size.
  std::vector<std::unique_ptr<GbmBackingStore>> store_pool_;

  size_t store_create_total_{0};
  size_t store_collect_total_{0};
  size_t store_peak_live_{0};
  size_t store_pool_hits_{0};
  size_t store_pool_misses_{0};

  mutable std::mutex surfaces_mu_;
  std::unordered_map<FlutterPlatformViewIdentifier,
                     std::shared_ptr<ICompositorSurface>>
      surfaces_;

  GLuint texture_blit_fbo_{0};

  // Plane allocation.
  std::optional<drm::planes::PlaneRegistry> plane_registry_;
  std::unique_ptr<drm::planes::Allocator> allocator_;
  drm::planes::Layer comp_layer_;  // composition layer descriptor
  bool planes_available_{false};

  // Primary plane's zpos (queried from the registry at init). Flutter
  // layer 0 is placed at this zpos so the allocator assigns it to the
  // primary plane; later layers stack above at primary_zpos_ + N.
  // Immutable on most drivers (amdgpu=2, i915=0, meson=0, …) — we pick
  // whatever the hardware advertises.
  uint64_t primary_zpos_{0};

  // Owns the MODE_ID / ACTIVE / Connector.CRTC_ID properties + mode
  // blob for atomic modesets. attach()-ed to the first commit.
  std::optional<drm::modeset::Modeset> modeset_;

  // LayerScene-driven non-framed present path. Constructed in
  // InitPlaneAllocator when !framed_; null in framed mode (the
  // primary-BG + overlay layout keeps the manual atomic path).
  // PresentLayers's non-framed branch routes per-frame add_layer /
  // find_by_identity_tag / commit through this scene; CreateBackingStore
  // produces matching LayerBufferSource wrappers stashed in StoreBaton
  // until their first Present add_layer()s them in.
  // Deferred platform-view scanout releases. drm-cxx fires a pool's on_release
  // the moment a buffer is displaced (committed over), but the buffer is still
  // scanned out until that commit's page flip completes -- so returning it to
  // the producer immediately lets the producer (a decoder) overwrite a buffer
  // the HVS is still reading, showing a later frame's pixels for one flip (a
  // visible temporal jump on the direct-scanout path; the detile-copy path was
  // insulated). Instead, hold each release here and fire it at the top of the
  // next present, after WaitForPendingFlip has confirmed the displacing flip
  // completed and the buffer is provably off the plane. The shared_ptr keeps
  // the surface alive until then. Declared before scene_ so it outlives the
  // pools whose callbacks append to it. Appended from the scene commit /
  // teardown, drained on the present thread -- guarded by its mutex.
  //
  // `fence` is the OUT_FENCE of the commit that displaced the buffer, which the
  // scene hands to on_release when the CRTC advertises OUT_FENCE_PTR. It is the
  // exact edge the hold above approximates by polling flip_pending_, so a
  // producer that can wait on a sync_file gets the precise signal and one that
  // cannot still gets the held eventfd. Empty when the driver has no
  // OUT_FENCE_PTR, when explicit sync is configured off, or on the release
  // paths that never reached a commit.
  //
  // `key` is the ScanoutKey a plane's pool cached the buffer under when
  // `from_plane`, and the bare buffer_id for a GL-composited frame.
  struct DeferredScanoutRelease {
    std::shared_ptr<ICompositorSurface> surface;
    std::uintptr_t key;
    drm::sync::SyncFence fence;
    bool from_plane;
  };
  std::mutex deferred_releases_mu_;
  std::vector<DeferredScanoutRelease> deferred_releases_;

  // The two halves of DrainDeferredScanoutReleases, for the GL fallback.
  //
  // That path has no flip wait of its own -- DrmBackend::Present owns it -- so
  // it cannot simply drain at the top the way the framed and scene paths do.
  // It takes the batch before its composite queues into it and fires the batch
  // after Present returns, which is where the displacing flip is known to have
  // completed. Take holds the mutex; fire must not, because the callbacks run
  // producer code.
  std::vector<DeferredScanoutRelease> TakeDeferredScanoutReleases();
  // Const ref even though the elements are move-only: publishing hands the
  // surface a dup of the fence, so nothing is moved out and the batch keeps
  // ownership until the caller drops it.
  static void FireDeferredScanoutReleases(
      const std::vector<DeferredScanoutRelease>& batch);

  // Surfaces of a batch fired from a flip event, kept until the next present
  // so the last reference to one is never dropped off the raster thread.
  // Guarded by deferred_releases_mu_.
  std::vector<std::shared_ptr<ICompositorSurface>> fired_on_flip_;

  std::unique_ptr<drm::scene::LayerScene> scene_;

  // Serializes scene_ between the threads that use it: the raster thread
  // (presents, collecting a store), the platform thread (pause, resume, the
  // cursor reservation), and the flip reader, which only ever try-locks so a
  // flip is never held up behind a present.
  std::mutex scene_mu_;
  // CommitReport::commit_seq of the scene's last real commit (scene_mu_).
  uint64_t scene_commit_seq_{0};
  // A flip landed while scene_mu_ was taken: whoever holds it next hands
  // back what that flip took off screen.
  std::atomic<bool> displaced_pending_{false};
  // Wakes a present holding the scene through its repaint window when a flip
  // sets displaced_pending_ (WaitForRepaintWindow).
  mutable std::mutex flip_wake_mu_;
  mutable std::condition_variable flip_wake_cv_;
  // With scene_mu_ held: when no commit is in flight, release what the last
  // commit's flip took off screen (LayerScene::release_displaced) and send
  // those releases. False when there was nothing to do.
  bool ReleaseDisplacedLocked();
  // After letting go of scene_mu_: do what a flip left for the holder.
  void AfterSceneUnlock();
  // PresentLayers with scene_mu_ held.
  bool PresentLayersLocked(const FlutterLayer** layers, size_t layer_count);

  // Embedder-side mirror of the scene's live layer set, keyed by
  // baton pointer (the same pointer set as LayerDesc::identity_tag).
  // Walked each frame to prune layers whose baton didn't appear in
  // the current FlutterLayer[] — drm-cxx's scene retains layers
  // across commits and exposes no iteration API beyond
  // find_by_identity_tag, so the prune list lives here. Single-digit
  // capacity in steady state; std::vector + linear scan is faster
  // than any hashing for that size.
  std::vector<StoreBaton*> scene_layer_batons_;

  // Sibling prune list for platform-view scene layers, keyed by their scene
  // identity_tag (one per layer of a view, from pv_layer_tags_). Same
  // rationale as scene_layer_batons_ — the scene retains layers across
  // commits, so a layer that vanished from the frame must be pruned by tag.
  std::vector<void*> scene_pv_tags_;
  PvLayerTags pv_layer_tags_;

  // Hand the pools of @p surface's scene layers the scanout keys of the
  // buffers its producer retired, so they drop those framebuffers.
  void RetireScanoutKeys(ICompositorSurface& surface);

  // Planes the scene can give layers on this CRTC.
  [[nodiscard]] size_t PlaneBudget() const;
  // The planes a frame would take, and a hash of its shape (its layers'
  // kinds, places, platform views and their layer counts). Takes nothing
  // from the producers.
  std::pair<size_t, size_t> FramePlaneDemand(const FlutterLayer** layers,
                                             size_t layer_count);
  // Planes enumerated for this CRTC at allocator init, cursor included.
  size_t crtc_plane_count_{0};
  // What those planes scan out, for the producers' scanout hints.
  PlaneFormats plane_formats_;
  // Which producers' buffers the display can scan out.
  ScanoutMemory scanout_memory_;
  // Set while frames have more layers than PlaneBudget, so that is logged
  // once per run of such frames.
  bool plane_budget_exceeded_{false};
  // Frames the scene's test() turned down, and when to ask again: about two
  // seconds at 60 Hz.
  static constexpr uint64_t kScenePlaneRetryPresents = 120;
  PlanePathBackoff scene_backoff_{kScenePlaneRetryPresents};
  // Presents in a row composited with a view's frames held, because a view
  // not yet in the scene had no new frame (PresentLayersViaScene). One such
  // present lets the next take the view onto a plane. Several views whose
  // producers submit out of step can leave one without a new frame on every
  // present, and then every present holds: the held views show each frame
  // twice. Past kSceneHoldLimit the plane path backs off instead.
  static constexpr unsigned kSceneHoldLimit = 3;
  unsigned scene_hold_streak_{0};
  // Close every fd a platform-view offer handed over, each distinct one once.
  static void CloseDmabufFds(ICompositorSurface::Dmabuf* db);

  // Per-platform-view buffer release is handled by each PV layer's
  // ExternalDmaBufPool (its OnBufferRelease returns a buffer_id to the producer
  // when it leaves scanout) plus the scene's source-retire ring on prune, so no
  // per-buffer scanout history is tracked here.

  // DRM plane id of an externally-managed cursor to reserve from the
  // scene allocator's disable-unused pass. Set by ReserveCursorPlane()
  // (from DrmBackend, once the cursor exists); applied to scene_ each
  // time the scene is built. 0 = none / legacy cursor path.
  // ApplyCursorReservation is a no-op when scene_ is null (the
  // GL-composite fallback has no scene to reserve from).
  uint32_t cursor_reserved_plane_{0};
  void ApplyCursorReservation();

  // Externally-owned HW cursor staged into each atomic commit (see
  // SetCursor). null = self-committing cursor path (the default).
  homescreen::DrmCursor* cursor_{nullptr};
  homescreen::GlCursor* gl_cursor_{nullptr};

  // Stage the cursor into every real commit of scene_ (LayerScene's commit
  // hook), once its plane is up. scene_mu_ held; no-op without both.
  void InstallCursorHook();

  // Completion of the cursor's own commits. A sink of their own: their flip
  // only lifts the latch and hands back a baton Flutter parked behind it,
  // where a frame's also rotates slots and reports what it presented.
  class CursorFlipSink final : public IFlipSink {
   public:
    explicit CursorFlipSink(DrmCompositor& owner) : owner_(owner) {}
    void OnFlipEvent(unsigned int sequence,
                     unsigned int tv_sec,
                     unsigned int tv_usec) override;

   private:
    DrmCompositor& owner_;
  };
  CursorFlipSink cursor_flip_sink_{*this};

  // The cursor thread (SetCursor): commits a move no frame carried, each time
  // it is kicked -- a move, a flip, a present letting go of the scene.
  void CursorThread();
  void KickCursor();
  // One attempt at committing the pending move. Returns when to look again
  // if a frame that should have carried it may not come; nullopt to wait for
  // a kick.
  std::optional<std::chrono::steady_clock::time_point> CommitCursorMove();
  std::thread cursor_thread_;
  std::mutex cursor_mu_;
  std::condition_variable cursor_cv_;
  bool cursor_kicked_{false};  // cursor_mu_
  bool cursor_stop_{false};    // cursor_mu_
  // When a frame last committed (CLOCK_MONOTONIC), to tell whether the frame
  // Flutter was last handed a vsync for has come.
  std::atomic<uint64_t> last_frame_commit_ns_{0};

  // Double-buffered composition buffer for layers that overflow HW planes.
  // Most apps never need one: made on first use (EnsureCompositionBuffers).
  static constexpr int kNumCompBufs = 2;
  GbmBackingStore comp_bufs_[kNumCompBufs];
  int comp_idx_{0};
  bool comp_bufs_valid_{false};

  // ── Framed mode (fb_w < mode_w or fb_h < mode_h) ──────────────────
  // amdgpu DC (and some other atomic drivers) reject a primary plane
  // whose CRTC rect doesn't cover the full CRTC. For framed configs we
  // pin the primary plane to a mode-sized opaque BG FB and drive the
  // framed composition buffer on an overlay plane at the letterbox
  // offset. bg_store_ is filled with black once at init and never
  // changes; only the overlay's FB_ID flips per frame.
  bool framed_{false};
  GbmBackingStore bg_store_{};
  bool bg_store_valid_{false};
  // Create bg_store_ (mode-sized, opaque black, single-buffered) if it is not
  // there yet. GL context current. False, logged as @p what, on failure.
  bool EnsureBgStore(uint32_t format, const char* what);

  // The scene path's bottom layer for a frame with no backing store under its
  // platform views: bg_store_ on the primary, as the framed and direct-overlay
  // paths have. Without it the primary showed whatever the modeset left there
  // -- and nothing at all once the scene turns off, on its first commit, the
  // planes it did not light, which a display that needs its primary covered
  // refuses.
  StoreBaton scene_bg_baton_{this, &bg_store_, nullptr};
  FlutterLayer scene_bg_layer_{};
  uint32_t framed_primary_id_{0};
  uint32_t framed_overlay_id_{0};
  uint64_t framed_overlay_zpos_{0};
  // That overlay takes Flutter's buffers, bottom row first; and it said so but
  // refused one.
  bool framed_direct_{false};
  bool framed_direct_refused_{false};
  bool refuse_framed_direct_for_test_{false};
  uint64_t framed_direct_frames_{0};
  drm::PropertyStore framed_props_;

  // PresentOwnComposite's primary plane and its cached properties (with the
  // other planes' on this CRTC, which each commit disables).
  uint32_t own_primary_id_{0};
  drm::PropertyStore own_props_;
  bool own_composite_ready_{false};
  bool own_composite_failed_{false};

  // ── Direct-overlay mode (zero-copy scene present) ─────────────────
  // For non-framed configs on hardware whose PRIMARY plane lacks
  // REFLECT_Y (amdgpu DC, RPi5 vc4) but whose overlays support it: pin
  // an opaque BG to the primary (full CRTC coverage, as amdgpu DC
  // requires) and direct-scan the single Flutter backing store on a
  // REFLECT_Y-capable overlay so the GL-rendered (bottom-up) bits flip
  // to scanout order without a copy. Reuses framed_primary_id_ (the BG
  // target), framed_props_ (cached plane props), and bg_store_ (the
  // opaque BG) — same plane shape as framed mode, but the overlay
  // direct-scans the BS instead of carrying a composited buffer.
  // direct_overlay_mode_ gates PresentDirectOverlay in PresentLayers;
  // it stays false (and the scene_ path runs) when the primary already
  // supports REFLECT_Y or no overlay qualifies.
  bool direct_overlay_mode_{false};
  uint32_t direct_overlay_id_{0};
  uint64_t direct_overlay_zpos_{0};

  // Atomic-commit flip state. Written by
  // DrmBackend::UnifiedPageFlipHandler → OnFlipComplete on the
  // platform task runner thread (when the kernel reports flip
  // completion); also written false on session pause / resume. Read
  // by the rasterizer thread inside WaitForPendingFlip and on the
  // commit paths. Atomic because the writes and reads cross threads.
  std::atomic<bool> flip_pending_{false};

  // Platform-view frames on their way to the screen, reported through each
  // view's presentation sink when the flip that shows them completes.
  PresentationTracker presentation_;
  // Serial of the latest atomic commit handed to the tracker, which the next
  // flip event reports. Written on the raster thread before the commit,
  // read on the flip thread.
  std::atomic<uint64_t> atomic_serial_{0};
  // The output's refresh period, for the reports.
  uint32_t refresh_ns_{0};
  // The last flip's vblank timestamp (flip thread writes, raster reads), and
  // how far before the next vblank a present latches and commits (0 = at
  // once).
  std::atomic<uint64_t> last_flip_ns_{0};
  std::atomic<uint64_t> repaint_window_ns_{0};
  // The window's floor and whether it adapts (both fixed at construction), and
  // the vblank the flip in flight is meant for (raster writes, the flip thread
  // reads; 0 = none), so the flip can tell whether its commit missed.
  uint64_t repaint_window_base_ns_{0};
  bool repaint_window_adapts_{true};
  std::atomic<uint64_t> commit_target_ns_{0};
  // The vblank the present in progress waited for (raster thread only; 0 =
  // none). Becomes commit_target_ns_ when its flip is armed, not before: the
  // next present starts while this flip is still in flight, and must not
  // replace the target that flip is judged against.
  uint64_t window_target_ns_{0};
  // Also ends the composite timed since the window opened: every present
  // path arms straight before its commit.
  void ArmCommitTarget() {
    commit_target_ns_.store(std::exchange(window_target_ns_, 0),
                            std::memory_order_release);
    TrackComposite();
  }
  // How long a held present takes from its window opening to its commit,
  // smoothed (TrackCompositeNs): the composite the window has to leave room
  // for (#995). Raster thread only, as is when the one in progress started
  // (0 = none).
  uint64_t composite_ns_{0};
  uint64_t composite_start_ns_{0};
  // A fenced scene frame is still being drawn when it is committed.  When it
  // started and what the CPU spent, until its fence says when the GPU was done.
  // Raster thread only, like the two above.
  bool scene_frame_fenced_{false};
  uint64_t fenced_start_ns_{0};
  uint64_t fenced_cpu_ns_{0};
  // That fence.  Locked, as the platform thread asks for it too
  // (SceneFencePending).
  mutable std::mutex scene_fence_mu_;
  drm::sync::SyncFence scene_fence_;
  // Set before such a frame is committed, and cleared as its flip completes.
  std::atomic<bool> flip_fenced_{false};
  // Raster thread only.  When Flutter began to draw the frame being presented,
  // when it was done, and whether the flip ahead was still in flight then; and
  // the same of the last frame committed, for when its fence is retired.
  struct DrawTime {
    uint64_t start_ns{0};
    uint64_t end_ns{0};
    bool behind{false};
  };
  DrawTime presenting_;
  DrawTime committed_;
  LateFrameCatchUp catch_up_;
  // The same of the last frame shown with a page flip.  Its composite waits for
  // the flip ahead, so it is timed in two parts.  Without the fences the time
  // is not known.
  struct PageFlipDraw {
    DrawTime scene;
    uint64_t waited_ns{0};
    drm::sync::SyncFence scene_fence;
    drm::sync::SyncFence composite_fence;
  };
  PageFlipDraw page_flip_;
  std::atomic<uint64_t> caught_up_{0};
  // Scene frames committed with a fence.  For tests.
  uint64_t scene_frames_fenced_{0};

  // ─── Frame queue ─────────────────────────────────────────────────────────
  // A frame of one backing store that is done before the flip ahead of it is
  // left to the queue thread, which commits it once that flip lands, and the
  // raster thread goes on to the next frame.  One frame at a time: the next
  // present waits for the queue to empty before it does anything.

  struct QueuedFrame {
    GbmBackingStore* store;
    size_t slot;
    drm::sync::SyncFence fence;
  };
  // What the last scene commit showed, when that was one backing store alone.
  // Only a frame just like it is queued: a commit that changes no more than
  // the framebuffer needs no plane search and no fallback.  Raster thread.
  struct PlainFrame {
    bool valid{false};
    FlutterPoint offset{};
    FlutterSize size{};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t format{0};
    uint64_t modifier{0};
    // Whether @p now is shown as this frame was: the same place, from a buffer
    // of the same kind.
    [[nodiscard]] bool Matches(const PlainFrame& now) const;
  };
  // What @p store at @p layer looks like to a plane.
  static PlainFrame PlainFrameOf(const FlutterLayer& layer,
                                 const GbmBackingStore& store);
  [[nodiscard]] bool TryQueueFrame(const FlutterLayer** layers,
                                   size_t layer_count);
  void QueueLoop();
  void CommitQueued(QueuedFrame frame);
  // Returns false if the kernel refused the frame.  Called with scene_mu_ held.
  bool CommitQueuedLocked(QueuedFrame& frame);
  // Until no frame is queued.  Never with scene_mu_ held, which the queue
  // thread takes to commit.
  void WaitForQueue();
  void StopQueue();
  // The queue can be used here; it decides for itself when (GovernQueue); and
  // it is in use.  Raster thread, once constructed.
  bool queue_enabled_{false};
  bool queue_auto_{false};
  bool queue_on_{false};
  FrameQueueGovernor governor_{0};
  // Turns the queue on or off for the frame about to be presented.
  void GovernQueue(const FlutterLayer** layers, size_t layer_count);
  // Adds the buffer the queue needs.  Turns the queue off for good if it
  // cannot.
  [[nodiscard]] bool GrowForQueue(GbmBackingStore& store);
  // Frees that buffer again once the queue was found to be no help.  Raster
  // thread, context current, nothing queued.
  void ShrinkAfterQueue();
  PlainFrame plain_;
  // The layer a lone backing store is shown on, whichever store it is: Flutter
  // presents another one each frame.
  StoreBaton lone_baton_{};
  GbmBackingStoreLayerSource* lone_source_{nullptr};
  std::mutex queue_mu_;
  std::condition_variable queue_cv_;
  std::optional<QueuedFrame> queued_;
  bool queue_busy_{false};
  bool queue_stop_{false};
  // queued_ or queue_busy_, for readers that do not take the lock.
  std::atomic<bool> queue_active_{false};
  // The last queued frame was refused: the next one is presented in full.
  std::atomic<bool> queue_refused_{false};
  std::atomic<uint64_t> frames_queued_{0};
  std::atomic<uint64_t> scene_tests_{0};

  // Raster thread only.  When Flutter began to draw the frame it is drawing, 0
  // between frames and on an output that does not pace it, and whether the
  // frame before took longer to draw than a refresh lasts.  The wait for a flip
  // or the queue does not count: with the GPU as the limit an early start adds
  // delay and no frames.
  uint64_t draw_start_ns_{0};
  bool last_draw_slow_{false};
  std::atomic<uint64_t> early_starts_{0};
  // Raster thread only.  Frames in a row that were queued although they took
  // less than half a refresh to draw, and how many of them to see before a
  // vblank is skipped: doubled each time, in case they queue for a reason a
  // skip does not cure, and reset by a frame slow to draw.
  void DrainQueueWhenQuick(bool queued);
  static constexpr uint32_t kQuickQueuedMin = 15;
  static constexpr uint32_t kQuickQueuedMax = 960;
  uint32_t quick_queued_{0};
  uint32_t quick_queued_limit_{kQuickQueuedMin};
  uint64_t last_draw_ns_{0};
#if defined(UNIT_TEST)
  std::atomic<bool> refuse_queued_for_test_{false};
  std::atomic<bool> refuse_scene_commit_for_test_{false};
#endif
  std::thread queue_thread_;
  // How long the window held the last present (0 = not held). Raster thread
  // only; for tests.
  uint64_t last_hold_ns_{0};
  void TrackComposite();
  // The window presents wait for now: repaint_window_ns_, widened to fit the
  // composite, or 0 when no window can (EffectiveRepaintWindowNs). Published
  // as the latch lead.
  std::atomic<uint64_t> effective_window_ns_{0};
  // After a flip shown at @shown_ns: widen or ease the window.
  void AdaptRepaintWindow(uint64_t shown_ns);
  // LatchLeadNs(), worked out on the raster thread from state only it touches.
  std::atomic<uint32_t> latch_lead_ns_{0};
  void PublishLatchLead();
  // Hand this frame's notes to the tracker under a new serial and publish that
  // serial, both *before* the commit. OnFlipEvent reads atomic_serial_ to
  // decide which serial a flip showed, so a serial published after the ioctl
  // means an early event attributes the flip to the previous frame -- and then
  // every later flip reports one frame behind, for good. Returns the serial.
  [[nodiscard]] uint64_t StagePresentation();
  // The commit was accepted. Counts the frame, and reports it at once when the
  // commit was blocking and no flip event will follow.
  void SettlePresentation(uint64_t serial, bool blocking);
  // The commit never happened: roll the serial back and return the notes to the
  // frame being built. Safe because every present path waits out the previous
  // flip before committing, so no event is outstanding when this runs -- the
  // only event this serial could name is the one that will never arrive.
  void WithdrawPresentation(uint64_t serial);

  // Stages the presentation notes before a commit and withdraws them unless the
  // commit was accepted. Same shape as ScopedFlipArm and ScopedSlotPublish, for
  // the same reason: several failure exits per path, each of which used to have
  // nothing to undo because the staging happened afterwards.
  class ScopedPresentation {
   public:
    ScopedPresentation(DrmCompositor& owner, bool blocking)
        : owner_(owner),
          serial_(owner.StagePresentation()),
          blocking_(blocking) {}
    ~ScopedPresentation() { Abort(); }

    ScopedPresentation(const ScopedPresentation&) = delete;
    ScopedPresentation& operator=(const ScopedPresentation&) = delete;
    ScopedPresentation(ScopedPresentation&&) = delete;
    ScopedPresentation& operator=(ScopedPresentation&&) = delete;

    /// The commit was accepted: count the frame and, for a blocking commit,
    /// report it now.
    void Commit() noexcept {
      if (!live_) {
        return;
      }
      live_ = false;
      owner_.SettlePresentation(serial_, blocking_);
    }
    /// The commit never happened.
    void Abort() noexcept {
      if (!live_) {
        return;
      }
      live_ = false;
      owner_.WithdrawPresentation(serial_);
    }
    [[nodiscard]] uint64_t serial() const noexcept { return serial_; }

   private:
    DrmCompositor& owner_;
    uint64_t serial_;
    bool blocking_;
    bool live_{true};
  };
  // A flip's time as a report.
  [[nodiscard]] PresentationTime FlipTime(unsigned int sequence,
                                          unsigned int tv_sec,
                                          unsigned int tv_usec) const;
  // Now, for a frame shown with no flip event to time it.
  [[nodiscard]] PresentationTime NowTime() const;

  // Backing-store slot release pipeline. PresentLayers pushes the
  // just-committed Pending slots onto in_flight_slots_ on the
  // rasterizer thread; OnFlipComplete pops them on the platform task
  // runner thread when PAGE_FLIP_EVENT arrives. The slots currently
  // being scanned out are tracked in scanning_slots_ so they can be
  // freed at the NEXT flip event (the event that displaces them as
  // the active scanout).
  struct SlotRef {
    GbmBackingStore* store;
    size_t slot_idx;
  };
  std::mutex slot_pipeline_mu_;
  std::deque<std::vector<SlotRef>> in_flight_slots_;
  std::vector<SlotRef> scanning_slots_;

  // Which slot Flutter renders into next. Prefers one the release pipeline
  // has marked Free, which is what keeps Flutter off a buffer the kernel is
  // still scanning out; falls back to the next index when nothing is Free.
  // Caller holds slot_pipeline_mu_, because Slot::state is also written by
  // the flip handler.
  [[nodiscard]] size_t ChooseRenderSlotLocked(GbmBackingStore& store);
  // One store's pending FBO rebind, decided under the lock and performed
  // outside it -- GL calls must not hold up the flip handler.
  struct PendingRotation {
    GbmBackingStore* store;
    size_t next_idx;
  };
  // The slots this frame's commit scans out, before any rotation. Raster
  // thread only: reads active_idx, which no other thread touches.
  [[nodiscard]] static std::vector<SlotRef> ActiveSlotsOf(
      const std::vector<GbmBackingStore*>& stores);
  // Points Flutter's next frame at another buffer of @p store than the one
  // just committed.
  void RotateShownStore(GbmBackingStore& store,
                        const std::vector<SlotRef>& shown,
                        bool blocking);

  // Takes this frame's committed slots into the release pipeline *before* the
  // commit. A NONBLOCK commit's PAGE_FLIP_EVENT can be dispatched before the
  // ioctl returns; a generation pushed afterwards is popped one event late for
  // the rest of the session, so every slot is then freed a vblank late. That
  // lag is what makes a pool of 2 unsafe. Inert for a blocking commit, which
  // gets no event and is settled by the caller after the fact.
  class ScopedSlotPublish {
   public:
    ScopedSlotPublish(DrmCompositor& owner,
                      std::vector<SlotRef> slots,
                      bool nonblocking);
    ~ScopedSlotPublish();

    ScopedSlotPublish(const ScopedSlotPublish&) = delete;
    ScopedSlotPublish& operator=(const ScopedSlotPublish&) = delete;
    ScopedSlotPublish(ScopedSlotPublish&&) = delete;
    ScopedSlotPublish& operator=(ScopedSlotPublish&&) = delete;

    /// The commit was accepted: the pipeline owns these slots now.
    void Commit() noexcept { live_ = false; }
    /// The commit never happened: take them back out and mark them Active
    /// again, so the next rotation may reuse them.
    void Abort() noexcept;
    /// What was published, for the caller's own bookkeeping.
    [[nodiscard]] const std::vector<SlotRef>& slots() const { return slots_; }

   private:
    DrmCompositor& owner_;
    std::vector<SlotRef> slots_;
    bool live_;
  };

  // Choose each store's next render slot and mark it Active, after the commit.
  // Fills @p rotations; takes the lock itself.
  void ChooseNextSlots(const std::vector<GbmBackingStore*>& stores,
                       std::vector<PendingRotation>& rotations);
  // Perform the rebinds RotateCommittedSlots chose. Returns true if any ran,
  // so the caller knows whether to restore the default FBO.
  bool ApplyRotations(const std::vector<PendingRotation>& rotations);
  // How often the Free gate found nothing and fell back to round-robin, and
  // how many slots it rotated in total. The second exists so a test can prove
  // it exercised this path rather than passing because nothing ran.
  uint64_t slot_gate_misses_{0};
  uint64_t slot_rotations_{0};
  bool warned_slot_gate_{false};

#if defined(UNIT_TEST)
 public:
  /// Times the Free gate found no free slot. Zero is the healthy value: a
  /// non-zero count means a generation reached the pipeline late and every
  /// slot is now accounted for, so the next render reuses a live buffer.
  [[nodiscard]] uint64_t SlotGateMissesForTest() const {
    return slot_gate_misses_;
  }
  /// Scene frames the display waited for the GPU on, rather than this thread.
  [[nodiscard]] uint64_t SceneFramesFencedForTest() const {
    return scene_frames_fenced_;
  }
  /// Frames Flutter was told to start before their vblank.
  [[nodiscard]] uint64_t CaughtUpForTest() const {
    return caught_up_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint64_t EarlyStartsForTest() const {
    return early_starts_.load(std::memory_order_acquire);
  }
  /// Whether frames are queued now, and the decision may still go the other
  /// way.
  [[nodiscard]] bool QueueOnForTest() const { return queue_on_; }
  /// Has the display refuse Flutter's buffer the next time it is offered one.
  void RefuseFramedDirectForTest() { refuse_framed_direct_for_test_ = true; }
  /// Framed frames shown from Flutter's own buffer.
  [[nodiscard]] uint64_t FramedDirectFramesForTest() const {
    return framed_direct_frames_;
  }
  /// Frames whose planes were tested before the commit.
  [[nodiscard]] uint64_t SceneTestsForTest() const {
    return scene_tests_.load(std::memory_order_acquire);
  }
  /// Has the display refuse the next frame the scene commits.
  void RefuseNextSceneCommitForTest() { refuse_scene_commit_for_test_ = true; }
  /// Frames the queue thread committed.
  [[nodiscard]] uint64_t FramesQueuedForTest() const {
    return frames_queued_.load(std::memory_order_acquire);
  }
  void RefuseNextQueuedFrameForTest() { refuse_queued_for_test_ = true; }
  // As if the queue had been tried and was no help.
  void RefuseQueueForTest() {
    queue_auto_ = true;
    queue_on_ = false;
  }
  [[nodiscard]] size_t MostStoreBuffersForTest() const {
    size_t most = 0;
    for (const auto& [baton, store] : stores_) {
      most = std::max(most, store->pool_size);
    }
    for (const auto& store : store_pool_) {
      most = std::max(most, store->pool_size);
    }
    return most;
  }
  [[nodiscard]] bool HasCompositionBuffersForTest() const {
    return comp_bufs_valid_;
  }
  [[nodiscard]] bool HasNativeFenceForTest() const {
    return has_native_fence_sync_;
  }
  /// The repaint window now, as missed and on-time flips have adapted it.
  [[nodiscard]] uint64_t RepaintWindowNsForTest() const {
    return repaint_window_ns_.load(std::memory_order_relaxed);
  }
  /// The composite estimate the window allows for (#995). Read after the
  /// presents, on the test's thread.
  [[nodiscard]] uint64_t CompositeNsForTest() const { return composite_ns_; }
  /// Forgets the composite estimate, so the next present waits for the
  /// window as set and not one widened to fit a slow composite. A software
  /// renderer's composite can take most of a refresh, which leaves no window
  /// at all (EffectiveRepaintWindowNs). On the test's thread, between
  /// presents.
  void ForgetCompositeTimeForTest() {
    composite_ns_ = 0;
    composite_start_ns_ = 0;
  }
  /// How long the window held the last present, as the present worked it
  /// out: 0 for one that committed at once. What a case can assert on
  /// without timing the call, which a loaded machine stretches.
  [[nodiscard]] uint64_t LastHoldNsForTest() const { return last_hold_ns_; }
  /// The window the last held present waited for.
  [[nodiscard]] uint64_t EffectiveRepaintWindowNsForTest() const {
    return effective_window_ns_.load(std::memory_order_relaxed);
  }
  /// Slots rotated, so a test can assert it reached the rotate at all.
  [[nodiscard]] uint64_t SlotRotationsForTest() const {
    return slot_rotations_;
  }
  /// Runs on the raster thread immediately after a commit ioctl returns, with
  /// the flip in flight -- the window in which its completion may be
  /// dispatched. A test blocks here to force that order. Never set outside
  /// tests.
  std::function<void()> on_commit_returned_;
  /// The output this compositor scans out on.
  [[nodiscard]] const DrmOutputContext& OutputForTest() const { return out_; }
  /// Pooled stores that still hold an MSAA target.
  [[nodiscard]] size_t PooledMsaaTargetsForTest() const {
    return static_cast<size_t>(
        std::count_if(store_pool_.begin(), store_pool_.end(),
                      [](const auto& s) { return s && s->msaa_fbo != 0; }));
  }

 private:
#endif

  // First atomic commit after Create(). The kernel needs the modeset
  // flag + a blocking commit; subsequent commits use NONBLOCK +
  // PAGE_FLIP_EVENT.
  bool plane_mode_set_{false};

  // Set once we hit an unrecoverable atomic-commit failure. All future
  // frames route through PresentViaGlFallback until restart.
  bool fallback_latched_{false};

  // GL-fallback call-site tally (IVI_DRM_FALLBACK_TRACE). Raster thread only,
  // like the rest of the present path, so it needs no lock. Keyed by the line
  // the fallback was taken from; ordered so the log reads in file order.
  static constexpr uint64_t kFallbackTraceWindow = 120;
  std::map<int, uint64_t> fallback_sites_;
  uint64_t fallback_entries_{0};
  // The last present was a scene commit, so the CRTC's planes are as the scene
  // left them; the GL fallback hands them back before its flip. Raster thread.
  bool scene_owns_crtc_{false};
  // The same for a direct-overlay commit, or a composite of our own.
  bool atomic_owns_crtc_{false};
  // The planes were changed behind the scene's back: its next commit writes
  // every property rather than its diff. Raster thread.
  bool scene_stale_{false};
  // A scene commit since the last ReleaseSceneHold put a platform view's buffer
  // on a plane, or retired one, so the scene may still hold a producer's
  // buffer. Raster thread.
  bool scene_holds_pv_{false};
  // GL took the CRTC from a scene that holds platform-view buffers; they go
  // back once the flip that turns the overlays off has landed. Raster thread.
  bool scene_hold_pending_{false};
  // The scene was rebound to return its buffers, so its next commit modesets
  // and must block. Raster thread.
  bool scene_rebound_{false};

  // Return every platform-view buffer the scene holds to its producer, once GL
  // owns the CRTC and none of them can be on screen. The scene commits only on
  // the plane path, so without this a buffer it held stays held for as long as
  // GL keeps the CRTC -- for good once the fallback latches.
  void ReleaseSceneHold();

  // Consecutive scene-commit EBUSY count. EBUSY is transient -- a new plane
  // (e.g. a platform view appearing) committed NONBLOCK against a still-pending
  // flip during the GL->scene transition. Such a frame is skipped and retried
  // next present rather than permanently latching GL fallback; the latch is
  // taken only if EBUSY persists past kSceneEbusyRetryLimit frames. Reset on
  // any successful scene commit.
  static constexpr unsigned kSceneEbusyRetryLimit = 60;  // ~1s at 60fps
  unsigned scene_ebusy_streak_{0};

  // Session-pause gate. Set by DrmBackend::OnSessionPaused (libseat
  // disable_seat) and cleared by OnResume on libseat enable_seat. Read
  // by the Present* entry points on the rasterizer thread; written on
  // DrmSession's dispatch thread — must be atomic.
  std::atomic<bool> paused_{false};
  std::atomic<bool> unplugged_{false};

  // RequestOutputMode's latch, consumed at the top of PresentLayers.
  struct PendingOutputMode {
    drmModeModeInfo mode;
    uint32_t fb_w;
    uint32_t fb_h;
    uint32_t render_w;
    uint32_t render_h;
  };
  std::mutex pending_mode_mu_;
  std::optional<PendingOutputMode> pending_mode_;
  std::atomic<bool> pending_mode_set_{false};
  void ApplyPendingOutputMode();

  // Probed once in InitPlaneAllocator: true iff at least one plane on
  // the CRTC has reflect-y in its rotation bitmask. Gates the
  // direct-scanout fast path in PresentLayers — without REFLECT_Y
  // available somewhere, BS pixels (rendered bottom-up via GL) would
  // scan out upside-down, so the layer must go through GL composition
  // instead. Per-plane gating (not primary-only) so that hardware
  // where overlays support rotation but primary doesn't can still
  // benefit on the layers where the allocator can use an overlay.
  bool any_plane_supports_reflect_y_{false};
  // Set the first time an atomic scene test is rejected, so the per-frame
  // warning is logged once rather than every frame; cleared when one succeeds.
  bool scene_test_rejected_{false};

  // Probed once in InitPlaneAllocator: true iff the PRIMARY plane's
  // rotation bitmask includes REFLECT_Y. When false but
  // any_plane_supports_reflect_y_ is true, the non-framed path can't
  // direct-scan the bottom-up BS on the primary (REFLECT_Y write →
  // EINVAL on amdgpu DC / vc4), so it routes through direct-overlay
  // mode (BG on primary, BS on a REFLECT_Y overlay) instead.
  bool primary_supports_reflect_y_{false};

  // One-shot diagnostic: log on the first PresentLayers entry after a
  // resume so a stuck Flutter frame pacer is visible. Cleared by
  // OnResume, set on entry.
  bool resume_pending_logged_{false};

  // Per-frame composite-path profiling state. Opaque struct in
  // drm_compositor.cc so the header doesn't need <chrono>/<atomic>.
  // Only mutated on the rasterizer thread (PresentFramed /
  // PresentLayers), so no synchronization.
  struct FrameProfileState;
  std::unique_ptr<FrameProfileState> profile_;

 public:
  // Queried by DrmBackend to decide whether .present should be a no-op
  // (plane path active) or run the legacy eglSwapBuffers + drmModePageFlip
  // path (fallback latched or plane path disabled).
  [[nodiscard]] bool fallback_latched() const { return fallback_latched_; }
  [[nodiscard]] bool planes_active() const {
    return planes_available_ && !fallback_latched_;
  }
};
