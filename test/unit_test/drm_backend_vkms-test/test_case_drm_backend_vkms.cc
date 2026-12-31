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

// The GL-composited platform-view release path, on a real compositor.
//
// #530: a platform view that the compositor draws through a texture never
// reaches a plane, so the scanout retire that fires OnScanoutRelease never
// happens for it. Three separate things had to be right before a producer got
// its buffer back, and each hid the next -- the frame has to be queued at the
// composite site, the queue has to be drained on the path that present
// actually takes, and the plane id has to be cleared so nothing downstream
// reads a stale "still on a plane".
//
// None of that is reachable from a mock. It needs a DrmCompositor, which needs
// a DrmBackend, which needs a card, GBM and EGL. vkms supplies the card: it is
// display-only, needs no root beyond membership of the video group, and is
// already what the leased-lease tier uses. Every case skips rather than fails
// when it is absent.
//
//   sudo modprobe vkms
//   ./homescreen_drm_backend_vkms_ut_test_driver

#include "backend/backend_registry.h"
#include "backend/drm_kms_egl/driver_probe.h"
#include "backend/drm_kms_egl/drm_backend.h"
#include "backend/drm_kms_egl/drm_compositor.h"
#include "backend/drm_kms_egl/drm_cursor.h"
#include "backend/drm_kms_egl/drm_other_card.h"
#include "backend/drm_kms_egl/gl_state_guard.h"
#include "backend/drm_kms_egl/plane_hand_back.h"
#include "backend/register_backends.h"
#include "config/common.h"
#include "configuration/configuration.h"
#include "display/drm_display.h"
#include "display/drm_mode_list.h"
#include "display/icursor_shape_sink.h"
#include "engine_switches.h"
#include "logging/logger.hpp"
#include "platform/homescreen/flutter_desktop_engine_state.h"
#include "platform/homescreen/flutter_desktop_texture_registrar.h"
#include "platform/homescreen/flutter_desktop_view_controller_state.h"
#include "platform/homescreen/platform_views/egl_dmabuf_import.h"
#include "platform/homescreen/platform_views/platform_view_host.h"
#include "platform/homescreen/platform_views/platform_view_registry.h"
#include "vsync/frame_clock.h"
// FlutterDesktopViewControllerState only forward-declares TextInputPlugin but
// holds it by unique_ptr, so destroying a controller state needs the complete
// type here.
#include "platform/homescreen/text_input_plugin.h"
#include "view/compositor_surface_interface.h"
#include "view/flutter_view.h"

#include "scanout_order.h"

#include "ihs/platform_view.h"
#include "ihs/platform_view_host.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>

extern "C" {
#include <dirent.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
}

#include <GLES2/gl2.h>

#if IHS_TEST_HAVE_CAPTURE
#include "capture/png.hpp"
#include "capture/snapshot.hpp"
#endif

#include <gtest/gtest.h>

#include "task_runner.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace {

// The vkms card and the connector's preferred mode, or empty when there is no
// vkms to be had.
struct VkmsCard {
  std::string path;
  uint32_t mode_w{0};
  uint32_t mode_h{0};
  // What the connector scan saw, so a skip can say which half failed.
  int connectors{0};
  int connected{0};
  // Overlay planes the card exposes. Zero on a default vkms: enable_overlay
  // defaults off, and without an overlay the driver probe disables the plane
  // compositor, so the framed path does not exist to be tested.
  int overlays{0};

  [[nodiscard]] bool ok() const { return !path.empty() && mode_w != 0; }
};

// Descriptors this process holds. What it measures across a loop is what the
// loop left behind, so callers compare two samples rather than a ceiling.
// Same approach as mcp_transport-test and lease_client-test.
int CountOpenFds() {
  int count = 0;
  DIR* dir = ::opendir("/proc/self/fd");
  if (dir == nullptr) {
    return 0;
  }
  while (::readdir(dir) != nullptr) {
    ++count;
  }
  ::closedir(dir);
  return count;
}

// Overlay planes on @p fd. Needs UNIVERSAL_PLANES, which is also what the
// backend sets before it counts them.
int CountOverlayPlanes(int fd) {
  if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0) {
    return 0;
  }
  drmModePlaneRes* pres = drmModeGetPlaneResources(fd);
  if (pres == nullptr) {
    return 0;
  }
  int overlays = 0;
  for (uint32_t i = 0; i < pres->count_planes; ++i) {
    drmModeObjectProperties* props =
        drmModeObjectGetProperties(fd, pres->planes[i], DRM_MODE_OBJECT_PLANE);
    if (props == nullptr) {
      continue;
    }
    for (uint32_t p = 0; p < props->count_props; ++p) {
      drmModePropertyRes* prop = drmModeGetProperty(fd, props->props[p]);
      if (prop == nullptr) {
        continue;
      }
      if (std::string(prop->name) == "type" &&
          props->prop_values[p] == DRM_PLANE_TYPE_OVERLAY) {
        overlays++;
      }
      drmModeFreeProperty(prop);
    }
    drmModeFreeObjectProperties(props);
  }
  drmModeFreePlaneResources(pres);
  return overlays;
}

VkmsCard FindVkms() {
  VkmsCard out;
  for (int i = 0; i < 8; ++i) {
    const std::string path = "/dev/dri/card" + std::to_string(i);
    const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
      continue;
    }
    drmVersionPtr v = drmGetVersion(fd);
    const bool is_vkms =
        v != nullptr && v->name != nullptr && std::string(v->name) == "vkms";
    if (v != nullptr) {
      drmFreeVersion(v);
    }
    if (!is_vkms) {
      ::close(fd);
      continue;
    }
    out.path = path;
    out.overlays = CountOverlayPlanes(fd);
    if (drmModeRes* res = drmModeGetResources(fd); res != nullptr) {
      for (int c = 0; c < res->count_connectors; ++c) {
        drmModeConnector* conn = drmModeGetConnector(fd, res->connectors[c]);
        if (conn == nullptr) {
          continue;
        }
        out.connectors++;
        if (conn->connection == DRM_MODE_CONNECTED) {
          out.connected++;
        }
        // First usable connector wins; the loop still visits the rest so the
        // counts above describe the whole card rather than the prefix that was
        // scanned before a match.
        if (out.mode_w == 0 && conn->connection == DRM_MODE_CONNECTED &&
            conn->count_modes > 0) {
          out.mode_w = conn->modes[0].hdisplay;
          out.mode_h = conn->modes[0].vdisplay;
        }
        drmModeFreeConnector(conn);
      }
      drmModeFreeResources(res);
    }
    ::close(fd);
    break;
  }
  return out;
}

// A platform-view surface that reports a GL texture and records what the
// compositor did to it.
//
// The buffer id it reports is 0 on purpose. 0 is ring slot 0, not a "this
// surface does not track ids" sentinel, and treating it as one is what left
// slot 0 unreleased: every release-fence timeout in a 100k-splat run was slot
// 0 and no other. A fake that reported 1 would pass against the broken code.
class FakePlatformView : public ICompositorSurface {
 public:
  explicit FakePlatformView(FlutterPlatformViewIdentifier id) : id_(id) {}

  bool OnCreateBackingStore(const FlutterBackingStoreConfig*,
                            FlutterBackingStore*) override {
    return false;
  }
  bool OnCollectBackingStore(const FlutterBackingStore*) override {
    return true;
  }
  bool OnPresent(const FlutterLayer*) override {
    presents_++;
    return true;
  }
  [[nodiscard]] FlutterPlatformViewIdentifier GetIdentifier() const override {
    return id_;
  }

  // Counted: for a real view each call may import the latest frame.
  [[nodiscard]] uint32_t GetGlTextureName() const override {
    imports_++;
    return tex_;
  }
  [[nodiscard]] int32_t GetGlTextureWidth() const override { return 16; }
  [[nodiscard]] int32_t GetGlTextureHeight() const override { return 16; }
  [[nodiscard]] uint32_t GetGlTextureBufferId() const override { return 0; }
  [[nodiscard]] GlLayerTexture GetLayerGlTexture(size_t index) const override {
    GlLayerTexture out = ICompositorSurface::GetLayerGlTexture(index);
    if (cropped_) {
      out.geometry.src = RectF{0, 0, 8, 8};
    }
    return out;
  }

  void OnScanoutRelease(uint32_t buffer_id) override {
    const std::lock_guard<std::mutex> lock(mu_);
    released_.push_back(buffer_id);
  }
  void SetScanoutPlane(uint32_t plane_id) override {
    const std::lock_guard<std::mutex> lock(mu_);
    planes_.push_back(plane_id);
  }

  void set_texture(uint32_t tex) { tex_ = tex; }
  // Show a crop of the image, which takes the layered draw path.
  void set_cropped(bool cropped) { cropped_ = cropped; }
  [[nodiscard]] int32_t width() const { return 16; }
  [[nodiscard]] int presents() const { return presents_; }
  [[nodiscard]] int imports() const { return imports_; }

  [[nodiscard]] std::vector<uint32_t> released() const {
    const std::lock_guard<std::mutex> lock(mu_);
    return released_;
  }
  [[nodiscard]] std::vector<uint32_t> planes() const {
    const std::lock_guard<std::mutex> lock(mu_);
    return planes_;
  }

 private:
  const FlutterPlatformViewIdentifier id_;
  uint32_t tex_{0};
  bool cropped_{false};
  int presents_{0};
  mutable int imports_{0};
  mutable std::mutex mu_;
  std::vector<uint32_t> released_;
  std::vector<uint32_t> planes_;
};

// A scanout-capable dma-buf filled with a flat color.
//
// Allocated through GBM on the card itself. vkms has no render node, so there
// is no GPU to render into it -- but the scene path never renders a platform
// view's buffer, it hands it straight to a KMS plane, which is the whole point
// of that path and exactly what this has to exercise. Linear and XRGB8888
// because that is what the plane accepts and what makes the CPU fill trivial.
class GbmSolidBuffer {
 public:
  bool Create(int card_fd, uint32_t w, uint32_t h, uint32_t argb) {
    dev_ = gbm_create_device(card_fd);
    if (dev_ == nullptr) {
      return false;
    }
    bo_ = gbm_bo_create(dev_, w, h, GBM_FORMAT_XRGB8888,
                        GBM_BO_USE_SCANOUT | GBM_BO_USE_LINEAR);
    if (bo_ == nullptr) {
      return false;
    }
    void* map_data = nullptr;
    uint32_t stride = 0;
    void* ptr =
        gbm_bo_map(bo_, 0, 0, w, h, GBM_BO_TRANSFER_WRITE, &stride, &map_data);
    if (ptr == nullptr) {
      return false;
    }
    for (uint32_t y = 0; y < h; ++y) {
      auto* row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(ptr) +
                                              static_cast<size_t>(y) * stride);
      for (uint32_t x = 0; x < w; ++x) {
        row[x] = argb;
      }
    }
    gbm_bo_unmap(bo_, map_data);
    w_ = w;
    h_ = h;
    stride_ = gbm_bo_get_stride(bo_);
    return true;
  }

  ~GbmSolidBuffer() {
    if (bo_ != nullptr) {
      gbm_bo_destroy(bo_);
    }
    if (dev_ != nullptr) {
      gbm_device_destroy(dev_);
    }
  }

  GbmSolidBuffer() = default;
  GbmSolidBuffer(const GbmSolidBuffer&) = delete;
  GbmSolidBuffer& operator=(const GbmSolidBuffer&) = delete;

  // A fresh owned handle each call, which is the ownership GetDmabuf promises.
  [[nodiscard]] int ExportFd() const {
    return bo_ != nullptr ? gbm_bo_get_fd(bo_) : -1;
  }
  [[nodiscard]] uint32_t width() const { return w_; }
  [[nodiscard]] uint32_t height() const { return h_; }
  [[nodiscard]] uint32_t stride() const { return stride_; }

 private:
  gbm_device* dev_{nullptr};
  gbm_bo* bo_{nullptr};
  uint32_t w_{0};
  uint32_t h_{0};
  uint32_t stride_{0};
};

// A platform view whose content is a dma-buf, which is what the scene path
// drives. The texture-only fake above is invisible to it: GetDmabuf defaults to
// kNotScanoutCapable, so the scene path never presents such a surface at all.
class FakeDmabufPlatformView : public ICompositorSurface {
 public:
  FakeDmabufPlatformView(FlutterPlatformViewIdentifier id,
                         const GbmSolidBuffer& buffer,
                         uint32_t buffer_id)
      : id_(id), buffer_(&buffer), buffer_id_(buffer_id) {}

  bool OnCreateBackingStore(const FlutterBackingStoreConfig*,
                            FlutterBackingStore*) override {
    return false;
  }
  bool OnCollectBackingStore(const FlutterBackingStore*) override {
    return true;
  }
  bool OnPresent(const FlutterLayer*) override {
    presents_++;
    if (gl_held_) {
      held_presents_++;
    }
    return true;
  }
  [[nodiscard]] FlutterPlatformViewIdentifier GetIdentifier() const override {
    return id_;
  }
  void HoldGlFrames(bool hold) override { gl_held_ = hold; }

  // Deliver-once, like the real producer: a frame reaches the scanout path at
  // most once, and a present with nothing new says so rather than handing the
  // same buffer over twice.
  [[nodiscard]] DmabufState GetDmabuf(Dmabuf* out) const override {
    const std::lock_guard<std::mutex> lock(mu_);
    ++polls_;
    if (!fresh_) {
      return DmabufState::kNoNewFrame;
    }
    const int fd = buffer_->ExportFd();
    if (fd < 0) {
      return DmabufState::kNotScanoutCapable;
    }
    // Offered, not consumed: like the real view host, the frame stays
    // eligible until the compositor acks it onto a source or hands the slot
    // back, so an import that fails downstream is offered again (#332).
    had_content_ = true;
    out->fd[0] = fd;
    out->fourcc = DRM_FORMAT_XRGB8888;
    out->modifier = DRM_FORMAT_MOD_LINEAR;
    // Zero dimensions are what ExternalDmaBufPool::create rejects outright,
    // so this is a frame the compositor cannot import however it tries.
    out->width = bad_frame_ ? 0 : buffer_->width();
    out->height = bad_frame_ ? 0 : buffer_->height();
    out->plane_count = 1;
    out->offset[0] = 0;
    out->stride[0] = buffer_->stride();
    out->acquire_fence_fd = -1;  // filled by the CPU, already synced
    out->buffer_id = buffer_id_;
    delivered_++;
    return DmabufState::kFrame;
  }

  ~FakeDmabufPlatformView() override {
    if (release_fence_fd_ >= 0) {
      ::close(release_fence_fd_);
    }
  }

  void OnScanoutRelease(uint32_t buffer_id) override {
    const std::lock_guard<std::mutex> lock(mu_);
    if (buffer_id == buffer_id_) {
      fresh_ = false;  // terminal: the slot is the producer's again
    }
    released_.push_back(buffer_id);
  }
  void AckDmabufScanout(uint32_t buffer_id) override {
    const std::lock_guard<std::mutex> lock(mu_);
    if (buffer_id == buffer_id_) {
      fresh_ = false;
    }
    acked_.push_back(buffer_id);
  }
  [[nodiscard]] bool HasContent() const override {
    const std::lock_guard<std::mutex> lock(mu_);
    return had_content_;
  }
  void SetScanoutPlane(uint32_t plane_id) override {
    const std::lock_guard<std::mutex> lock(mu_);
    planes_.push_back(plane_id);
  }

  // The compositor's release fence for this view (#513). Mirrors the real view
  // host: take ownership, superseding any previous one.
  void SetReleaseFenceFd(int fd) override {
    const std::lock_guard<std::mutex> lock(mu_);
    if (release_fence_fd_ >= 0) {
      ::close(release_fence_fd_);
    }
    release_fence_fd_ = fd;
    if (fd >= 0) {
      ++release_fences_;
    }
  }

  [[nodiscard]] int release_fences() const {
    const std::lock_guard<std::mutex> lock(mu_);
    return release_fences_;
  }

  // Whether the fence handed back actually signals. A real OUT_FENCE does once
  // its commit has been scanned out; an fd that is not a live sync_file would
  // not, which is what separates "a fence arrived" from "a number arrived".
  [[nodiscard]] bool ReleaseFenceSignals(int timeout_ms) const {
    const std::lock_guard<std::mutex> lock(mu_);
    if (release_fence_fd_ < 0) {
      return false;
    }
    pollfd pfd{release_fence_fd_, POLLIN, 0};
    return ::poll(&pfd, 1, timeout_ms) == 1 && (pfd.revents & POLLIN) != 0;
  }

  // Stand in for the producer submitting again, optionally from a different
  // ring slot -- which is what makes the previous slot releasable.
  void Submit(const GbmSolidBuffer* buffer = nullptr, uint32_t buffer_id = 0) {
    const std::lock_guard<std::mutex> lock(mu_);
    if (buffer != nullptr) {
      buffer_ = buffer;
      buffer_id_ = buffer_id;
    }
    fresh_ = true;
  }

  // How many layers the view says it draws. The plane path wants a plane for
  // each; only layer 0 has a frame.
  [[nodiscard]] size_t GetLayerCount() const override {
    const std::lock_guard<std::mutex> lock(mu_);
    return layer_count_;
  }
  void set_layer_count(size_t n) {
    const std::lock_guard<std::mutex> lock(mu_);
    layer_count_ = n;
  }

  [[nodiscard]] int presents() const { return presents_; }
  // Presents composited while held to the frame already bound, and whether
  // the hold is still on.
  [[nodiscard]] int held_presents() const { return held_presents_; }
  [[nodiscard]] bool gl_held() const { return gl_held_; }
  // Times the plane path asked for a frame, fresh or not.
  [[nodiscard]] int polls() const {
    const std::lock_guard<std::mutex> lock(mu_);
    return polls_;
  }
  [[nodiscard]] int delivered() const {
    const std::lock_guard<std::mutex> lock(mu_);
    return delivered_;
  }
  [[nodiscard]] std::vector<uint32_t> released() const {
    const std::lock_guard<std::mutex> lock(mu_);
    return released_;
  }
  [[nodiscard]] std::vector<uint32_t> planes() const {
    const std::lock_guard<std::mutex> lock(mu_);
    return planes_;
  }
  [[nodiscard]] std::vector<uint32_t> acked() const {
    const std::lock_guard<std::mutex> lock(mu_);
    return acked_;
  }
  // Offer a frame the compositor cannot import, so the failure lands after
  // GetDmabuf has already handed the frame over -- the case #332 is about.
  void set_offers_unimportable_frame(bool v) {
    const std::lock_guard<std::mutex> lock(mu_);
    bad_frame_ = v;
  }

 private:
  const FlutterPlatformViewIdentifier id_;
  const GbmSolidBuffer* buffer_;
  uint32_t buffer_id_;
  int presents_{0};
  int held_presents_{0};
  bool gl_held_{false};
  mutable std::mutex mu_;
  mutable bool fresh_{true};
  mutable bool had_content_{false};
  bool bad_frame_{false};
  mutable int delivered_{0};
  mutable int polls_{0};
  size_t layer_count_{1};
  std::vector<uint32_t> acked_;
  std::vector<uint32_t> released_;
  std::vector<uint32_t> planes_;
  int release_fence_fd_{-1};
  int release_fences_{0};
};

// A backend on vkms with a framed output, which is the configuration #530 was
// found in: a framebuffer smaller than the mode puts every present through
// PresentFramed, the one path that queued platform-view releases and never
// drained them.
class DrmBackendVkmsBase : public ::testing::Test {
 protected:
  // Which present path this fixture pins. Never left to DriverProbe: see the
  // comment on cfg.compositor below.
  virtual void Configure(DrmConfig& cfg) = 0;

  // The framebuffer the compositor draws into, which a full-size layer has to
  // match. Set by Configure; the backend keeps its own copy privately.
  uint32_t content_w_{0};
  uint32_t content_h_{0};

  void SetUp() override {
    card_ = FindVkms();
    // Two different failures, reported as two different messages. Conflating
    // them cost a CI round trip: the runner had a vkms card the whole time and
    // the skip said "no connected vkms card", which reads as "no card".
    if (card_.path.empty()) {
      GTEST_SKIP() << "no vkms card on this host (sudo modprobe vkms)";
    }
    if (!card_.ok()) {
      GTEST_SKIP() << card_.path << " is vkms but exposes no connected "
                   << "connector with modes (connectors=" << card_.connectors
                   << " connected=" << card_.connected << ")";
    }

    display_ = std::make_unique<DrmDisplay>(0, 0, 0.0, card_.path,
                                            /*no_seat=*/true);
    drm::Device* dev = display_->SharedDevice();
    if (dev == nullptr) {
      GTEST_SKIP() << "no DRM master on " << card_.path;
    }

    DrmConfig cfg{card_.path, std::nullopt, std::nullopt,
                  /*debug_backend=*/false};
    cfg.no_seat = true;
    cfg.disable_cursor = true;
    // Pin the GL compositor rather than letting DriverProbe choose.
    //
    // These cases are about the GL-composited platform-view path, and with
    // kAuto the path is decided by whether the card happens to expose overlay
    // planes -- which for vkms is a module parameter (enable_overlay). This
    // test was written against a vkms with no overlays, where the probe fell
    // back to GL on its own; loading the module with overlays turned it onto
    // the scene path, where a platform view is driven through GetDmabuf and a
    // texture-only surface is never presented at all. Three cases went from
    // passing to failing with no code change on either side.
    //
    // The scene path deserves its own fixture and its own fake. What it must
    // not be is whichever one the host's module parameters select today.
    Configure(cfg);
    backend_ =
        DrmBackend::Create(cfg, display_->session(), dev, display_.get());
    ASSERT_NE(backend_, nullptr) << "DrmBackend::Create failed on vkms";

    compositor_ = backend_->compositor();
    ASSERT_NE(compositor_, nullptr) << "built without BUILD_COMPOSITOR";

    // Start the card's flip reader, exactly as register_backends.cc does right
    // after Create.
    //
    // Not optional bookkeeping: WaitForPendingFlip waits on a flag that only
    // this thread clears, so without it every present after the first burns the
    // full 100 ms timeout and logs "PAGE_FLIP_EVENT likely lost". The GL and
    // framed cases still passed that way -- the wait returns true on timeout
    // and the drain runs regardless -- but the scene path's scanout release is
    // driven by the flip completion itself, so it never fired at all.
    display_->SetFlipHandler(&DrmBackend::UnifiedPageFlipHandler);
    display_->StartFlipReader();

    // A texture the compositor can actually sample. It never has to contain
    // anything: the assertions are about the release bookkeeping around the
    // composite, not about pixels.
    ASSERT_TRUE(backend_->MakeCurrent());
    glGenTextures(1, &tex_);
    glBindTexture(GL_TEXTURE_2D, tex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    ASSERT_NE(tex_, 0u);
  }

  void TearDown() override {
    if (backend_ && tex_ != 0) {
      backend_->MakeCurrent();
      glDeleteTextures(1, &tex_);
    }
    backend_.reset();
    display_.reset();
  }

  // Paint the fixture's texture a flat color, so a snapshot can say whether
  // the compositor actually sampled it. Bytes are R,G,B,A in GL memory order.
  void PaintTexture(uint8_t r, uint8_t g, uint8_t b) {
    std::array<uint8_t, 16 * 16 * 4> px{};
    for (size_t i = 0; i < px.size(); i += 4) {
      px[i + 0] = r;
      px[i + 1] = g;
      px[i + 2] = b;
      px[i + 3] = 0xFF;
    }
    ASSERT_TRUE(backend_->MakeCurrent());
    glBindTexture(GL_TEXTURE_2D, tex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, px.data());
    ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
  }

#if IHS_TEST_HAVE_CAPTURE
  // Read the CRTC's plane composition back. drm-cxx maps each scanout FB and
  // composites in zpos order, so this is what the display is actually showing
  // -- not what the compositor believes it drew.
  //
  // Writes a PNG alongside when IHS_TEST_CAPTURE_DIR names a directory, which
  // is how a frame from this test gets looked at rather than only asserted on.
  drm::capture::Image Snapshot(const char* name) {
    auto shot = drm::capture::snapshot(backend_->device(), backend_->crtc_id());
    if (!shot) {
      ADD_FAILURE() << "snapshot failed: " << shot.error().message();
      return {};
    }
    drm::capture::Image image = std::move(shot.value());
    if (const char* dir = std::getenv("IHS_TEST_CAPTURE_DIR"); dir != nullptr) {
      const std::string path = std::string(dir) + "/" + name + ".png";
      if (auto w = drm::capture::write_png(image, path); !w) {
        ADD_FAILURE() << "write_png: " << w.error().message();
      } else {
        std::cerr << "capture: " << path << "\n";
      }
    }
    return image;
  }

  // The pixel at the center of the CRTC, as 0xAARRGGBB.
  static uint32_t CenterPixel(const drm::capture::Image& img) {
    if (img.empty()) {
      return 0;
    }
    const size_t i =
        static_cast<size_t>(img.height() / 2) * img.width() + img.width() / 2;
    return img.pixels()[i];
  }

  // Assert the CRTC's center pixel is @p rgb, and save the frame when asked.
  void ExpectCenterColor(const char* name, uint32_t rgb) {
    const drm::capture::Image image = Snapshot(name);
    ASSERT_FALSE(image.empty());
    EXPECT_EQ(image.width(), card_.mode_w);
    EXPECT_EQ(image.height(), card_.mode_h);
    // RGB only: the primary is XRGB8888, so the alpha byte carries no meaning.
    EXPECT_EQ(CenterPixel(image) & 0x00FFFFFFu, rgb)
        << "the center of the display is not the color that was expected";
  }
#endif  // IHS_TEST_HAVE_CAPTURE

  // Present until @p done holds, or give up after @p max frames.
  //
  // The scanout release is asynchronous by construction: the pool fires it when
  // the flip that displaced the buffer completes, on the card's flip-reader
  // thread, and the compositor drains the queue at the top of a later present.
  // How many presents that takes is a scheduling detail -- measured here as two
  // or three -- so a test that pins the count is pinning the weather. What is
  // contractual is that it arrives.
  bool PumpUntil(FlutterPlatformViewIdentifier id,
                 const std::function<bool()>& done,
                 int max = 10) {
    for (int i = 0; i < max; ++i) {
      if (!PresentPlatformView(id)) {
        return false;
      }
      if (done()) {
        return true;
      }
    }
    return false;
  }

  // One frame carrying nothing but the platform view.
  bool PresentPlatformView(FlutterPlatformViewIdentifier id) {
    FlutterPlatformView pv{};
    pv.struct_size = sizeof(FlutterPlatformView);
    pv.identifier = id;

    FlutterLayer layer{};
    layer.struct_size = sizeof(FlutterLayer);
    layer.type = kFlutterLayerContentTypePlatformView;
    layer.platform_view = &pv;
    layer.offset = FlutterPoint{0.0, 0.0};
    layer.size = FlutterSize{static_cast<double>(layer_w_),
                             static_cast<double>(layer_h_)};

    const FlutterLayer* layers[] = {&layer};
    return compositor_->PresentLayers(layers, 1);
  }

  VkmsCard card_;
  std::unique_ptr<DrmDisplay> display_;
  std::unique_ptr<DrmBackend> backend_;
  DrmCompositor* compositor_{nullptr};
  uint32_t tex_{0};
  // Layer extent for PresentPlatformView. Small by default; the pixel cases
  // set it to the whole framebuffer so the center of the CRTC lands inside it
  // whatever the letterboxing.
  uint32_t layer_w_{16};
  uint32_t layer_h_{16};
};

// The plane compositor, full screen: PresentLayersViaScene -- the zero-copy
// path, where a platform view's own buffer goes on a KMS plane and the
// compositor never touches its pixels. Needs overlay planes, same as the framed
// fixture.
// A seat can hand over a card that something outside it already holds: a
// compositor on its own VT keeps master, the seat's own attempt to take it is
// refused, and the fd still comes back. The display has to refuse that fd
// rather than run on it, because nothing it commits would be shown and no flip
// event would return. Two fds on one card stand in for the two parties.
TEST(DrmDisplaySeatMaster, AnFdWithoutMasterIsRefused) {
  const VkmsCard card = FindVkms();
  if (card.path.empty()) {
    GTEST_SKIP() << "no vkms card on this host (sudo modprobe vkms)";
  }
  DrmDisplay holder(0, 0, 0.0, card.path, /*no_seat=*/true);
  drm::Device* held = holder.SharedDevice();
  if (held == nullptr) {
    GTEST_SKIP() << "no DRM master on " << card.path;
  }
  EXPECT_TRUE(DrmDisplay::SeatDeviceHasMaster(held->fd(), card.path));

  const int second = ::open(card.path.c_str(), O_RDWR | O_CLOEXEC);
  ASSERT_GE(second, 0);
  EXPECT_FALSE(DrmDisplay::SeatDeviceHasMaster(second, card.path))
      << "a second open of a card that already has a master is not master";
  ::close(second);
}

class DrmBackendVkmsScene : public DrmBackendVkmsBase {
 protected:
  void Configure(DrmConfig& cfg) override {
    if (card_.overlays == 0) {
      GTEST_SKIP() << "vkms has no overlay plane, so there is no scene path "
                      "to test (modprobe vkms enable_overlay=1)";
    }
    cfg.compositor = drm_config::Compositor::kPlanes;
    content_w_ = card_.mode_w;
    content_h_ = card_.mode_h;
  }
};

// The GL compositor, full screen: PresentViaGlFallback.
class DrmBackendVkms : public DrmBackendVkmsBase {
 protected:
  void Configure(DrmConfig& cfg) override {
    cfg.compositor = drm_config::Compositor::kGl;
    content_w_ = card_.mode_w;
    content_h_ = card_.mode_h;
  }
};

// Skia's integer attributes have to come back as integers: as floats, the small
// shapes it draws with them are gone.
TEST_F(DrmBackendVkms, AnIntegerVertexAttributeSurvivesTheStateGuards) {
  ASSERT_TRUE(backend_->MakeCurrent());
  const auto integer_pointer =
      reinterpret_cast<void (*)(GLuint, GLint, GLenum, GLsizei, const void*)>(
          eglGetProcAddress("glVertexAttribIPointer"));
  if (integer_pointer == nullptr || !homescreen::IsEs3Context()) {
    GTEST_SKIP() << "no integer attributes before OpenGL ES 3";
  }
  constexpr GLenum kIntegerArray = 0x88FD;
  GLuint buffer = 0;
  glGenBuffers(1, &buffer);
  glBindBuffer(GL_ARRAY_BUFFER, buffer);
  integer_pointer(1, 2, GL_UNSIGNED_SHORT, 16, reinterpret_cast<void*>(12));
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, nullptr);
  const auto spoil = [] {
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, nullptr);
  };
  const auto check = [](const char* guard) {
    std::array<GLint, 4> is{};
    glGetVertexAttribiv(1, kIntegerArray, is.data());
    glGetVertexAttribiv(1, GL_VERTEX_ATTRIB_ARRAY_TYPE, &is[1]);
    glGetVertexAttribiv(1, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &is[2]);
    glGetVertexAttribiv(0, kIntegerArray, &is[3]);
    EXPECT_EQ(is[0], 1) << guard;
    EXPECT_EQ(is[1], GL_UNSIGNED_SHORT) << guard;
    EXPECT_EQ(is[2], 16) << guard;
    EXPECT_EQ(is[3], 0) << guard << ": a float attribute turned integer";
  };
  {
    const homescreen::ScopedGlFrameState saved;
    spoil();
  }
  check("ScopedGlFrameState");
  {
    const homescreen::ScopedGlState saved({0, 1});
    spoil();
  }
  check("ScopedGlState");
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glDeleteBuffers(1, &buffer);
  EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

// --drm-compositor=root: the engine draws only what changed, so a buffer that
// comes round again has to be told of every frame it missed.
class DrmBackendVkmsRoot : public DrmBackendVkmsBase {
 protected:
  void Configure(DrmConfig& cfg) override {
    cfg.compositor = drm_config::Compositor::kRoot;
    content_w_ = card_.mode_w;
    content_h_ = card_.mode_h;
  }

  // What Skia does with a frame that changes @p change to @p rgb: draw the
  // picture so far, clipped to what the buffer missed and to the change.
  // Returns the pixels drawn, 0 for a frame that failed.
  double Frame(const FlutterRect& change, const uint32_t rgb) {
    const FlutterSize size{static_cast<double>(content_w_),
                           static_cast<double>(content_h_)};
    const uint32_t fbo = backend_->BeginRootFrame(size);
    if (fbo == 0) {
      return 0;
    }
    const FlutterRect missed = backend_->RootFrameDamage();
    picture_.emplace_back(change, rgb);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glEnable(GL_SCISSOR_TEST);
    for (const FlutterRect& clip : {missed, change}) {
      for (const auto& [rect, color] : picture_) {
        const FlutterRect r{std::max(rect.left, clip.left),
                            std::max(rect.top, clip.top),
                            std::min(rect.right, clip.right),
                            std::min(rect.bottom, clip.bottom)};
        if (r.right <= r.left || r.bottom <= r.top) {
          continue;
        }
        // Rows count from the bottom in GL, from the top in the engine.
        glScissor(static_cast<GLint>(r.left),
                  static_cast<GLint>(size.height - r.bottom),
                  static_cast<GLsizei>(r.right - r.left),
                  static_cast<GLsizei>(r.bottom - r.top));
        glClearColor(static_cast<float>(color >> 16 & 0xFF) / 255.0F,
                     static_cast<float>(color >> 8 & 0xFF) / 255.0F,
                     static_cast<float>(color & 0xFF) / 255.0F, 1.0F);
        glClear(GL_COLOR_BUFFER_BIT);
      }
    }
    glDisable(GL_SCISSOR_TEST);
    FlutterRect frame = change;
    FlutterPresentInfo info{};
    info.struct_size = sizeof(info);
    info.fbo_id = fbo;
    info.frame_damage.num_rects = 1;
    info.frame_damage.damage = &frame;
    if (!backend_->PresentRootFrame(info)) {
      return 0;
    }
    return (missed.right - missed.left) * (missed.bottom - missed.top) +
           (change.right - change.left) * (change.bottom - change.top);
  }

  std::vector<std::pair<FlutterRect, uint32_t>> picture_;
};

TEST_F(DrmBackendVkmsRoot, APictureDrawnInPartsIsShownWhole) {
  ASSERT_TRUE(backend_->UsesRootSurface());
  EXPECT_EQ(backend_->GetCompositorConfig().present_view_callback, nullptr);
  ASSERT_NE(backend_->GetRenderConfig().open_gl.populate_existing_damage,
            nullptr);
  ASSERT_TRUE(backend_->MakeCurrent());
  const double w = content_w_;
  const double h = content_h_;
  ASSERT_GT(Frame({0, 0, w, h}, 0x000000FFu), 0);
  // One tile a frame along the diagonal; each must still be there at the end.
  constexpr int kTiles = 12;
  double drawn = 0;
  for (int i = 0; i < kTiles; ++i) {
    drawn = Frame({w * i / kTiles, h * i / kTiles, w * (i + 1) / kTiles,
                   h * (i + 1) / kTiles},
                  i % 2 == 0 ? 0x00FF0000u : 0x0000FF00u);
    ASSERT_GT(drawn, 0) << i;
  }
  EXPECT_LT(drawn, w * h / 4) << "the whole picture is drawn every frame";
#if IHS_TEST_HAVE_CAPTURE
  for (int i = 0; i < 200 && backend_->compositor()->IsFlipPending(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const drm::capture::Image image = Snapshot("root_partial");
  ASSERT_FALSE(image.empty());
  // The snapshot leaves out the mirroring the plane does, where it does it.
  const auto raw = [&image](const double x, const double y) {
    return image.pixels()[static_cast<size_t>(y) * image.width() +
                          static_cast<size_t>(x)] &
           0x00FFFFFFu;
  };
  const bool mirrored = raw(w * 0.5 / kTiles, h * 0.5 / kTiles) == 0x000000FFu;
  const auto at = [&](const double x, const double y) {
    return raw(x, mirrored ? h - 1 - y : y);
  };
  for (int i = 0; i < kTiles; ++i) {
    EXPECT_EQ(at(w * (i + 0.5) / kTiles, h * (i + 0.5) / kTiles),
              i % 2 == 0 ? 0x00FF0000u : 0x0000FF00u)
        << "tile " << i;
  }
  EXPECT_EQ(at(w * 0.9, h * 0.1), 0x000000FFu);
  EXPECT_EQ(at(w * 0.1, h * 0.9), 0x000000FFu);
#endif
}

// The GL compositor with a 1 us repaint window: every composite starts too
// late for its vblank.
class DrmBackendVkmsTightWindow : public DrmBackendVkms {
 protected:
  void SetUp() override {
    setenv("IVI_DRM_REPAINT_WINDOW_US", "1", 1);
    DrmBackendVkms::SetUp();
    unsetenv("IVI_DRM_REPAINT_WINDOW_US");
  }
};

// The GL compositor with a fixed 2 ms repaint window: a present after a flip
// that is held waits most of a refresh.
class DrmBackendVkmsFixedWindow : public DrmBackendVkms {
 protected:
  void SetUp() override {
    setenv("IVI_DRM_REPAINT_WINDOW_US", "2000", 1);
    setenv("IVI_DRM_REPAINT_WINDOW_ADAPT", "0", 1);
    DrmBackendVkms::SetUp();
    unsetenv("IVI_DRM_REPAINT_WINDOW_US");
    unsetenv("IVI_DRM_REPAINT_WINDOW_ADAPT");
  }
};

// The plane compositor with a framebuffer smaller than the mode, which is what
// puts every present through PresentFramed -- the path #530 was found on, and
// the one the GL fixture above cannot reach. Needs a card with overlay planes;
// on vkms that is the enable_overlay module parameter, so the fixture checks
// for one rather than assuming.
class DrmBackendVkmsFramed : public DrmBackendVkmsBase {
 protected:
  void Configure(DrmConfig& cfg) override {
    if (card_.overlays == 0) {
      GTEST_SKIP() << "vkms has no overlay plane, so there is no framed path "
                      "to test (modprobe vkms enable_overlay=1)";
    }
    cfg.compositor = drm_config::Compositor::kPlanes;
    cfg.width = card_.mode_w - 64;
    cfg.height = card_.mode_h - 64;
    content_w_ = *cfg.width;
    content_h_ = *cfg.height;
  }
};

// The whole of #530 in one case: present a GL-composited view twice and its
// producer gets buffer 0 back.
//
// Twice because the release is deferred by design -- the compositor re-samples
// a bound texture until a newer one arrives, so handing it back during the
// present that sampled it would return a slot still being drawn from. The
// second present's flip wait is what makes it safe, and draining there is
// exactly what PresentFramed did not do.
TEST_F(DrmBackendVkms, GlCompositedViewGetsItsBufferBack) {
  auto view = std::make_shared<FakePlatformView>(7);
  view->set_texture(tex_);
  compositor_->RegisterSurface(7, view);

  ASSERT_TRUE(PresentPlatformView(7));
  EXPECT_EQ(view->presents(), 1);
  EXPECT_TRUE(view->released().empty())
      << "released during the present that sampled it";

  ASSERT_TRUE(PresentPlatformView(7));
  const std::vector<uint32_t> released = view->released();
  ASSERT_FALSE(released.empty())
      << "the deferred release was queued and never drained (#530)";
  EXPECT_EQ(released.front(), 0u) << "buffer id 0 is ring slot 0, not a "
                                     "sentinel for 'no id'";

  compositor_->UnregisterSurface(7);
}

// Each scanout buffer gets one framebuffer, made the first time it is
// presented and kept. One was made and removed per frame, and the removal, in
// the flip handler, could wait out a vblank on vc4: a composited session held
// at 30 fps (#913). The gbm_surface has at most four buffers.
TEST_F(DrmBackendVkms, EachScanoutBufferGetsOneFramebuffer) {
  auto view = std::make_shared<FakePlatformView>(31);
  view->set_texture(tex_);
  compositor_->RegisterSurface(31, view);
  for (int i = 0; i < 12; ++i) {
    ASSERT_TRUE(PresentPlatformView(31)) << "present " << i;
  }
  EXPECT_GT(backend_->FramebuffersMadeForTest(), 0u);
  EXPECT_LE(backend_->FramebuffersMadeForTest(), 4u)
      << "a framebuffer per frame rather than per buffer";
  compositor_->UnregisterSurface(31);
}

// The buffer on screen goes back to the GBM surface at shutdown while the EGL
// surface is still there. It went back after, into state the driver had freed,
// and NVIDIA's crashed on every exit.
TEST_F(DrmBackendVkms, TheLastBufferGoesBackBeforeItsSurfaceGoes) {
  auto view = std::make_shared<FakePlatformView>(32);
  view->set_texture(tex_);
  compositor_->RegisterSurface(32, view);
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(PresentPlatformView(32)) << "present " << i;
  }
  compositor_->UnregisterSurface(32);
  const scanout_order::Watch watch;
  backend_.reset();
  EXPECT_TRUE(watch.surface_gone);
  EXPECT_GT(watch.returned, 0);
  EXPECT_EQ(watch.returned_late, 0);
}

// A present takes a view's texture once and draws what it took. It used to
// take it to decide how to draw the view and again to draw it, and a frame
// submitted in between was imported over one nothing had drawn: no release was
// ever queued for that one, and its producer waited for good.
TEST_F(DrmBackendVkms, APresentTakesAViewsTextureOnce) {
  for (const bool cropped : {false, true}) {
    SCOPED_TRACE(cropped ? "cropped" : "whole");
    auto view = std::make_shared<FakePlatformView>(21);
    view->set_texture(tex_);
    view->set_cropped(cropped);
    compositor_->RegisterSurface(21, view);
    ASSERT_TRUE(PresentPlatformView(21));
    EXPECT_EQ(view->imports(), 1);
    compositor_->UnregisterSurface(21);
  }
}

TEST_F(DrmBackendVkmsFramed, APresentTakesAViewsTextureOnce) {
  for (const bool cropped : {false, true}) {
    SCOPED_TRACE(cropped ? "cropped" : "whole");
    auto view = std::make_shared<FakePlatformView>(22);
    view->set_texture(tex_);
    view->set_cropped(cropped);
    compositor_->RegisterSurface(22, view);
    ASSERT_TRUE(PresentPlatformView(22));
    EXPECT_EQ(view->imports(), 1);
    compositor_->UnregisterSurface(22);
  }
}

// A GL-composited view is on no plane, and has to be told so. Anything keyed
// on "is this view on a plane" -- the supersede guard in the view host, the
// DRM_PLANE grant accessor -- otherwise keeps whatever id the scene path last
// set and reads a stale yes.
TEST_F(DrmBackendVkms, GlCompositedViewIsReportedOffAnyPlane) {
  auto view = std::make_shared<FakePlatformView>(9);
  view->set_texture(tex_);
  compositor_->RegisterSurface(9, view);

  ASSERT_TRUE(PresentPlatformView(9));

  const std::vector<uint32_t> planes = view->planes();
  ASSERT_FALSE(planes.empty()) << "the present never reported a plane at all";
  EXPECT_EQ(planes.back(), 0u) << "GL-composited, so no plane";

  compositor_->UnregisterSurface(9);
}

// A surface that exposes no texture is not composited, so nothing is queued
// against it and nothing is released. Guards the other direction of the
// buffer-id-0 fix: dropping the zero check must not start releasing frames
// for views the compositor never sampled.
TEST_F(DrmBackendVkms, AViewWithNoTextureIsNeverReleased) {
  auto view = std::make_shared<FakePlatformView>(11);  // texture stays 0
  compositor_->RegisterSurface(11, view);

  ASSERT_TRUE(PresentPlatformView(11));
  ASSERT_TRUE(PresentPlatformView(11));

  EXPECT_EQ(view->presents(), 2);
  EXPECT_TRUE(view->released().empty());

  compositor_->UnregisterSurface(11);
}

// The same release contract on PresentFramed. This is the path #530 was found
// on -- a framed config on a Pi 5 -- and it queued platform-view releases
// without ever draining them. The GL fixture above cannot reach it: framing
// requires the atomic plane compositor, so the framed path only exists on a
// card with overlay planes.
TEST_F(DrmBackendVkmsFramed, GlCompositedViewGetsItsBufferBack) {
  auto view = std::make_shared<FakePlatformView>(13);
  view->set_texture(tex_);
  compositor_->RegisterSurface(13, view);

  ASSERT_TRUE(PresentPlatformView(13));
  EXPECT_EQ(view->presents(), 1);
  EXPECT_TRUE(view->released().empty())
      << "released during the present that sampled it";

  ASSERT_TRUE(PresentPlatformView(13));
  const std::vector<uint32_t> released = view->released();
  ASSERT_FALSE(released.empty())
      << "the deferred release was queued and never drained (#530)";
  EXPECT_EQ(released.front(), 0u);

  compositor_->UnregisterSurface(13);
}

TEST_F(DrmBackendVkmsFramed, GlCompositedViewIsReportedOffAnyPlane) {
  auto view = std::make_shared<FakePlatformView>(15);
  view->set_texture(tex_);
  compositor_->RegisterSurface(15, view);

  ASSERT_TRUE(PresentPlatformView(15));

  const std::vector<uint32_t> planes = view->planes();
  ASSERT_FALSE(planes.empty()) << "the present never reported a plane at all";
  EXPECT_EQ(planes.back(), 0u) << "GL-composited into the framed buffer, so "
                                  "on no plane of its own";

  compositor_->UnregisterSurface(15);
}

#if IHS_TEST_HAVE_CAPTURE
// The compositor drew the plugin's texture, not just bookkeeping around it.
//
// Every other case here asserts on which callbacks fired, which says nothing
// about whether a pixel moved. This reads the CRTC's plane composition back --
// drm-cxx maps each scanout FB and composites in zpos order -- and checks the
// color the fake uploaded is the color on screen at the center of the
// display. A view that is registered, presented and released correctly but
// composited from the wrong texture, at the wrong scale, or into a buffer
// nothing scans out would pass everything above and fail here.
TEST_F(DrmBackendVkms, TheViewsTextureReachesTheDisplay) {
  auto view = std::make_shared<FakePlatformView>(17);
  view->set_texture(tex_);
  PaintTexture(0x20, 0x80, 0xC0);
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(17, view);

  ASSERT_TRUE(PresentPlatformView(17));

  ExpectCenterColor("gl_platform_view", 0x002080C0u);

  compositor_->UnregisterSurface(17);
}

TEST_F(DrmBackendVkmsFramed, TheViewsTextureReachesTheDisplay) {
  auto view = std::make_shared<FakePlatformView>(19);
  view->set_texture(tex_);
  PaintTexture(0xC0, 0x40, 0x20);
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(19, view);

  ASSERT_TRUE(PresentPlatformView(19));

  // The CRTC is the mode; the content is the smaller FB centered in it. The
  // center pixel is inside the content either way, which is the point of
  // sampling there rather than at a corner.
  ExpectCenterColor("framed_platform_view", 0x00C04020u);

  compositor_->UnregisterSurface(19);
}
#endif  // IHS_TEST_HAVE_CAPTURE

// Multisampled backing stores under Impeller, with msaa_samples = 4, as
// --msaa-samples 4 sets it. The path runs unless the GL has no multisample
// renderbuffers (llvmpipe has them: 4x). The startup line says which, so the
// cases read it, and skip -- visibly -- only for that reason.
class DrmBackendVkmsMsaa : public DrmBackendVkms {
 protected:
  static constexpr uint32_t kRed = 0x00FF0000u;
  static constexpr uint32_t kGreen = 0x0000FF00u;

  // What the factory copies from [global] msaa_samples / --msaa-samples.
  virtual std::optional<uint32_t> MsaaSetting() const { return 4; }

  void Configure(DrmConfig& cfg) override {
    DrmBackendVkms::Configure(cfg);
    cfg.msaa_samples = MsaaSetting();
  }

  // Read when the first store is created, so it has to be set before then.
  void SetUp() override {
    ihs::engine_switches::SetImpellerActive(true);
    DrmBackendVkms::SetUp();
  }

  void TearDown() override {
    DrmBackendVkms::TearDown();
    ihs::engine_switches::SetImpellerActive(false);
  }

  // stderr, where the console sink writes, for as long as this lives. Taken
  // back even when an assertion returns early, or the next case could not
  // capture at all.
  class LogCapture {
   public:
    LogCapture() { ::testing::internal::CaptureStderr(); }
    ~LogCapture() {
      if (!taken_) {
        (void)Take();
      }
    }
    LogCapture(const LogCapture&) = delete;
    LogCapture& operator=(const LogCapture&) = delete;
    std::string Take() {
      ihs_log_flush();
      taken_ = true;
      return ::testing::internal::GetCapturedStderr();
    }

   private:
    bool taken_{false};
  };

  // The line EnsureGlCapsProbed prints, or empty.
  static std::string MsaaLine(const std::string& log) {
    const size_t at = log.find("backing-store MSAA: ");
    if (at == std::string::npos) {
      return {};
    }
    return log.substr(at, log.find('\n', at) - at);
  }

  FlutterBackingStoreConfig StoreConfig(uint32_t w, uint32_t h) const {
    FlutterBackingStoreConfig cfg{};
    cfg.struct_size = sizeof(FlutterBackingStoreConfig);
    cfg.size = FlutterSize{static_cast<double>(w), static_cast<double>(h)};
    return cfg;
  }

  // Clear the store Flutter was handed to @p rgb, then present it alone.
  void PresentSolid(FlutterBackingStore& bs,
                    const FlutterBackingStoreConfig& cfg,
                    uint32_t rgb) {
    ASSERT_TRUE(backend_->MakeCurrent());
    glBindFramebuffer(GL_FRAMEBUFFER, bs.open_gl.framebuffer.name);
    glClearColor(static_cast<float>((rgb >> 16U) & 0xFFU) / 255.0F,
                 static_cast<float>((rgb >> 8U) & 0xFFU) / 255.0F,
                 static_cast<float>(rgb & 0xFFU) / 255.0F, 1.0F);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));

    FlutterLayer layer{};
    layer.struct_size = sizeof(FlutterLayer);
    layer.type = kFlutterLayerContentTypeBackingStore;
    layer.backing_store = &bs;
    layer.offset = FlutterPoint{0.0, 0.0};
    layer.size = cfg.size;
    const FlutterLayer* layers[] = {&layer};
    ASSERT_TRUE(compositor_->PresentLayers(layers, 1));
  }
};

// The trial resolve passes and the present resolves what Flutter drew into the
// scanout buffer. Flutter renders into the multisampled FBO, so without the
// resolve the panel would not show the color at all.
TEST_F(DrmBackendVkmsMsaa, AFrameIsResolvedIntoTheScanoutBuffer) {
  LogCapture capture;
  const auto cfg = StoreConfig(content_w_, content_h_);
  FlutterBackingStore bs{};
  ASSERT_TRUE(compositor_->CreateBackingStore(&cfg, &bs));
  PresentSolid(bs, cfg, kRed);
  const std::string log = capture.Take();
  std::cerr << log;

  const std::string line = MsaaLine(log);
  ASSERT_FALSE(line.empty()) << "no backing-store MSAA line in the log";
  if (line.find("backing-store MSAA: off") != std::string::npos) {
    // Off only when the GL cannot do it, never for the switch or the
    // setting.
    EXPECT_NE(line.find("(no multisample renderbuffers)"), std::string::npos)
        << line;
    compositor_->CollectBackingStore(&bs);
    GTEST_SKIP() << "the MSAA path did not run on this driver: " << line;
  }
  EXPECT_NE(line.find("backing-store MSAA: 4x"), std::string::npos) << line;
  EXPECT_EQ(log.find("MSAA resolve into"), std::string::npos)
      << "the trial resolve failed";
  EXPECT_EQ(log.find("MSAA framebuffer incomplete"), std::string::npos);

#if IHS_TEST_HAVE_CAPTURE
  ExpectCenterColor("msaa_frame", kRed);
#endif

  compositor_->CollectBackingStore(&bs);
}

// A store the last frame did not use gives its MSAA target up at the next
// present, and builds it again when it is taken back from the pool.
TEST_F(DrmBackendVkmsMsaa, AnIdleStoreFreesItsTargetAndGetsItBack) {
  LogCapture capture;
  const auto full = StoreConfig(content_w_, content_h_);
  FlutterBackingStore bs{};
  ASSERT_TRUE(compositor_->CreateBackingStore(&full, &bs));
  PresentSolid(bs, full, kRed);
  const std::string line = MsaaLine(capture.Take());
  if (line.find("backing-store MSAA: 4x") == std::string::npos) {
    compositor_->CollectBackingStore(&bs);
    GTEST_SKIP() << "the MSAA path did not run on this driver: " << line;
  }

  // Back to the pool with its target, as after every present.
  compositor_->CollectBackingStore(&bs);
  EXPECT_EQ(compositor_->PooledMsaaTargetsForTest(), 1u);

  // A frame drawn at another size leaves it in the pool, unused.
  const auto half = StoreConfig(content_w_ / 2, content_h_ / 2);
  FlutterBackingStore other{};
  ASSERT_TRUE(compositor_->CreateBackingStore(&half, &other));
  PresentSolid(other, half, kGreen);
  EXPECT_EQ(compositor_->PooledMsaaTargetsForTest(), 0u)
      << "an idle pooled store kept its MSAA target";
  compositor_->CollectBackingStore(&other);

  // Taken back: multisampled again, and the next frame still reaches the
  // panel through it.
  LogCapture again;
  ASSERT_TRUE(compositor_->CreateBackingStore(&full, &bs));
  PresentSolid(bs, full, kGreen);
  const std::string log = again.Take();
  EXPECT_EQ(log.find("MSAA resolve into"), std::string::npos) << log;
  EXPECT_EQ(log.find("MSAA framebuffer incomplete"), std::string::npos) << log;
#if IHS_TEST_HAVE_CAPTURE
  ExpectCenterColor("msaa_frame_reused", kGreen);
#endif

  compositor_->CollectBackingStore(&bs);
}

// With msaa_samples unset, MSAA stays off under Impeller, and the startup line
// says what that means. The frame still reaches the panel single-sample.
class DrmBackendVkmsMsaaUnset : public DrmBackendVkmsMsaa {
 protected:
  std::optional<uint32_t> MsaaSetting() const override { return std::nullopt; }
};

TEST_F(DrmBackendVkmsMsaaUnset, ImpellerSaysItWillNotAntiAlias) {
  LogCapture capture;
  const auto cfg = StoreConfig(content_w_, content_h_);
  FlutterBackingStore bs{};
  ASSERT_TRUE(compositor_->CreateBackingStore(&cfg, &bs));
  PresentSolid(bs, cfg, kRed);
  const std::string log = capture.Take();
  std::cerr << log;

  EXPECT_EQ(MsaaLine(log),
            "backing-store MSAA: off (not set; Impeller will not anti-alias, "
            "see --msaa-samples)");
#if IHS_TEST_HAVE_CAPTURE
  ExpectCenterColor("msaa_unset_frame", kRed);
#endif

  compositor_->CollectBackingStore(&bs);
  EXPECT_EQ(compositor_->PooledMsaaTargetsForTest(), 0u);
}

// --drm-rotation on the EGL backend (#848): the GL composite turns the picture
// onto the panel, no plane asked to rotate. Parameterized on the angle, 0
// included: it is what says the readback below is the right way up, so the
// turned cases are measured against something.
//
// A turned display is left to the probe (kAuto) on purpose. A rotation has to
// keep the plane path off whatever the probe says -- a backing store scanned
// out directly would show unturned -- and with enable_overlay=1 the probe
// would otherwise pick it. 0 pins the GL composite: on the plane path a
// texture-only view is never drawn (see DrmBackendVkmsBase), and 0 is here
// only to read the picture back the right way up.
class DrmBackendVkmsRotated : public DrmBackendVkmsBase,
                              public ::testing::WithParamInterface<int> {
 protected:
  void Configure(DrmConfig& cfg) override {
    cfg.compositor = GetParam() == 0 ? drm_config::Compositor::kGl
                                     : drm_config::Compositor::kAuto;
    cfg.rotation = GetParam();
    const bool swap = GetParam() == 90 || GetParam() == 270;
    content_w_ = swap ? card_.mode_h : card_.mode_w;
    content_h_ = swap ? card_.mode_w : card_.mode_h;
  }

  static constexpr uint32_t kRed = 0x00FF0000u;
  static constexpr uint32_t kGreen = 0x0000FF00u;
  static constexpr uint32_t kBlue = 0x000000FFu;
  static constexpr uint32_t kWhite = 0x00FFFFFFu;

  // The picture every case draws: red top-left, green top-right, blue
  // bottom-left, white bottom-right, as Flutter would see it.
  //
  // What the panel shows in its four quadrants (TL, TR, BL, BR), turned
  // counter-clockwise as DRM_MODE_ROTATE_* turns a plane: at 90 the picture's
  // top-right corner is the panel's top-left. Written out per angle rather
  // than derived, so it does not share a mistake with the code under test.
  static std::array<uint32_t, 4> PanelQuadrants(int degrees) {
    switch (degrees) {
      case 90:
        return {kGreen, kWhite, kRed, kBlue};
      case 180:
        return {kWhite, kBlue, kGreen, kRed};
      case 270:
        return {kBlue, kRed, kWhite, kGreen};
      default:
        return {kRed, kGreen, kBlue, kWhite};
    }
  }

#if IHS_TEST_HAVE_CAPTURE
  void ExpectQuadrants(const std::string& name) {
    const drm::capture::Image image = Snapshot(name.c_str());
    ASSERT_FALSE(image.empty());
    // The panel is scanned out at its mode whatever the angle.
    ASSERT_EQ(image.width(), card_.mode_w);
    ASSERT_EQ(image.height(), card_.mode_h);
    const auto at = [&image](uint32_t x, uint32_t y) {
      return image.pixels()[static_cast<size_t>(y) * image.width() + x] &
             0x00FFFFFFu;
    };
    const uint32_t w = image.width();
    const uint32_t h = image.height();
    const auto want = PanelQuadrants(GetParam());
    EXPECT_EQ(at(w / 4, h / 4), want[0]) << "top-left";
    EXPECT_EQ(at(3 * w / 4, h / 4), want[1]) << "top-right";
    EXPECT_EQ(at(w / 4, 3 * h / 4), want[2]) << "bottom-left";
    EXPECT_EQ(at(3 * w / 4, 3 * h / 4), want[3]) << "bottom-right";
  }
#endif  // IHS_TEST_HAVE_CAPTURE
};

// Flutter is told the turned extent: what it lays out at, and what the seat
// clamps the pointer to.
TEST_P(DrmBackendVkmsRotated, FlutterRendersAtTheTurnedExtent) {
  EXPECT_EQ(backend_->width(), content_w_);
  EXPECT_EQ(backend_->height(), content_h_);
  EXPECT_EQ(backend_->mode_width(), card_.mode_w);
  EXPECT_EQ(backend_->mode_height(), card_.mode_h);
  EXPECT_EQ(backend_->rotation(), GetParam());
}

#if IHS_TEST_HAVE_CAPTURE
// A platform view's texture, the one sampled as is (bottom row first, as a GL
// texture is): its picture reaches the panel turned by the angle.
TEST_P(DrmBackendVkmsRotated, AViewsPictureIsTurnedOnThePanel) {
  // Two rows of two, bottom row first in memory.
  const std::array<uint32_t, 4> quad = {kBlue, kWhite, kRed, kGreen};
  std::array<uint8_t, 16> px{};
  for (size_t i = 0; i < quad.size(); ++i) {
    px[i * 4 + 0] = static_cast<uint8_t>(quad[i] >> 16U);
    px[i * 4 + 1] = static_cast<uint8_t>(quad[i] >> 8U);
    px[i * 4 + 2] = static_cast<uint8_t>(quad[i]);
    px[i * 4 + 3] = 0xFF;
  }
  ASSERT_TRUE(backend_->MakeCurrent());
  glBindTexture(GL_TEXTURE_2D, tex_);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE,
               px.data());
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));

  auto view = std::make_shared<FakePlatformView>(23);
  view->set_texture(tex_);
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(23, view);

  ASSERT_TRUE(PresentPlatformView(23));
  ExpectQuadrants("rotated_view_" + std::to_string(GetParam()));

  compositor_->UnregisterSurface(23);
}

// The cropped (layered) draw, which turns each layer itself rather than the
// view as a whole.
TEST_P(DrmBackendVkmsRotated, ALayeredViewIsTurnedOnThePanel) {
  const std::array<uint32_t, 4> quad = {kBlue, kWhite, kRed, kGreen};
  std::array<uint8_t, 16 * 16 * 4> px{};
  for (int y = 0; y < 16; ++y) {
    for (int x = 0; x < 16; ++x) {
      const uint32_t c = quad[static_cast<size_t>((y / 8) * 2 + (x / 8))];
      const size_t i = static_cast<size_t>(y * 16 + x) * 4;
      px[i + 0] = static_cast<uint8_t>(c >> 16U);
      px[i + 1] = static_cast<uint8_t>(c >> 8U);
      px[i + 2] = static_cast<uint8_t>(c);
      px[i + 3] = 0xFF;
    }
  }
  ASSERT_TRUE(backend_->MakeCurrent());
  glBindTexture(GL_TEXTURE_2D, tex_);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE,
               px.data());
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));

  // An 8x8 crop at the origin. A crop is in the picture's displayed
  // orientation, whatever the memory order, so this is the picture's top-left
  // quadrant: red, stretched over the whole view. Turned, the view still
  // covers the whole panel, which it does not if its rect is turned wrong.
  auto view = std::make_shared<FakePlatformView>(29);
  view->set_texture(tex_);
  view->set_cropped(true);
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(29, view);

  ASSERT_TRUE(PresentPlatformView(29));

  const drm::capture::Image image =
      Snapshot(("rotated_layered_" + std::to_string(GetParam())).c_str());
  ASSERT_FALSE(image.empty());
  const auto at = [&image](uint32_t x, uint32_t y) {
    return image.pixels()[static_cast<size_t>(y) * image.width() + x] &
           0x00FFFFFFu;
  };
  const uint32_t w = image.width();
  const uint32_t h = image.height();
  EXPECT_EQ(at(w / 2, h / 2), kRed) << "a crop of one color fills the view";
  EXPECT_EQ(at(w / 8, h / 8), kRed);
  EXPECT_EQ(at(7 * w / 8, h / 8), kRed);
  EXPECT_EQ(at(w / 8, 7 * h / 8), kRed);
  EXPECT_EQ(at(7 * w / 8, 7 * h / 8), kRed);

  compositor_->UnregisterSurface(29);
}

// Flutter's own layer, a backing store it rendered into with GL (bottom row
// first): the frame a running app actually presents.
TEST_P(DrmBackendVkmsRotated, AFlutterFrameIsTurnedOnThePanel) {
  FlutterBackingStoreConfig cfg{};
  cfg.struct_size = sizeof(FlutterBackingStoreConfig);
  cfg.size = FlutterSize{static_cast<double>(content_w_),
                         static_cast<double>(content_h_)};
  FlutterBackingStore bs{};
  ASSERT_TRUE(compositor_->CreateBackingStore(&cfg, &bs));

  // Render the picture the way Flutter does: GL's y = 0 is the bottom row.
  ASSERT_TRUE(backend_->MakeCurrent());
  glBindFramebuffer(GL_FRAMEBUFFER, bs.open_gl.framebuffer.name);
  glEnable(GL_SCISSOR_TEST);
  const auto hw = static_cast<GLsizei>(content_w_ / 2);
  const auto hh = static_cast<GLsizei>(content_h_ / 2);
  const struct {
    GLint x;
    GLint y;
    uint32_t rgb;
  } fills[] = {{0, hh, kRed}, {hw, hh, kGreen}, {0, 0, kBlue}, {hw, 0, kWhite}};
  for (const auto& f : fills) {
    glScissor(f.x, f.y, hw, hh);
    glClearColor(static_cast<float>((f.rgb >> 16U) & 0xFFU) / 255.0F,
                 static_cast<float>((f.rgb >> 8U) & 0xFFU) / 255.0F,
                 static_cast<float>(f.rgb & 0xFFU) / 255.0F, 1.0F);
    glClear(GL_COLOR_BUFFER_BIT);
  }
  glDisable(GL_SCISSOR_TEST);
  glFinish();
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));

  FlutterLayer layer{};
  layer.struct_size = sizeof(FlutterLayer);
  layer.type = kFlutterLayerContentTypeBackingStore;
  layer.backing_store = &bs;
  layer.offset = FlutterPoint{0.0, 0.0};
  layer.size = cfg.size;
  const FlutterLayer* layers[] = {&layer};
  ASSERT_TRUE(compositor_->PresentLayers(layers, 1));

  ExpectQuadrants("rotated_frame_" + std::to_string(GetParam()));

  compositor_->CollectBackingStore(&bs);
}

#if BUILD_HUD
// The debug HUD turns with the picture. It sits at the picture's top-left, so
// on the panel it has to be in the quadrant that holds that corner once
// turned: bottom-left at 90, where an unturned HUD would be top-left.
TEST_P(DrmBackendVkmsRotated, TheHudIsTurnedWithThePicture) {
  // Read once, on the backend's first present.
  ::setenv("IVI_HUD", "1", 1);
  struct Unset {
    ~Unset() { ::unsetenv("IVI_HUD"); }
  } unset;

  FlutterBackingStoreConfig cfg{};
  cfg.struct_size = sizeof(FlutterBackingStoreConfig);
  cfg.size = FlutterSize{static_cast<double>(content_w_),
                         static_cast<double>(content_h_)};
  FlutterBackingStore bs{};
  ASSERT_TRUE(compositor_->CreateBackingStore(&cfg, &bs));
  // A black frame, so whatever is not black is the HUD.
  ASSERT_TRUE(backend_->MakeCurrent());
  glBindFramebuffer(GL_FRAMEBUFFER, bs.open_gl.framebuffer.name);
  glClearColor(0.0F, 0.0F, 0.0F, 1.0F);
  glClear(GL_COLOR_BUFFER_BIT);
  glFinish();
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));

  FlutterLayer layer{};
  layer.struct_size = sizeof(FlutterLayer);
  layer.type = kFlutterLayerContentTypeBackingStore;
  layer.backing_store = &bs;
  layer.size = cfg.size;
  const FlutterLayer* layers[] = {&layer};
  // Twice: imgui lays its window out on the first frame and draws it from the
  // second.
  ASSERT_TRUE(compositor_->PresentLayers(layers, 1));
  ASSERT_TRUE(compositor_->PresentLayers(layers, 1));

  const drm::capture::Image image =
      Snapshot(("rotated_hud_" + std::to_string(GetParam())).c_str());
  ASSERT_FALSE(image.empty());
  const uint32_t w = image.width();
  const uint32_t h = image.height();
  // The panel quadrant holding the picture's top-left corner, counter-
  // clockwise as DRM_MODE_ROTATE_* turns a plane.
  uint32_t qx = 0;
  uint32_t qy = 0;
  switch (GetParam()) {
    case 90:
      qy = h / 2;
      break;
    case 180:
      qx = w / 2;
      qy = h / 2;
      break;
    case 270:
      qx = w / 2;
      break;
    default:
      break;
  }
  size_t inside = 0;
  size_t outside = 0;
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      if ((image.pixels()[static_cast<size_t>(y) * w + x] & 0x00FFFFFFu) == 0) {
        continue;
      }
      const bool in = x >= qx && x < qx + w / 2 && y >= qy && y < qy + h / 2;
      ++(in ? inside : outside);
    }
  }
  EXPECT_GT(inside, 1000u) << "no HUD where the picture's top-left landed";
  EXPECT_EQ(outside, 0u) << "HUD pixels outside that quadrant";

  compositor_->CollectBackingStore(&bs);
}
#endif  // BUILD_HUD
#endif  // IHS_TEST_HAVE_CAPTURE

INSTANTIATE_TEST_SUITE_P(Angles,
                         DrmBackendVkmsRotated,
                         ::testing::Values(0, 90, 180, 270),
                         [](const ::testing::TestParamInfo<int>& info) {
                           return "Rotate" + std::to_string(info.param);
                         });

// An additional output (a second [[view.output]]) on its own CRTC, rotated by
// its own setting (#848). A secondary has no window surface: when its frame
// takes the GL composite it is drawn, turned, into its own scanout buffers and
// committed on its own CRTC. Needs a vkms card with two connected outputs:
// third_party/drm-cxx/scripts/vkms_dual.sh up (root, Linux >= 6.11).
struct VkmsDualCard {
  std::string path;
  std::string connectors[2];
  uint32_t mode_w[2]{};
  uint32_t mode_h[2]{};
};

// A vkms card with two connected outputs, or the card IHS_TEST_DRM_DUAL_CARD
// names, with its first two connected ones (a board's, for a hardware run).
VkmsDualCard FindVkmsDual() {
  const char* forced = std::getenv("IHS_TEST_DRM_DUAL_CARD");
  for (int i = 0; i < 8; ++i) {
    const std::string path = forced != nullptr
                                 ? std::string(forced)
                                 : "/dev/dri/card" + std::to_string(i);
    const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
      if (forced != nullptr) {
        return {};
      }
      continue;
    }
    drmVersionPtr v = drmGetVersion(fd);
    const bool is_vkms =
        v != nullptr && v->name != nullptr && std::string(v->name) == "vkms";
    if (v != nullptr) {
      drmFreeVersion(v);
    }
    VkmsDualCard out;
    int found = 0;
    if (is_vkms || forced != nullptr) {
      if (drmModeRes* res = drmModeGetResources(fd); res != nullptr) {
        for (int c = 0; c < res->count_connectors && found < 2; ++c) {
          drmModeConnector* conn = drmModeGetConnector(fd, res->connectors[c]);
          if (conn == nullptr) {
            continue;
          }
          if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
            out.connectors[found] =
                std::string(ConnectorTypeName(conn->connector_type)) + "-" +
                std::to_string(conn->connector_type_id);
            out.mode_w[found] = conn->modes[0].hdisplay;
            out.mode_h[found] = conn->modes[0].vdisplay;
            ++found;
          }
          drmModeFreeConnector(conn);
        }
        drmModeFreeResources(res);
      }
    }
    ::close(fd);
    if (found == 2) {
      out.path = path;
      return out;
    }
    if (forced != nullptr) {
      return {};
    }
  }
  return {};
}

class DrmBackendVkmsDual : public ::testing::TestWithParam<int> {
 protected:
  void SetUp() override {
    card_ = FindVkmsDual();
    if (card_.path.empty()) {
      GTEST_SKIP() << "no vkms card with two connected outputs "
                      "(sudo third_party/drm-cxx/scripts/vkms_dual.sh up)";
    }
    display_ = std::make_unique<DrmDisplay>(0, 0, 0.0, card_.path,
                                            /*no_seat=*/true);
    drm::Device* dev = display_->SharedDevice();
    if (dev == nullptr) {
      GTEST_SKIP() << "no DRM master on " << card_.path;
    }
    DrmConfig cfg{card_.path, std::nullopt, std::nullopt,
                  /*debug_backend=*/false};
    cfg.no_seat = true;
    cfg.disable_cursor = !cursor_;
    cfg.connector_name = card_.connectors[0];
    backend_ =
        DrmBackend::Create(cfg, display_->session(), dev, display_.get());
    ASSERT_NE(backend_, nullptr) << "DrmBackend::Create failed on vkms";
    display_->SetFlipHandler(&DrmBackend::UnifiedPageFlipHandler);
    display_->StartFlipReader();

    ASSERT_TRUE(
        backend_->AddOutput(card_.connectors[1], 1, GetParam(), {}, mode_))
        << "AddOutput(" << card_.connectors[1] << ") refused";
    secondary_ = backend_->CompositorForViewForTest(1);
    ASSERT_NE(secondary_, backend_->compositor());
    const bool swap = GetParam() == 90 || GetParam() == 270;
    render_w_ = swap ? card_.mode_h[1] : card_.mode_w[1];
    render_h_ = swap ? card_.mode_w[1] : card_.mode_h[1];
  }

  void TearDown() override {
    backend_.reset();
    display_.reset();
  }

#if IHS_TEST_HAVE_CAPTURE
  static constexpr uint32_t kRed = 0x00FF0000u;
  static constexpr uint32_t kGreen = 0x0000FF00u;
  static constexpr uint32_t kBlue = 0x000000FFu;
  static constexpr uint32_t kWhite = 0x00FFFFFFu;

  // Presents one Flutter frame of @p w x @p h on the secondary: red, green,
  // blue and white quadrants as Flutter draws them (GL's y = 0 the bottom
  // row), or all @p solid when it is set.
  void PresentQuadrants(const uint32_t w,
                        const uint32_t h,
                        const std::optional<uint32_t> solid = std::nullopt) {
    FlutterBackingStoreConfig cfg{};
    cfg.struct_size = sizeof(FlutterBackingStoreConfig);
    cfg.size = FlutterSize{static_cast<double>(w), static_cast<double>(h)};
    FlutterBackingStore bs{};
    ASSERT_TRUE(backend_->MakeCurrent());
    ASSERT_TRUE(secondary_->CreateBackingStore(&cfg, &bs));

    glBindFramebuffer(GL_FRAMEBUFFER, bs.open_gl.framebuffer.name);
    glEnable(GL_SCISSOR_TEST);
    const auto hw = static_cast<GLsizei>(w / 2);
    const auto hh = static_cast<GLsizei>(h / 2);
    const struct {
      GLint x;
      GLint y;
      uint32_t rgb;
    } fills[] = {{0, hh, solid.value_or(kRed)},
                 {hw, hh, solid.value_or(kGreen)},
                 {0, 0, solid.value_or(kBlue)},
                 { hw,
                   0,
                   solid.value_or(kWhite) }};
    for (const auto& f : fills) {
      glScissor(f.x, f.y, hw, hh);
      glClearColor(static_cast<float>((f.rgb >> 16U) & 0xFFU) / 255.0F,
                   static_cast<float>((f.rgb >> 8U) & 0xFFU) / 255.0F,
                   static_cast<float>(f.rgb & 0xFFU) / 255.0F, 1.0F);
      glClear(GL_COLOR_BUFFER_BIT);
    }
    glDisable(GL_SCISSOR_TEST);
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));

    FlutterLayer layer{};
    layer.struct_size = sizeof(FlutterLayer);
    layer.type = kFlutterLayerContentTypeBackingStore;
    layer.backing_store = &bs;
    layer.size = cfg.size;
    const FlutterLayer* layers[] = {&layer};
    EXPECT_TRUE(secondary_->PresentLayers(layers, 1));
    secondary_->CollectBackingStore(&bs);
  }

  // What the secondary's CRTC scans out now. @p name, when given, also lands
  // as a PNG in IHS_TEST_CAPTURE_DIR.
  drm::capture::Image CaptureSecondary(const std::string& name = {}) {
    auto shot = drm::capture::snapshot(backend_->device(),
                                       secondary_->OutputForTest().crtc_id());
    EXPECT_TRUE(shot) << "snapshot failed: " << shot.error().message();
    if (!shot) {
      return {};
    }
    drm::capture::Image image = std::move(shot.value());
    if (const char* dir = std::getenv("IHS_TEST_CAPTURE_DIR");
        dir != nullptr && !name.empty()) {
      (void)drm::capture::write_png(image, std::string(dir) + "/" + name + "_" +
                                               std::to_string(GetParam()) +
                                               ".png");
    }
    return image;
  }

  static uint32_t At(const drm::capture::Image& image,
                     const uint32_t x,
                     const uint32_t y) {
    return image.pixels()[static_cast<size_t>(y) * image.width() + x] &
           0x00FFFFFFu;
  }

  // Where PresentQuadrants' four land on the panel, top-left, top-right,
  // bottom-left, bottom-right. Written out per angle, as
  // DrmBackendVkmsRotated does, so it does not share a mistake with the code
  // under test.
  [[nodiscard]] static std::array<uint32_t, 4> TurnedQuadrants() {
    switch (GetParam()) {
      case 90:
        return {kGreen, kWhite, kRed, kBlue};
      case 180:
        return {kWhite, kBlue, kGreen, kRed};
      case 270:
        return {kBlue, kRed, kWhite, kGreen};
      default:
        return {kRed, kGreen, kBlue, kWhite};
    }
  }

  void ExpectQuadrants(const drm::capture::Image& image) const {
    const std::array<uint32_t, 4> want = TurnedQuadrants();
    const uint32_t w = image.width();
    const uint32_t h = image.height();
    EXPECT_EQ(At(image, w / 4, h / 4), want[0]) << "top-left";
    EXPECT_EQ(At(image, 3 * w / 4, h / 4), want[1]) << "top-right";
    EXPECT_EQ(At(image, w / 4, 3 * h / 4), want[2]) << "bottom-left";
    EXPECT_EQ(At(image, 3 * w / 4, 3 * h / 4), want[3]) << "bottom-right";
  }
#endif  // IHS_TEST_HAVE_CAPTURE

  // A mode the secondary's connector offers at a different size from the one
  // it is driving; nullopt when it offers none.
  [[nodiscard]] std::optional<drmModeModeInfo> OtherSecondaryMode() const {
    const int fd = backend_->device().fd();
    std::optional<drmModeModeInfo> out;
    drmModeConnector* conn =
        drmModeGetConnector(fd, secondary_->OutputForTest().connector_id());
    if (conn == nullptr) {
      return out;
    }
    for (int i = 0; i < conn->count_modes; ++i) {
      const drmModeModeInfo& m = conn->modes[i];
      // Even halves, so the quadrant probes sit well inside each one.
      if ((m.hdisplay != card_.mode_w[1] || m.vdisplay != card_.mode_h[1]) &&
          m.hdisplay >= 320 && m.vdisplay >= 240 && m.hdisplay % 4 == 0 &&
          m.vdisplay % 4 == 0) {
        out = m;
        break;
      }
    }
    drmModeFreeConnector(conn);
    return out;
  }

  VkmsDualCard card_;
  bool cursor_{false};
  std::string mode_;  // AddOutput's, for the secondary
  std::unique_ptr<DrmDisplay> display_;
  std::unique_ptr<DrmBackend> backend_;
  DrmCompositor* secondary_{nullptr};
  uint32_t render_w_{0};
  uint32_t render_h_{0};
};

// A VT switch-out revokes master for every CRTC on the card, not only the
// primary's; the secondary is gated and re-armed with it (#856).
TEST_P(DrmBackendVkmsDual, PauseAndResumeReachTheSecondary) {
  ASSERT_FALSE(secondary_->paused());
  backend_->OnSessionPaused();
  EXPECT_TRUE(secondary_->paused());
  backend_->OnSessionResumed(display_->SharedDevice()->fd());
  EXPECT_FALSE(secondary_->paused());
}

// #1009: a gone secondary drops its frames, through a session resume too,
// until it is back.
TEST_P(DrmBackendVkmsDual, AGoneSecondaryIsParkedUntilItIsBack) {
  EXPECT_FALSE(backend_->OnAdditionalOutputRemoved(card_.connectors[0], ""));
  EXPECT_FALSE(backend_->OnAdditionalOutputRemoved(card_.connectors[1],
                                                   "/dev/dri/card99"));
  EXPECT_EQ(backend_->OnAdditionalOutputRemoved(card_.connectors[1], ""),
            std::optional<int64_t>(1));
  EXPECT_TRUE(secondary_->unplugged());
  EXPECT_FALSE(backend_->OnAdditionalOutputRemoved(card_.connectors[1], ""));

  backend_->OnSessionPaused();
  backend_->OnSessionResumed(display_->SharedDevice()->fd());
  EXPECT_TRUE(secondary_->unplugged()) << "a resume does not bring it back";
  EXPECT_FALSE(secondary_->paused());

  const auto back =
      backend_->OnAdditionalOutputReturned(card_.connectors[1], "");
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(back->view_id, 1);
  EXPECT_EQ(back->width, render_w_);
  EXPECT_EQ(back->height, render_h_);
  EXPECT_FALSE(secondary_->unplugged());
  EXPECT_FALSE(backend_->OnAdditionalOutputReturned(card_.connectors[1], ""));
}

// A reconfigure naming a connector that is not an additional output, or one
// whose mode did not move, changes nothing.
TEST_P(DrmBackendVkmsDual, AReconfigureWithNothingToAdoptIsIgnored) {
  EXPECT_FALSE(
      backend_->OnAdditionalOutputReconfigured("no-such-connector", ""));
  EXPECT_FALSE(
      backend_->OnAdditionalOutputReconfigured(card_.connectors[0], ""))
      << "the primary is not an additional output";
  EXPECT_FALSE(
      backend_->OnAdditionalOutputReconfigured(card_.connectors[1], ""))
      << "the secondary's mode did not change";
  EXPECT_FALSE(backend_->RequestAdditionalOutputMode(
      1, secondary_->OutputForTest().mode()));
}

// A new mode on the secondary's connector is laid out at, turned, as AddOutput
// laid out the first.
TEST_P(DrmBackendVkmsDual, AModeChangeResizesTheView) {
  const auto other = OtherSecondaryMode();
  if (!other) {
    GTEST_SKIP() << card_.connectors[1] << " offers no other mode";
  }
  const auto spec = backend_->RequestAdditionalOutputMode(1, *other);
  ASSERT_TRUE(spec.has_value());
  const bool swap = GetParam() == 90 || GetParam() == 270;
  EXPECT_EQ(spec->view_id, 1);
  EXPECT_EQ(spec->width, swap ? other->vdisplay : other->hdisplay);
  EXPECT_EQ(spec->height, swap ? other->hdisplay : other->vdisplay);
  const auto views = backend_->AdditionalViews();
  ASSERT_EQ(views.size(), 1u);
  EXPECT_EQ(views[0].width, spec->width);
  EXPECT_EQ(views[0].height, spec->height);
  // Asked again, it is the mode being driven.
  EXPECT_FALSE(backend_->RequestAdditionalOutputMode(1, *other));
}

// The view is laid out at the secondary's mode, turned.
// [[view.output]] mode, from the first frame on and over a replug.
class DrmBackendVkmsDualMode : public DrmBackendVkmsDual {
 protected:
  // The fixture's backend again, with @p mode asked for.
  void Restart(const std::string& mode) {
    DrmBackendVkmsDual::TearDown();
    mode_ = mode;
    DrmBackendVkmsDual::SetUp();
  }
  static std::string SpecOf(const drmModeModeInfo& m) {
    return std::to_string(m.hdisplay) + "x" + std::to_string(m.vdisplay) + "@" +
           std::to_string(m.vrefresh);
  }
};

TEST_P(DrmBackendVkmsDualMode, ItIsDrivenAtTheModeAskedFor) {
  const auto other = OtherSecondaryMode();
  if (!other) {
    GTEST_SKIP() << card_.connectors[1] << " offers no other mode";
  }
  Restart(SpecOf(*other));
  const bool swap = GetParam() == 90;
  const uint32_t w = swap ? other->vdisplay : other->hdisplay;
  const uint32_t h = swap ? other->hdisplay : other->vdisplay;
  const auto views = backend_->AdditionalViews();
  ASSERT_EQ(views.size(), 1u);
  EXPECT_EQ(views[0].width, w);
  EXPECT_EQ(views[0].height, h);

  // Its connector's events do not bring the preferred mode back.
  EXPECT_FALSE(
      backend_->OnAdditionalOutputReconfigured(card_.connectors[1], {}));
  ASSERT_TRUE(backend_->OnAdditionalOutputRemoved(card_.connectors[1], {}));
  const auto back =
      backend_->OnAdditionalOutputReturned(card_.connectors[1], {});
  ASSERT_TRUE(back);
  EXPECT_EQ(back->width, w);
  EXPECT_EQ(back->height, h);
}

TEST_P(DrmBackendVkmsDualMode, OneItDoesNotOfferIsThePreferredOne) {
  for (const char* const mode : {"17x17@17", "1920x1080", "1080p"}) {
    Restart(mode);
    const auto views = backend_->AdditionalViews();
    ASSERT_EQ(views.size(), 1u) << mode;
    EXPECT_EQ(views[0].width, render_w_) << mode;
    EXPECT_EQ(views[0].height, render_h_) << mode;
  }
}

INSTANTIATE_TEST_SUITE_P(Turns,
                         DrmBackendVkmsDualMode,
                         ::testing::Values(0, 90));

TEST_P(DrmBackendVkmsDual, TheViewRendersAtItsTurnedExtent) {
  const auto views = backend_->AdditionalViews();
  ASSERT_EQ(views.size(), 1u);
  EXPECT_EQ(views[0].view_id, 1);
  EXPECT_EQ(views[0].width, render_w_);
  EXPECT_EQ(views[0].height, render_h_);
}

// A vkms card other than @p not_path with a connected output, or the card
// IHS_TEST_DRM_OTHER_CARD names (a board's second card, for a hardware run).
struct VkmsOtherCard {
  std::string path;
  std::string connector;
  uint32_t mode_w = 0;
  uint32_t mode_h = 0;
};

VkmsOtherCard FindOtherVkms(const std::string& not_path) {
  const char* forced = std::getenv("IHS_TEST_DRM_OTHER_CARD");
  for (int i = 0; i < 8; ++i) {
    const std::string path = forced != nullptr
                                 ? std::string(forced)
                                 : "/dev/dri/card" + std::to_string(i);
    if (path == not_path) {
      continue;
    }
    const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
      if (forced != nullptr) {
        return {};
      }
      continue;
    }
    drmVersionPtr v = drmGetVersion(fd);
    const bool is_vkms =
        v != nullptr && v->name != nullptr && std::string(v->name) == "vkms";
    if (v != nullptr) {
      drmFreeVersion(v);
    }
    VkmsOtherCard out;
    if (is_vkms || forced != nullptr) {
      if (drmModeRes* res = drmModeGetResources(fd); res != nullptr) {
        for (int c = 0; c < res->count_connectors && out.path.empty(); ++c) {
          drmModeConnector* conn = drmModeGetConnector(fd, res->connectors[c]);
          if (conn == nullptr) {
            continue;
          }
          if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
            out.path = path;
            out.connector =
                std::string(ConnectorTypeName(conn->connector_type)) + "-" +
                std::to_string(conn->connector_type_id);
            out.mode_w = conn->modes[0].hdisplay;
            out.mode_h = conn->modes[0].vdisplay;
          }
          drmModeFreeConnector(conn);
        }
        drmModeFreeResources(res);
      }
    }
    ::close(fd);
    if (!out.path.empty() || forced != nullptr) {
      return out;
    }
  }
  return {};
}

// What another process would get of the card at @p path: an open file that is
// its DRM master, which the kernel makes of the first to open a card that has
// none. -1 when someone else is.
int TakeMaster(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd >= 0 && drmIsMaster(fd) == 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

// One engine across two cards on drm-kms-egl (#1004): the primary on the dual
// vkms card, an additional output on another vkms card. Its frames are drawn
// on the primary card's GPU and imported there.
class DrmBackendVkmsCrossCard : public ::testing::Test {
 protected:
  void SetUp() override {
    card_ = FindVkmsDual();
    if (card_.path.empty()) {
      GTEST_SKIP() << "no vkms card with two connected outputs";
    }
    other_ = FindOtherVkms(card_.path);
    if (other_.path.empty()) {
      GTEST_SKIP() << "no second vkms card with a connected output "
                      "(modprobe vkms gives one; vkms_dual.sh up the other)";
    }
    display_ = std::make_unique<DrmDisplay>(0, 0, 0.0, card_.path,
                                            /*no_seat=*/true);
    drm::Device* dev = display_->SharedDevice();
    if (dev == nullptr) {
      GTEST_SKIP() << "no DRM master on " << card_.path;
    }
    DrmConfig cfg{card_.path, std::nullopt, std::nullopt, false};
    cfg.no_seat = true;
    cfg.disable_cursor = true;
    cfg.connector_name = card_.connectors[0];
    backend_ =
        DrmBackend::Create(cfg, display_->session(), dev, display_.get());
    ASSERT_NE(backend_, nullptr) << "DrmBackend::Create failed on vkms";
    display_->SetFlipHandler(&DrmBackend::UnifiedPageFlipHandler);
    display_->StartFlipReader();
  }

  void TearDown() override {
    backend_.reset();
    display_.reset();
  }

  // One cleared frame through @p comp, the way the engine presents a view.
  [[nodiscard]] bool Present(DrmCompositor* comp,
                             const uint32_t w,
                             const uint32_t h) const {
    FlutterBackingStoreConfig cfg{};
    cfg.struct_size = sizeof(FlutterBackingStoreConfig);
    cfg.size = FlutterSize{static_cast<double>(w), static_cast<double>(h)};
    FlutterBackingStore bs{};
    if (!backend_->MakeCurrent() || !comp->CreateBackingStore(&cfg, &bs)) {
      return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, bs.open_gl.framebuffer.name);
    glClearColor(1.0F, 0.5F, 0.0F, 1.0F);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    FlutterLayer layer{};
    layer.struct_size = sizeof(FlutterLayer);
    layer.type = kFlutterLayerContentTypeBackingStore;
    layer.backing_store = &bs;
    layer.size = cfg.size;
    const FlutterLayer* layers[] = {&layer};
    const bool ok = comp->PresentLayers(layers, 1);
    comp->CollectBackingStore(&bs);
    return ok;
  }

  // The framebuffers the planes on @p crtc of the card at @p fd scan out: the
  // plane path may put a full-screen layer on an overlay as well as on the
  // primary.
  static std::vector<uint32_t> ScannedOut(const int fd, const uint32_t crtc) {
    std::vector<uint32_t> fbs;
    drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    drmModePlaneRes* res = drmModeGetPlaneResources(fd);
    if (res == nullptr) {
      return fbs;
    }
    for (uint32_t i = 0; i < res->count_planes; ++i) {
      drmModePlane* p = drmModeGetPlane(fd, res->planes[i]);
      if (p != nullptr && p->crtc_id == crtc && p->fb_id != 0) {
        fbs.push_back(p->fb_id);
      }
      if (p != nullptr) {
        drmModeFreePlane(p);
      }
    }
    drmModeFreePlaneResources(res);
    return fbs;
  }

  VkmsDualCard card_;
  VkmsOtherCard other_;
  std::unique_ptr<DrmDisplay> display_;
  std::unique_ptr<DrmBackend> backend_;
};

TEST_F(DrmBackendVkmsCrossCard, AnOutputOnAnotherCardIsDrivenThere) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  const auto views = backend_->AdditionalViews();
  ASSERT_EQ(views.size(), 1u);
  EXPECT_EQ(views[0].view_id, 1);
  EXPECT_EQ(views[0].width, other_.mode_w);
  EXPECT_EQ(views[0].height, other_.mode_h);
  EXPECT_EQ(views[0].output_name, other_.connector);
  DrmCompositor* other = backend_->CompositorForViewForTest(1);
  ASSERT_NE(other, nullptr);
  ASSERT_NE(other->card(), nullptr);
  EXPECT_EQ(other->card()->path(), other_.path);
  EXPECT_NE(other->card()->fd(), backend_->drm_fd());
  EXPECT_EQ(backend_->OtherCards(), std::vector<std::string>{other_.path});
  // The other card's output took none of this card's CRTCs.
  EXPECT_TRUE(backend_->AddOutput(card_.connectors[1], 2, 0));
  EXPECT_EQ(backend_->CompositorForViewForTest(2)->card(), nullptr);
  EXPECT_EQ(backend_->OtherCards().size(), 1u);
}

TEST_F(DrmBackendVkmsCrossCard, EachCardScansOutItsViewAndReadsItsFlips) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  DrmCompositor* first = backend_->compositor();
  DrmCompositor* other = backend_->CompositorForViewForTest(1);
  ASSERT_NE(other, nullptr);
  ASSERT_NE(other->card(), nullptr);
  const int other_fd = other->card()->fd();
  const uint32_t other_crtc = other->OutputForTest().crtc_id();
  std::vector<std::vector<uint32_t>> fbs;
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(Present(first, card_.mode_w[0], card_.mode_h[0])) << i;
    ASSERT_TRUE(Present(other, other_.mode_w, other_.mode_h)) << i;
    fbs.push_back(ScannedOut(other_fd, other_crtc));
  }
  EXPECT_FALSE(fbs.back().empty()) << "nothing reached the other card's CRTC";
  // Each frame is a new framebuffer, or the other of a GL composite's two.
  std::vector<std::vector<uint32_t>> distinct = fbs;
  std::sort(distinct.begin(), distinct.end());
  distinct.erase(std::unique(distinct.begin(), distinct.end()), distinct.end());
  EXPECT_GT(distinct.size(), 1u) << "the other card's CRTC kept one frame";
  // Its flips arrive on its own card's fd, which the primary's reader does
  // not read.
  for (int i = 0; i < 100 && other->IsFlipPending(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_FALSE(other->IsFlipPending())
      << "no flip event reached the output on the other card";
}

#if IHS_TEST_HAVE_CAPTURE
// What the other card scans out is the frame drawn on this card's GPU: the
// import carried the pixels, not just a framebuffer.
TEST_F(DrmBackendVkmsCrossCard, TheOtherCardShowsTheFrameDrawnHere) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  DrmCompositor* other = backend_->CompositorForViewForTest(1);
  ASSERT_NE(other, nullptr);
  ASSERT_NE(other->card(), nullptr);
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(Present(other, other_.mode_w, other_.mode_h)) << i;
  }
  for (int i = 0; i < 100 && other->IsFlipPending(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  auto shot = drm::capture::snapshot(other->card()->device(),
                                     other->OutputForTest().crtc_id());
  ASSERT_TRUE(shot) << "snapshot failed: " << shot.error().message();
  const drm::capture::Image& image = shot.value();
  ASSERT_GT(image.width(), 0u);
  const uint32_t center =
      image.pixels()[static_cast<size_t>(image.height() / 2) * image.width() +
                     image.width() / 2] &
      0x00FFFFFFu;
  // Present clears to (1.0, 0.5, 0.0): orange, green rounded either way.
  EXPECT_EQ(center & 0xFF0000u, 0xFF0000u) << std::hex << center;
  EXPECT_NEAR(static_cast<int>((center >> 8U) & 0xFFU), 0x80, 1)
      << std::hex << center;
  EXPECT_EQ(center & 0xFFu, 0u) << std::hex << center;
}
#endif

// A resume names its card: the other card's output comes back on that card's
// alone, and the primary's card's on its own.
TEST_F(DrmBackendVkmsCrossCard, AResumeReachesOnlyTheOutputsOnItsCard) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 2, 0));
  DrmCompositor* other = backend_->CompositorForViewForTest(1);
  DrmCompositor* same = backend_->CompositorForViewForTest(2);
  backend_->OnSessionPaused();
  EXPECT_TRUE(other->paused());
  EXPECT_TRUE(same->paused());
  backend_->ResumeOtherCard(other_.path);
  EXPECT_FALSE(other->paused());
  EXPECT_TRUE(same->paused()) << "another card's resume reached this card's";
  EXPECT_TRUE(backend_->compositor()->paused());
  backend_->OnSessionPaused();
  backend_->OnSessionResumed(backend_->drm_fd());
  EXPECT_FALSE(same->paused());
  EXPECT_FALSE(backend_->compositor()->paused());
  EXPECT_TRUE(other->paused()) << "this card's resume reached another card's";
}

// With its outputs all gone another process can have the card (#1035), and
// while one has it an output that is back waits.
TEST_F(DrmBackendVkmsCrossCard, ACardWithNoOutputLeftIsGivenUpAndTakenAgain) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  ASSERT_TRUE(Present(backend_->CompositorForViewForTest(1), other_.mode_w,
                      other_.mode_h));
  EXPECT_EQ(TakeMaster(other_.path), -1);
  for (int round = 0; round < 3; ++round) {
    ASSERT_TRUE(
        backend_->OnAdditionalOutputRemoved(other_.connector, other_.path));
    EXPECT_EQ(backend_->CompositorForViewForTest(1)->card()->fd(), -1);
    const int theirs = TakeMaster(other_.path);
    ASSERT_GE(theirs, 0) << "round " << round << ": the card is still held";
    EXPECT_FALSE(
        backend_->OnAdditionalOutputReturned(other_.connector, other_.path));
    EXPECT_TRUE(backend_->CompositorForViewForTest(1)->unplugged());
    ::close(theirs);
    ASSERT_TRUE(
        backend_->OnAdditionalOutputReturned(other_.connector, other_.path));
    EXPECT_EQ(TakeMaster(other_.path), -1);
    DrmCompositor* other = backend_->CompositorForViewForTest(1);
    for (int i = 0; i < 3; ++i) {
      ASSERT_TRUE(Present(other, other_.mode_w, other_.mode_h)) << i;
      ASSERT_TRUE(
          Present(backend_->compositor(), card_.mode_w[0], card_.mode_h[0]));
    }
    EXPECT_FALSE(
        ScannedOut(other->card()->fd(), other->OutputForTest().crtc_id())
            .empty());
    for (int i = 0; i < 100 && other->IsFlipPending(); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_FALSE(other->IsFlipPending()) << "its flips are not read again";
  }
}

// The engine goes on with a suspended view: stores it held when the card went,
// and frames it draws meanwhile, through the callbacks it uses.
TEST_F(DrmBackendVkmsCrossCard, TheEngineKeepsItsStoresWhileTheCardIsAway) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  ASSERT_TRUE(backend_->MakeCurrent());
  const FlutterCompositor engine = backend_->GetCompositorConfig();
  const auto create = [&](FlutterBackingStore& bs) {
    FlutterBackingStoreConfig cfg{};
    cfg.struct_size = sizeof(FlutterBackingStoreConfig);
    cfg.size = FlutterSize{static_cast<double>(other_.mode_w),
                           static_cast<double>(other_.mode_h)};
    cfg.view_id = 1;
    return engine.create_backing_store_callback(&cfg, &bs, engine.user_data);
  };
  const auto present = [&](FlutterBackingStore& bs) {
    FlutterLayer layer{};
    layer.struct_size = sizeof(FlutterLayer);
    layer.type = kFlutterLayerContentTypeBackingStore;
    layer.backing_store = &bs;
    layer.size = FlutterSize{static_cast<double>(other_.mode_w),
                             static_cast<double>(other_.mode_h)};
    const FlutterLayer* layers[] = {&layer};
    FlutterPresentViewInfo info{};
    info.struct_size = sizeof(FlutterPresentViewInfo);
    info.view_id = 1;
    info.layers = layers;
    info.layers_count = 1;
    info.user_data = engine.user_data;
    return engine.present_view_callback(&info);
  };
  const auto collect = [&](FlutterBackingStore& bs) {
    return engine.collect_backing_store_callback(&bs, engine.user_data);
  };
  FlutterBackingStore before{};
  FlutterBackingStore during{};
  FlutterBackingStore across{};
  ASSERT_TRUE(create(before));
  ASSERT_TRUE(
      backend_->OnAdditionalOutputRemoved(other_.connector, other_.path));
  EXPECT_TRUE(present(before)) << "a frame drawn before the card went";
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(create(during)) << i;
    EXPECT_TRUE(present(during)) << i;
    EXPECT_TRUE(collect(during)) << i;
  }
  ASSERT_TRUE(create(across));
  ASSERT_TRUE(
      backend_->OnAdditionalOutputReturned(other_.connector, other_.path));
  EXPECT_TRUE(present(across)) << "a frame drawn while the card was away";
  EXPECT_TRUE(collect(across));
  EXPECT_TRUE(collect(before)) << "a store of two compositors ago";
  for (int i = 0; i < 3; ++i) {
    FlutterBackingStore after{};
    ASSERT_TRUE(create(after)) << i;
    EXPECT_TRUE(present(after)) << i;
    EXPECT_TRUE(collect(after)) << i;
  }
  const DrmCompositor* other = backend_->CompositorForViewForTest(1);
  EXPECT_FALSE(ScannedOut(other->card()->fd(), other->OutputForTest().crtc_id())
                   .empty());
}

// The engine presents on its raster thread while the platform thread gives the
// card up and takes it again.
TEST_F(DrmBackendVkmsCrossCard, TheCardComesAndGoesUnderThePresents) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  const FlutterCompositor engine = backend_->GetCompositorConfig();
  ASSERT_TRUE(backend_->ClearCurrent());
  std::atomic<bool> stop{false};
  std::atomic<int> failed{0};
  std::thread raster([&] {
    if (!backend_->MakeCurrent()) {
      ++failed;
      return;
    }
    while (!stop.load()) {
      for (int64_t view = 0; view < 2; ++view) {
        FlutterBackingStoreConfig cfg{};
        cfg.struct_size = sizeof(FlutterBackingStoreConfig);
        cfg.size = FlutterSize{
            static_cast<double>(view == 0 ? card_.mode_w[0] : other_.mode_w),
            static_cast<double>(view == 0 ? card_.mode_h[0] : other_.mode_h)};
        cfg.view_id = view;
        FlutterBackingStore bs{};
        if (!engine.create_backing_store_callback(&cfg, &bs,
                                                  engine.user_data)) {
          ++failed;
          continue;
        }
        FlutterLayer layer{};
        layer.struct_size = sizeof(FlutterLayer);
        layer.type = kFlutterLayerContentTypeBackingStore;
        layer.backing_store = &bs;
        layer.size = cfg.size;
        const FlutterLayer* layers[] = {&layer};
        FlutterPresentViewInfo info{};
        info.struct_size = sizeof(FlutterPresentViewInfo);
        info.view_id = view;
        info.layers = layers;
        info.layers_count = 1;
        info.user_data = engine.user_data;
        failed += engine.present_view_callback(&info) ? 0 : 1;
        failed += engine.collect_backing_store_callback(&bs, engine.user_data)
                      ? 0
                      : 1;
      }
    }
    (void)backend_->ClearCurrent();
  });
  for (int i = 0; i < 15; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(7 * (i % 5)));
    EXPECT_TRUE(
        backend_->OnAdditionalOutputRemoved(other_.connector, other_.path));
    const int theirs = TakeMaster(other_.path);
    EXPECT_GE(theirs, 0) << i;
    if (theirs >= 0) {
      ::close(theirs);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5 * (i % 4)));
    EXPECT_TRUE(
        backend_->OnAdditionalOutputReturned(other_.connector, other_.path));
  }
  stop = true;
  raster.join();
  EXPECT_EQ(failed.load(), 0);
}

// Gone and back on another card, matched by card as a reconfigure is (#1009).
TEST_F(DrmBackendVkmsCrossCard, AGoneOutputIsMatchedByCard) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  DrmCompositor* other = backend_->CompositorForViewForTest(1);
  ASSERT_NE(other, nullptr);
  EXPECT_FALSE(backend_->OnAdditionalOutputRemoved(other_.connector, ""));
  EXPECT_FALSE(
      backend_->OnAdditionalOutputRemoved(other_.connector, card_.path));
  EXPECT_FALSE(other->unplugged());
  EXPECT_EQ(backend_->OnAdditionalOutputRemoved(other_.connector, other_.path),
            std::optional<int64_t>(1));
  EXPECT_TRUE(other->unplugged());
  EXPECT_FALSE(backend_->OnAdditionalOutputReturned(other_.connector, ""));
  const auto back =
      backend_->OnAdditionalOutputReturned(other_.connector, other_.path);
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(back->view_id, 1);
  EXPECT_EQ(back->width, other_.mode_w);
  EXPECT_EQ(back->height, other_.mode_h);
  // The card was given up meanwhile, and its compositor with it (#1035).
  EXPECT_FALSE(backend_->CompositorForViewForTest(1)->unplugged());
}

// The cards the other way round: both additional outputs on the dual card, with
// a cursor each.
class DrmBackendVkmsTwoOnOtherCard : public DrmBackendVkmsCrossCard {
 protected:
  void SetUp() override {
    card_ = FindVkmsDual();
    if (card_.path.empty()) {
      GTEST_SKIP() << "no vkms card with two connected outputs";
    }
    other_ = FindOtherVkms(card_.path);
    if (other_.path.empty()) {
      GTEST_SKIP() << "no second vkms card with a connected output";
    }
    display_ = std::make_unique<DrmDisplay>(0, 0, 0.0, other_.path,
                                            /*no_seat=*/true);
    drm::Device* dev = display_->SharedDevice();
    if (dev == nullptr) {
      GTEST_SKIP() << "no DRM master on " << other_.path;
    }
    DrmConfig cfg{other_.path, std::nullopt, std::nullopt, false};
    cfg.no_seat = true;
    cfg.connector_name = other_.connector;
    backend_ =
        DrmBackend::Create(cfg, display_->session(), dev, display_.get());
    ASSERT_NE(backend_, nullptr);
    display_->SetFlipHandler(&DrmBackend::UnifiedPageFlipHandler);
    display_->StartFlipReader();
    ASSERT_TRUE(backend_->AddOutput(card_.connectors[0], 1, 0, card_.path));
    ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 2, 0, card_.path));
  }
};

TEST_F(DrmBackendVkmsTwoOnOtherCard, TheCardGoesWithTheLastAndComesWithEither) {
  const homescreen::ViewInput input = backend_->InputForView(1);
  for (const int first : {1, 0}) {
    ASSERT_TRUE(
        backend_->OnAdditionalOutputRemoved(card_.connectors[0], card_.path));
    EXPECT_EQ(TakeMaster(card_.path), -1) << "one output is still there";
    ASSERT_TRUE(Present(backend_->CompositorForViewForTest(2), card_.mode_w[1],
                        card_.mode_h[1]));
    ASSERT_TRUE(
        backend_->OnAdditionalOutputRemoved(card_.connectors[1], card_.path));
    const int theirs = TakeMaster(card_.path);
    ASSERT_GE(theirs, 0);
    ::close(theirs);
    // The seat does not know, and goes on moving it.
    if (input.cursor != nullptr) {
      input.cursor->Move(5, 5);
      EXPECT_TRUE(input.cursor->SetShape("text"));
    }
    for (const int i : {first, 1 - first}) {
      ASSERT_TRUE(backend_->OnAdditionalOutputReturned(card_.connectors[i],
                                                       card_.path));
      ASSERT_TRUE(Present(backend_->CompositorForViewForTest(i + 1),
                          card_.mode_w[i], card_.mode_h[i]));
      // One that has not come back yet is drawn, not shown.
      ASSERT_TRUE(Present(backend_->CompositorForViewForTest(2 - i),
                          card_.mode_w[1 - i], card_.mode_h[1 - i]));
    }
    EXPECT_NE(backend_->CompositorForViewForTest(1)->OutputForTest().crtc_id(),
              backend_->CompositorForViewForTest(2)->OutputForTest().crtc_id());
    EXPECT_EQ(backend_->InputForView(1).cursor, input.cursor);
    if (input.cursor != nullptr) {
      input.cursor->Move(50, 50);
      EXPECT_NE(input.cursor->plane_id(), 0u);
    }
  }
}

TEST(DrmBackendVkmsDualRefusal, AnAngleThatIsNotAQuarterTurnIsRefused) {
  const VkmsDualCard card = FindVkmsDual();
  if (card.path.empty()) {
    GTEST_SKIP() << "no vkms card with two connected outputs";
  }
  auto display =
      std::make_unique<DrmDisplay>(0, 0, 0.0, card.path, /*no_seat=*/true);
  drm::Device* dev = display->SharedDevice();
  if (dev == nullptr) {
    GTEST_SKIP() << "no DRM master on " << card.path;
  }
  DrmConfig cfg{card.path, std::nullopt, std::nullopt, false};
  cfg.no_seat = true;
  cfg.disable_cursor = true;
  cfg.connector_name = card.connectors[0];
  auto backend =
      DrmBackend::Create(cfg, display->session(), dev, display.get());
  ASSERT_NE(backend, nullptr);
  EXPECT_FALSE(backend->AddOutput(card.connectors[1], 1, 45));
  EXPECT_TRUE(backend->AdditionalViews().empty());
}

// #1008: a lease of the dual card's two connectors and their CRTCs, one
// backend on it with a view on each, until the lease is revoked. The lease is
// made from this process's own master fd.
class DrmBackendVkmsDualLease : public ::testing::Test {
 protected:
  void SetUp() override {
    card_ = FindVkmsDual();
    if (card_.path.empty()) {
      GTEST_SKIP() << "no vkms card with two connected outputs";
    }
    card_fd_ = ::open(card_.path.c_str(), O_RDWR | O_CLOEXEC);
    if (card_fd_ < 0 || drmIsMaster(card_fd_) == 0) {
      GTEST_SKIP() << "not DRM master on " << card_.path;
    }
    ResolveOutputs();
    if (crtc_[0] == 0 || crtc_[1] == 0) {
      GTEST_SKIP() << "no CRTC apiece for the two connectors";
    }
  }

  void TearDown() override {
    backend_.reset();
    display_.reset();
    if (lease_fd_ >= 0) {
      ::close(lease_fd_);
    }
    if (card_fd_ >= 0) {
      ::close(card_fd_);
    }
  }

  // Leases the first @p outputs connectors with their CRTCs and starts a
  // backend on the lease for the first of them.
  void Lease(const size_t outputs) {
    std::vector<uint32_t> objects;
    for (size_t i = 0; i < outputs; ++i) {
      objects.push_back(connector_[i]);
      objects.push_back(crtc_[i]);
    }
    lease_fd_ = drmModeCreateLease(card_fd_, objects.data(),
                                   static_cast<int>(objects.size()), O_CLOEXEC,
                                   &lessee_);
    ASSERT_GE(lease_fd_, 0) << "drmModeCreateLease: " << std::strerror(errno);
    auto revoked = [this] { return revoked_.load(std::memory_order_acquire); };
    display_ = std::make_unique<DrmDisplay>(
        DrmDisplay::AdoptFd{}, 0, 0, 0.0, lease_fd_, card_.path,
        /*fd_owner=*/nullptr, connector_[0], revoked);
    drm::Device* dev = display_->SharedDevice();
    ASSERT_NE(dev, nullptr);
    DrmConfig cfg{card_.path, std::nullopt, std::nullopt, false};
    cfg.no_seat = true;
    cfg.disable_cursor = true;
    cfg.lease_connector_id = connector_[0];
    cfg.lease_revoked = revoked;
    backend_ =
        DrmBackend::Create(cfg, display_->session(), dev, display_.get());
    ASSERT_NE(backend_, nullptr) << "DrmBackend::Create failed on the lease";
    display_->SetFlipHandler(&DrmBackend::UnifiedPageFlipHandler);
    display_->StartFlipReader();
  }

  // One cleared frame through @p comp, the way the engine presents a view.
  [[nodiscard]] bool Present(DrmCompositor* comp,
                             const uint32_t w,
                             const uint32_t h) const {
    FlutterBackingStoreConfig cfg{};
    cfg.struct_size = sizeof(FlutterBackingStoreConfig);
    cfg.size = FlutterSize{static_cast<double>(w), static_cast<double>(h)};
    FlutterBackingStore bs{};
    if (!backend_->MakeCurrent() || !comp->CreateBackingStore(&cfg, &bs)) {
      return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, bs.open_gl.framebuffer.name);
    glClearColor(0.0F, 0.5F, 1.0F, 1.0F);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    FlutterLayer layer{};
    layer.struct_size = sizeof(FlutterLayer);
    layer.type = kFlutterLayerContentTypeBackingStore;
    layer.backing_store = &bs;
    layer.size = cfg.size;
    const FlutterLayer* layers[] = {&layer};
    const bool ok = comp->PresentLayers(layers, 1);
    comp->CollectBackingStore(&bs);
    return ok;
  }

  // The framebuffer @p crtc scans out, as the lessor sees it.
  [[nodiscard]] uint32_t ScannedOut(const uint32_t crtc) const {
    drmModeCrtc* c = drmModeGetCrtc(card_fd_, crtc);
    const uint32_t fb = c != nullptr ? c->buffer_id : 0;
    if (c != nullptr) {
      drmModeFreeCrtc(c);
    }
    return fb;
  }

  void Revoke() {
    ASSERT_EQ(drmModeRevokeLease(card_fd_, lessee_), 0);
    revoked_.store(true, std::memory_order_release);
  }

  VkmsDualCard card_;
  std::array<uint32_t, 2> connector_{};
  std::array<uint32_t, 2> crtc_{};
  std::unique_ptr<DrmDisplay> display_;
  std::unique_ptr<DrmBackend> backend_;

 private:
  void ResolveOutputs() {
    drmModeRes* res = drmModeGetResources(card_fd_);
    if (res == nullptr) {
      return;
    }
    std::vector<uint32_t> used;
    for (int c = 0; c < res->count_connectors; ++c) {
      drmModeConnector* conn =
          drmModeGetConnector(card_fd_, res->connectors[c]);
      if (conn == nullptr) {
        continue;
      }
      const std::string name =
          std::string(ConnectorTypeName(conn->connector_type)) + "-" +
          std::to_string(conn->connector_type_id);
      for (size_t i = 0; i < 2; ++i) {
        if (name != card_.connectors[i]) {
          continue;
        }
        connector_[i] = conn->connector_id;
        for (int e = 0; e < conn->count_encoders && crtc_[i] == 0; ++e) {
          drmModeEncoder* enc = drmModeGetEncoder(card_fd_, conn->encoders[e]);
          if (enc == nullptr) {
            continue;
          }
          for (int k = 0; k < res->count_crtcs; ++k) {
            const uint32_t id = res->crtcs[k];
            if ((enc->possible_crtcs & (1U << k)) != 0 &&
                std::find(used.begin(), used.end(), id) == used.end()) {
              crtc_[i] = id;
              used.push_back(id);
              break;
            }
          }
          drmModeFreeEncoder(enc);
        }
      }
      drmModeFreeConnector(conn);
    }
    drmModeFreeResources(res);
  }

  int card_fd_ = -1;
  int lease_fd_ = -1;
  uint32_t lessee_ = 0;
  std::atomic<bool> revoked_{false};
};

TEST_F(DrmBackendVkmsDualLease,
       BothLeasedOutputsPresentUntilTheLeaseIsRevoked) {
  Lease(2);
  ASSERT_NE(backend_, nullptr);
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1, 0));
  DrmCompositor* first = backend_->compositor();
  DrmCompositor* second = backend_->CompositorForViewForTest(1);
  ASSERT_NE(second, nullptr);
  ASSERT_NE(second, first);
  EXPECT_EQ(second->OutputForTest().crtc_id(), crtc_[1]);
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(Present(first, card_.mode_w[0], card_.mode_h[0])) << i;
    ASSERT_TRUE(Present(second, card_.mode_w[1], card_.mode_h[1])) << i;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  const uint32_t fb0 = ScannedOut(crtc_[0]);
  const uint32_t fb1 = ScannedOut(crtc_[1]);
  EXPECT_NE(fb0, 0u);
  EXPECT_NE(fb1, 0u) << "nothing reached the second leased CRTC";

  Revoke();
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE(Present(first, card_.mode_w[0], card_.mode_h[0])) << i;
    EXPECT_TRUE(Present(second, card_.mode_w[1], card_.mode_h[1])) << i;
  }
  EXPECT_TRUE(backend_->LeaseRevoked());
  EXPECT_EQ(ScannedOut(crtc_[1]), fb1) << "the second output kept committing";
}

TEST_F(DrmBackendVkmsDualLease, AConnectorOutsideTheLeaseIsRefused) {
  Lease(1);
  ASSERT_NE(backend_, nullptr);
  EXPECT_FALSE(backend_->AddOutput(card_.connectors[1], 1, 0));
}

#if IHS_TEST_HAVE_CAPTURE
// A Flutter frame presented on the secondary reaches its own CRTC, turned:
// red, green, blue, white quadrants as Flutter drew them land where
// DRM_MODE_ROTATE_* would put them. The commit is at ROTATE_0, so the
// readback (blind to a plane's rotation property) sees what the panel shows.
TEST_P(DrmBackendVkmsDual, AFrameReachesTheSecondaryTurned) {
  PresentQuadrants(render_w_, render_h_);
  const drm::capture::Image image = CaptureSecondary("secondary");
  ASSERT_EQ(image.width(), card_.mode_w[1]);
  ASSERT_EQ(image.height(), card_.mode_h[1]);
  ExpectQuadrants(image);
}

// A frame presented while the session is paused does not reach the panel; the
// first one after resume does, through the modeset the resume re-arms.
TEST_P(DrmBackendVkmsDual, APausedSecondaryHoldsItsFrameUntilResume) {
  PresentQuadrants(render_w_, render_h_);
  backend_->OnSessionPaused();
  PresentQuadrants(render_w_, render_h_, kBlue);
  ExpectQuadrants(CaptureSecondary());
  backend_->OnSessionResumed(display_->SharedDevice()->fd());
  PresentQuadrants(render_w_, render_h_, kBlue);
  const drm::capture::Image image = CaptureSecondary("resumed");
  ASSERT_GT(image.width(), 0u);
  EXPECT_EQ(At(image, image.width() / 4, image.height() / 4), kBlue);
  EXPECT_EQ(At(image, 3 * image.width() / 4, 3 * image.height() / 4), kBlue);
}

// #1009: a frame presented while the secondary's connector is gone does not
// reach it; the first one after it is back does, through a modeset.
TEST_P(DrmBackendVkmsDual, AGoneSecondaryHoldsItsFrameUntilItIsBack) {
  PresentQuadrants(render_w_, render_h_);
  ASSERT_TRUE(backend_->OnAdditionalOutputRemoved(card_.connectors[1], ""));
  PresentQuadrants(render_w_, render_h_, kBlue);
  ExpectQuadrants(CaptureSecondary());
  ASSERT_TRUE(backend_->OnAdditionalOutputReturned(card_.connectors[1], ""));
  PresentQuadrants(render_w_, render_h_, kBlue);
  const drm::capture::Image image = CaptureSecondary("back");
  ASSERT_GT(image.width(), 0u);
  EXPECT_EQ(At(image, image.width() / 4, image.height() / 4), kBlue);
  EXPECT_EQ(At(image, 3 * image.width() / 4, 3 * image.height() / 4), kBlue);
}

// #1006: the cursor drawn into the secondary's frame, at the pointer's place
// on the picture as the panel shows it, and gone once the pointer leaves.
class DrmBackendVkmsDualCursor : public DrmBackendVkmsDual {
 protected:
  void SetUp() override {
    const char* gate = std::getenv("IVI_DRM_CURSOR");
    saved_ = gate != nullptr ? std::optional<std::string>(gate) : std::nullopt;
    ::setenv("IVI_DRM_CURSOR", "0", 1);
    cursor_ = true;
    DrmBackendVkmsDual::SetUp();
  }
  void TearDown() override {
    DrmBackendVkmsDual::TearDown();
    if (saved_) {
      ::setenv("IVI_DRM_CURSOR", saved_->c_str(), 1);
    } else {
      ::unsetenv("IVI_DRM_CURSOR");
    }
  }

  // The bounding box of what is not @p background, {x0, y0, x1, y1}.
  static std::optional<std::array<uint32_t, 4>> Drawn(
      const drm::capture::Image& image,
      const uint32_t background) {
    std::optional<std::array<uint32_t, 4>> box;
    for (uint32_t y = 0; y < image.height(); ++y) {
      for (uint32_t x = 0; x < image.width(); ++x) {
        if (At(image, x, y) == background) {
          continue;
        }
        if (!box) {
          box = {x, y, x, y};
        }
        (*box)[0] = std::min((*box)[0], x);
        (*box)[2] = std::max((*box)[2], x);
        (*box)[3] = y;
      }
    }
    return box;
  }

 private:
  std::optional<std::string> saved_;
};

TEST_P(DrmBackendVkmsDualCursor, ItIsDrawnWhereThePointerIsAndGoesWithIt) {
  const homescreen::ViewInput input = backend_->InputForView(1);
  EXPECT_EQ(input.width, static_cast<int32_t>(render_w_));
  EXPECT_EQ(input.height, static_cast<int32_t>(render_h_));
  EXPECT_EQ(input.rotation, GetParam());
  EXPECT_EQ(input.cursor, nullptr);
  ASSERT_NE(input.gl_cursor, nullptr);

  PresentQuadrants(render_w_, render_h_, kBlue);
  EXPECT_FALSE(Drawn(CaptureSecondary(), kBlue)) << "shown before it moved";

  // The embedded arrow's tip is its top-left texel, so on the picture the
  // sprite is down and right of the pointer.
  constexpr uint32_t kX = 200;
  constexpr uint32_t kY = 120;
  input.gl_cursor->SetPosition(kX, kY);
  PresentQuadrants(render_w_, render_h_, kBlue);
  const drm::capture::Image image = CaptureSecondary("cursor");
  const auto box = Drawn(image, kBlue);
  ASSERT_TRUE(box);
  const uint32_t w = image.width();
  const uint32_t h = image.height();
  // The tip, and the side of it the sprite is on, per angle: written out as
  // TurnedQuadrants is.
  switch (GetParam()) {
    case 90:
      EXPECT_NEAR((*box)[0], kY, 2);
      EXPECT_NEAR((*box)[3], h - 1 - kX, 2);
      break;
    case 180:
      EXPECT_NEAR((*box)[2], w - 1 - kX, 2);
      EXPECT_NEAR((*box)[3], h - 1 - kY, 2);
      break;
    case 270:
      EXPECT_NEAR((*box)[2], w - 1 - kY, 2);
      EXPECT_NEAR((*box)[1], kX, 2);
      break;
    default:
      EXPECT_NEAR((*box)[0], kX, 2);
      EXPECT_NEAR((*box)[1], kY, 2);
      break;
  }
  EXPECT_LT((*box)[2] - (*box)[0], 64u);
  EXPECT_LT((*box)[3] - (*box)[1], 64u);

  input.gl_cursor->Hide();
  // A shape the application sets meanwhile does not bring it back.
  (void)input.shape_sink->SetShape("default");
  PresentQuadrants(render_w_, render_h_);
  ExpectQuadrants(CaptureSecondary());
  PresentQuadrants(render_w_, render_h_, kBlue);
  EXPECT_FALSE(Drawn(CaptureSecondary(), kBlue)) << "still shown once hidden";
}

INSTANTIATE_TEST_SUITE_P(Turns,
                         DrmBackendVkmsDualCursor,
                         ::testing::Values(0, 90, 180, 270));

#if BUILD_HUD
class DrmBackendVkmsDualHud : public DrmBackendVkmsDualCursor {
 protected:
  void SetUp() override {
    ::setenv("IVI_HUD", "1", 1);
    DrmBackendVkmsDualCursor::SetUp();
  }
  void TearDown() override {
    DrmBackendVkmsDualCursor::TearDown();
    ::unsetenv("IVI_HUD");
  }
};

// The picture's top-left corner, as the [view.hud] default puts it, wherever
// the rotation has that on the panel.
TEST_P(DrmBackendVkmsDualHud, ItIsDrawnInThePicturesCorner) {
  for (int i = 0; i < 3; ++i) {  // imgui sizes the window on its first frames
    PresentQuadrants(render_w_, render_h_, kBlue);
  }
  const drm::capture::Image image = CaptureSecondary("hud");
  const auto box = Drawn(image, kBlue);
  ASSERT_TRUE(box) << "no HUD";
  const uint32_t w = image.width();
  const uint32_t h = image.height();
  // Gaps to the two panel edges that meet in that corner, and how far it goes.
  const bool right = GetParam() == 180 || GetParam() == 270;
  const bool bottom = GetParam() == 90 || GetParam() == 180;
  EXPECT_NEAR(right ? w - 1 - (*box)[2] : (*box)[0], 12, 3);
  EXPECT_NEAR(bottom ? h - 1 - (*box)[3] : (*box)[1], 12, 3);
  EXPECT_LT((*box)[2] - (*box)[0], w * 3 / 4);
  EXPECT_LT((*box)[3] - (*box)[1], h * 3 / 4);
}

INSTANTIATE_TEST_SUITE_P(Turns,
                         DrmBackendVkmsDualHud,
                         ::testing::Values(0, 90, 180, 270));
#endif

// The frame after a mode change is scanned out at the new mode, on the
// secondary's own CRTC, still turned.
TEST_P(DrmBackendVkmsDual, AFrameAfterAModeChangeIsScannedOutAtIt) {
  PresentQuadrants(render_w_, render_h_);
  const auto other = OtherSecondaryMode();
  if (!other) {
    GTEST_SKIP() << card_.connectors[1] << " offers no other mode";
  }
  const auto spec = backend_->RequestAdditionalOutputMode(1, *other);
  ASSERT_TRUE(spec.has_value());
  PresentQuadrants(spec->width, spec->height);

  drmModeCrtc* crtc = drmModeGetCrtc(backend_->device().fd(),
                                     secondary_->OutputForTest().crtc_id());
  ASSERT_NE(crtc, nullptr);
  EXPECT_EQ(crtc->mode.hdisplay, other->hdisplay);
  EXPECT_EQ(crtc->mode.vdisplay, other->vdisplay);
  drmModeFreeCrtc(crtc);

  const drm::capture::Image image = CaptureSecondary("mode_changed");
  ASSERT_EQ(image.width(), other->hdisplay);
  ASSERT_EQ(image.height(), other->vdisplay);
  ExpectQuadrants(image);
}
#endif  // IHS_TEST_HAVE_CAPTURE

INSTANTIATE_TEST_SUITE_P(Angles,
                         DrmBackendVkmsDual,
                         ::testing::Values(0, 90, 180, 270),
                         [](const ::testing::TestParamInfo<int>& info) {
                           return "Rotate" + std::to_string(info.param);
                         });

#if BUILD_HUD && IHS_TEST_HAVE_CAPTURE
// A frame the planes could scan out as it is still shows the HUD.
TEST_F(DrmBackendVkmsScene, TheHudIsOnAFrameThePlanesCouldTake) {
  ::setenv("IVI_HUD", "1", 1);
  struct Unset {
    ~Unset() { ::unsetenv("IVI_HUD"); }
  } unset;

  FlutterBackingStoreConfig cfg{};
  cfg.struct_size = sizeof(FlutterBackingStoreConfig);
  cfg.size = FlutterSize{static_cast<double>(content_w_),
                         static_cast<double>(content_h_)};
  FlutterBackingStore bs{};
  ASSERT_TRUE(compositor_->CreateBackingStore(&cfg, &bs));
  ASSERT_TRUE(backend_->MakeCurrent());
  glBindFramebuffer(GL_FRAMEBUFFER, bs.open_gl.framebuffer.name);
  glClearColor(0.0F, 0.0F, 0.0F, 1.0F);
  glClear(GL_COLOR_BUFFER_BIT);
  glFinish();
  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  FlutterLayer layer{};
  layer.struct_size = sizeof(FlutterLayer);
  layer.type = kFlutterLayerContentTypeBackingStore;
  layer.backing_store = &bs;
  layer.size = cfg.size;
  const FlutterLayer* layers[] = {&layer};
  for (int i = 0; i < 3; ++i) {  // imgui sizes the window on its first frames
    ASSERT_TRUE(compositor_->PresentLayers(layers, 1));
  }
  const drm::capture::Image image = Snapshot("scene_hud");
  ASSERT_FALSE(image.empty());
  const auto drawn =
      std::count_if(image.pixels().begin(), image.pixels().end(),
                    [](const uint32_t p) { return (p & 0x00FFFFFFu) != 0; });
  EXPECT_GT(drawn, 1000) << "no HUD";
  compositor_->CollectBackingStore(&bs);
}
#endif

// Presents one full-screen backing store, and over it, if given, the platform
// view @p id.  Drawing takes @p draw.
bool PresentStore(DrmCompositor* compositor,
                  const uint32_t w,
                  const uint32_t h,
                  const FlutterPlatformViewIdentifier id = 0,
                  const std::chrono::milliseconds draw = {}) {
  FlutterBackingStoreConfig cfg{};
  cfg.struct_size = sizeof(FlutterBackingStoreConfig);
  cfg.size = FlutterSize{static_cast<double>(w), static_cast<double>(h)};
  FlutterBackingStore bs{};
  bs.struct_size = sizeof(FlutterBackingStore);
  if (!compositor->CreateBackingStore(&cfg, &bs)) {
    return false;
  }
  FlutterLayer store{};
  store.struct_size = sizeof(FlutterLayer);
  store.type = kFlutterLayerContentTypeBackingStore;
  store.backing_store = &bs;
  store.size = cfg.size;
  FlutterPlatformView pv{};
  pv.struct_size = sizeof(FlutterPlatformView);
  pv.identifier = id;
  FlutterLayer view{};
  view.struct_size = sizeof(FlutterLayer);
  view.type = kFlutterLayerContentTypePlatformView;
  view.platform_view = &pv;
  view.size = FlutterSize{64.0, 64.0};
  std::this_thread::sleep_for(draw);
  const FlutterLayer* layers[] = {&store, &view};
  const bool ok = compositor->PresentLayers(layers, id != 0 ? 2 : 1);
  compositor->CollectBackingStore(&bs);
  return ok;
}

// --drm-explicit-sync yes: fenced on a driver not known to honor it, as vkms.
class DrmBackendVkmsSceneExplicit : public DrmBackendVkmsScene {
 protected:
  void Configure(DrmConfig& cfg) override {
    DrmBackendVkmsScene::Configure(cfg);
    cfg.explicit_sync = drm_config::TriState::kYes;
  }
};

// A framed output fenced as the scene is.
class DrmBackendVkmsFramedStore : public DrmBackendVkmsFramed {
 protected:
  void Configure(DrmConfig& cfg) override {
    DrmBackendVkmsFramed::Configure(cfg);
    cfg.explicit_sync = drm_config::TriState::kYes;
  }

  // The rotation of the plane showing the content, which does not cover the
  // mode; 0 if none does.
  uint64_t ContentRotation() const {
    const int fd = backend_->device().fd();
    uint64_t found = 0;
    drmModePlaneRes* planes = drmModeGetPlaneResources(fd);
    for (uint32_t i = 0; planes != nullptr && i < planes->count_planes; ++i) {
      std::map<std::string, uint64_t> values;
      auto* props = drmModeObjectGetProperties(fd, planes->planes[i],
                                               DRM_MODE_OBJECT_PLANE);
      for (uint32_t p = 0; props != nullptr && p < props->count_props; ++p) {
        if (auto* prop = drmModeGetProperty(fd, props->props[p])) {
          values[prop->name] = props->prop_values[p];
          drmModeFreeProperty(prop);
        }
      }
      drmModeFreeObjectProperties(props);
      if (values["CRTC_ID"] == backend_->crtc_id() &&
          values["CRTC_W"] == content_w_) {
        found = values["rotation"];
      }
    }
    drmModeFreePlaneResources(planes);
    return found;
  }
};

// Flutter's content alone needs no composite: its buffer goes on the plane, and
// it is never handed one that is on screen or on its way there.
TEST_F(DrmBackendVkmsFramedStore, FlutterAloneIsShownFromItsOwnBuffer) {
  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
  }
  compositor_->WaitForLastFlip();
  EXPECT_EQ(compositor_->FramedDirectFramesForTest(), 10U);
  EXPECT_FALSE(compositor_->HasCompositionBuffersForTest());
  EXPECT_EQ(compositor_->SlotGateMissesForTest(), 0U);
  EXPECT_FALSE(backend_->FlipPendingForTest());
  EXPECT_EQ(ContentRotation(),
            static_cast<uint64_t>(DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_Y))
      << "Flutter draws the bottom row first";
  if (compositor_->HasNativeFenceForTest()) {
    EXPECT_EQ(compositor_->SceneFramesFencedForTest(), 9U);
    EXPECT_FALSE(compositor_->SceneFencePending());
  }
}

// A plane may refuse what it says it takes. That frame is composited, not lost,
// and so are the ones after it.
TEST_F(DrmBackendVkmsFramedStore, ARefusedBufferIsCompositedInstead) {
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
  }
  compositor_->RefuseFramedDirectForTest();
  ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_));
  compositor_->WaitForLastFlip();
  EXPECT_EQ(ContentRotation(), static_cast<uint64_t>(DRM_MODE_ROTATE_0));
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
  }
  compositor_->WaitForLastFlip();
  EXPECT_EQ(compositor_->FramedDirectFramesForTest(), 3U);
  EXPECT_EQ(compositor_->SlotGateMissesForTest(), 0U);
  EXPECT_FALSE(backend_->FlipPendingForTest());
}

// With a view over it the frame is composited, and goes back to the plane
// after.
TEST_F(DrmBackendVkmsFramedStore, AViewIsCompositedInBetween) {
  auto view = std::make_shared<FakePlatformView>(31);
  view->set_texture(tex_);
  compositor_->RegisterSurface(31, view);
  for (int i = 0; i < 12; ++i) {
    const bool with_view = i % 4 == 2;
    ASSERT_TRUE(
        PresentStore(compositor_, content_w_, content_h_, with_view ? 31 : 0))
        << i;
    compositor_->WaitForLastFlip();
    EXPECT_EQ(ContentRotation(),
              static_cast<uint64_t>(with_view ? DRM_MODE_ROTATE_0
                                              : DRM_MODE_ROTATE_0 |
                                                    DRM_MODE_REFLECT_Y))
        << i;
  }
  EXPECT_EQ(compositor_->FramedDirectFramesForTest(), 9U);
  EXPECT_TRUE(compositor_->HasCompositionBuffersForTest());
  EXPECT_EQ(compositor_->SlotGateMissesForTest(), 0U);
  compositor_->UnregisterSurface(31);
}

// On the plane path the display waits for the GPU, not the raster thread: each
// frame after the first (a blocking modeset) is committed with a fence, and
// its flip clears it.
TEST_F(DrmBackendVkmsSceneExplicit, AFrameIsCommittedWithAFence) {
  // The first present asks the driver what it has.
  ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_));
  if (!compositor_->HasNativeFenceForTest()) {
    GTEST_SKIP() << "no EGL_ANDROID_native_fence_sync here";
  }
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
  }
  compositor_->WaitForLastFlip();  // the last one may be queued
  EXPECT_EQ(compositor_->SceneFramesFencedForTest(), 5U);
  EXPECT_FALSE(compositor_->SceneFencePending())
      << "a frame was shown while its fence had yet to signal";
  EXPECT_FALSE(backend_->FlipPendingForTest());
}

// Frames ready before the one ahead of them is shown stay a refresh behind for
// as long as they come; quick ones leave a vblank out now and then to catch up.
TEST_F(DrmBackendVkmsSceneExplicit, QuickFramesThatStayBehindCatchUp) {
  ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_));
  if (!compositor_->HasNativeFenceForTest()) {
    GTEST_SKIP() << "no EGL_ANDROID_native_fence_sync here";
  }
  for (int i = 0; i < 60; ++i) {
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
  }
  compositor_->WaitForLastFlip();
  EXPECT_GE(compositor_->CaughtUpForTest(), 1U);
  EXPECT_LE(compositor_->CaughtUpForTest(), 2U);
  EXPECT_FALSE(compositor_->FencedFlipPending());
}

// Nor does a display kept up with leave any out.
TEST_F(DrmBackendVkmsSceneExplicit, FramesInStepLeaveNoVblankOut) {
  for (int i = 0; i < 60; ++i) {
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
    compositor_->WaitForLastFlip();
  }
  EXPECT_EQ(compositor_->CaughtUpForTest(), 0U);
}

// Flutter presents another of its buffers each time.  The planes were tested
// with the first; the ones after differ only in the picture.
TEST_F(DrmBackendVkmsScene, FramesAlikeAreTestedOnce) {
  FlutterBackingStoreConfig cfg{};
  cfg.struct_size = sizeof(FlutterBackingStoreConfig);
  cfg.size = FlutterSize{static_cast<double>(content_w_),
                         static_cast<double>(content_h_)};
  std::array<FlutterBackingStore, 2> stores{};
  for (auto& bs : stores) {
    bs.struct_size = sizeof(FlutterBackingStore);
    ASSERT_TRUE(compositor_->CreateBackingStore(&cfg, &bs));
  }
  ASSERT_NE(stores[0].user_data, stores[1].user_data);
  uint64_t tests = 0;
  for (size_t i = 0; i < 12; ++i) {
    FlutterLayer layer{};
    layer.struct_size = sizeof(FlutterLayer);
    layer.type = kFlutterLayerContentTypeBackingStore;
    layer.backing_store = &stores[i % 2];
    layer.size = cfg.size;
    const FlutterLayer* layers[] = {&layer};
    ASSERT_TRUE(compositor_->PresentLayers(layers, 1)) << i;
    if (i == 1) {
      tests = compositor_->SceneTestsForTest();
      EXPECT_GT(tests, 0U);
    }
  }
  compositor_->WaitForLastFlip();
  EXPECT_EQ(compositor_->SceneTestsForTest(), tests);
  EXPECT_FALSE(compositor_->fallback_latched());
  EXPECT_EQ(compositor_->SlotGateMissesForTest(), 0U);

  for (auto& bs : stores) {
    compositor_->CollectBackingStore(&bs);
  }
}

// An untested frame the display refuses is shown through GL.  That says nothing
// about the next, which is tested and goes on the plane again.
TEST_F(DrmBackendVkmsScene, ARefusedUntestedFrameDoesNotEndThePlanePath) {
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
  }
  const uint64_t tests = compositor_->SceneTestsForTest();
  compositor_->RefuseNextSceneCommitForTest();
  ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_));
  EXPECT_EQ(compositor_->SceneTestsForTest(), tests) << "it was tested";
  EXPECT_FALSE(compositor_->fallback_latched());
  // GL's own flip, which the scene does not wait for.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  ASSERT_FALSE(backend_->FlipPendingForTest());
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
  }
  compositor_->WaitForLastFlip();
  EXPECT_EQ(compositor_->SceneTestsForTest(), tests + 1);
  EXPECT_FALSE(compositor_->fallback_latched());
  EXPECT_FALSE(backend_->FlipPendingForTest());
}

// Nor is a frame taken for one like the last after a view was over it.
TEST_F(DrmBackendVkmsScene, AFrameAfterAViewIsTested) {
  GbmSolidBuffer buffer;
  ASSERT_TRUE(buffer.Create(backend_->device().fd(), 64, 64, 0xFF1E7A46u));
  auto view = std::make_shared<FakeDmabufPlatformView>(33, buffer, 0);
  compositor_->RegisterSurface(33, view);
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
  }
  const uint64_t tests = compositor_->SceneTestsForTest();
  view->Submit();
  ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_, 33));
  EXPECT_EQ(compositor_->SceneTestsForTest(), tests + 1);
  ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_));
  EXPECT_EQ(compositor_->SceneTestsForTest(), tests + 2);
  ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_));
  EXPECT_EQ(compositor_->SceneTestsForTest(), tests + 2);
  compositor_->UnregisterSurface(33);
}

// The repaint window has to leave room for the GPU's part of a fenced frame
// too, which is not over when the frame is committed.
TEST_F(DrmBackendVkmsSceneExplicit, AFencedFrameWithAViewIsTimed) {
  ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_));
  if (!compositor_->HasNativeFenceForTest()) {
    GTEST_SKIP() << "no EGL_ANDROID_native_fence_sync here";
  }
  GbmSolidBuffer buffer;
  ASSERT_TRUE(buffer.Create(backend_->device().fd(), 64, 64, 0xFF1E7A46u));
  auto view = std::make_shared<FakeDmabufPlatformView>(29, buffer, 0);
  compositor_->RegisterSurface(29, view);
  for (int i = 0; i < 6; ++i) {
    view->Submit();
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_, 29)) << i;
  }
  ASSERT_NE(view->planes().back(), 0U) << "not on a plane";
  EXPECT_GT(compositor_->SceneFramesFencedForTest(), 0U);
  EXPECT_GT(compositor_->CompositeNsForTest(), 0U);
  compositor_->UnregisterSurface(29);
}

// A frame done before the flip ahead of it is committed by the queue thread.
class DrmBackendVkmsFrameQueue : public DrmBackendVkmsSceneExplicit {
 protected:
  void SetUp() override {
    setenv("IVI_DRM_FRAME_QUEUE", "1", 1);
    DrmBackendVkmsSceneExplicit::SetUp();
    unsetenv("IVI_DRM_FRAME_QUEUE");
  }
  // Presents @p n frames of one store each, back to back.
  void Present(const int n) {
    for (int i = 0; i < n; ++i) {
      ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
    }
  }
  // The first frame's modeset, and the driver asked what it has.
  void Start() {
    ASSERT_NO_FATAL_FAILURE(Present(2));
    if (!compositor_->HasNativeFenceForTest()) {
      GTEST_SKIP() << "no EGL_ANDROID_native_fence_sync here";
    }
  }
};

TEST_F(DrmBackendVkmsFrameQueue, AFrameAheadOfItsFlipIsQueued) {
  Start();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  ASSERT_NO_FATAL_FAILURE(Present(20));
  compositor_->WaitForLastFlip();
  EXPECT_GT(compositor_->FramesQueuedForTest(), 10U);
  EXPECT_FALSE(compositor_->FrameQueued());
  EXPECT_FALSE(backend_->FlipPendingForTest());
  EXPECT_FALSE(compositor_->SceneFencePending());
  EXPECT_EQ(compositor_->SlotGateMissesForTest(), 0U)
      << "Flutter was given a buffer still queued or on screen";
}

// The fourth buffer goes once the queue is found to be no help, and not while a
// frame in it is queued or on screen.
TEST_F(DrmBackendVkmsFrameQueue, ARefusedQueueGivesItsBufferBack) {
  Start();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  ASSERT_NO_FATAL_FAILURE(Present(20));
  ASSERT_EQ(compositor_->MostStoreBuffersForTest(), 4U);
  compositor_->RefuseQueueForTest();
  ASSERT_NO_FATAL_FAILURE(Present(10));
  compositor_->WaitForLastFlip();
  EXPECT_EQ(compositor_->MostStoreBuffersForTest(), 3U);
  EXPECT_EQ(compositor_->SlotGateMissesForTest(), 0U);
}

// Flutter's own content goes to a plane as it is.
TEST_F(DrmBackendVkmsSceneExplicit, PlainFramesNeedNoCompositionBuffers) {
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
  }
  EXPECT_FALSE(compositor_->HasCompositionBuffersForTest());
}

// Whether the request held for the next vblank is answered as the frame after
// one that took @p draw begins.
class DrmBackendVkmsEarlyStart : public DrmBackendVkmsFrameQueue {
 protected:
  bool AnsweredAfterADrawOf(const std::chrono::milliseconds draw,
                            const FlutterPlatformViewIdentifier id = 0) {
    FLUTTER_API_SYMBOL(FlutterEngine) no_engine = nullptr;
    TaskRunner runner("early-start-test", no_engine);
    ivi::IVsyncProvider& vsync = backend_->VsyncForTest();
    vsync.SetEngine(nullptr, &runner);
    EXPECT_TRUE(PresentStore(compositor_, content_w_, content_h_, id, draw));
    compositor_->WaitForLastFlip();
    // The first goes out at once, the second is held for the vblank.
    vsync.SubmitBaton(nullptr, 0x6161);
    vsync.SubmitBaton(nullptr, 0x6262);
    const uint64_t before = compositor_->EarlyStartsForTest();
    EXPECT_TRUE(PresentStore(compositor_, content_w_, content_h_));
    compositor_->WaitForLastFlip();
    vsync.SetEngine(nullptr, nullptr);
    return compositor_->EarlyStartsForTest() > before;
  }
};

TEST_F(DrmBackendVkmsEarlyStart, AfterAFrameSlowToDraw) {
  Start();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  // On a busy machine the vblank can come before the next frame begins, and
  // answers the request first. Nothing but an early start counts as one, so one
  // is enough.
  bool answered = false;
  for (int i = 0; i < 20 && !answered && !HasFailure(); ++i) {
    answered = AnsweredAfterADrawOf(std::chrono::milliseconds(40));
  }
  EXPECT_TRUE(answered);
}

// A display that is kept up with keeps its pace.
TEST_F(DrmBackendVkmsEarlyStart, NotAfterAQuickOne) {
  Start();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  EXPECT_FALSE(AnsweredAfterADrawOf(std::chrono::milliseconds(0)));
}

// With nothing in flight a frame goes straight out.
TEST_F(DrmBackendVkmsFrameQueue, AFrameWithNoFlipAheadIsNotQueued) {
  Start();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  compositor_->WaitForLastFlip();
  const uint64_t before = compositor_->FramesQueuedForTest();
  for (int i = 0; i < 5; ++i) {
    ASSERT_NO_FATAL_FAILURE(Present(1));
    compositor_->WaitForLastFlip();
  }
  EXPECT_EQ(compositor_->FramesQueuedForTest(), before);
}

TEST_F(DrmBackendVkmsFrameQueue, AFrameWithAViewIsNotQueued) {
  Start();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  ASSERT_NO_FATAL_FAILURE(Present(4));
  GbmSolidBuffer buffer;
  ASSERT_TRUE(buffer.Create(backend_->device().fd(), 64, 64, 0xFF1E7A46u));
  auto view = std::make_shared<FakeDmabufPlatformView>(31, buffer, 0);
  compositor_->RegisterSurface(31, view);
  compositor_->WaitForLastFlip();
  const uint64_t before = compositor_->FramesQueuedForTest();
  for (int i = 0; i < 5; ++i) {
    view->Submit();
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_, 31)) << i;
  }
  EXPECT_NE(view->planes().back(), 0U) << "not on a plane";
  compositor_->WaitForLastFlip();
  EXPECT_EQ(compositor_->FramesQueuedForTest(), before);
  // And back, once the view is gone.
  compositor_->UnregisterSurface(31);
  ASSERT_NO_FATAL_FAILURE(Present(8));
  compositor_->WaitForLastFlip();
  EXPECT_GT(compositor_->FramesQueuedForTest(), before);
}

TEST_F(DrmBackendVkmsFrameQueue, AfterARefusalTheNextFrameIsPresentedInFull) {
  Start();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  ASSERT_NO_FATAL_FAILURE(Present(4));
  compositor_->WaitForLastFlip();
  const uint64_t before = compositor_->FramesQueuedForTest();
  compositor_->RefuseNextQueuedFrameForTest();
  ASSERT_NO_FATAL_FAILURE(Present(2));  // one to flip, one queued and refused
  compositor_->WaitForLastFlip();
  EXPECT_EQ(compositor_->FramesQueuedForTest(), before);
  ASSERT_NO_FATAL_FAILURE(Present(8));
  compositor_->WaitForLastFlip();
  EXPECT_GT(compositor_->FramesQueuedForTest(), before);
  EXPECT_EQ(compositor_->SlotGateMissesForTest(), 0U)
      << "the refused frame's buffer was not given back";
}

TEST_F(DrmBackendVkmsFrameQueue, APauseDropsTheQueuedFrame) {
  Start();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  for (int round = 0; round < 5; ++round) {
    ASSERT_NO_FATAL_FAILURE(Present(3));
    compositor_->SetPaused(true);
    ASSERT_NO_FATAL_FAILURE(Present(1));
    EXPECT_FALSE(compositor_->FrameQueued());
    // vkms still has master, so the flip in flight lands; on a real switch it
    // is gone by the resume.
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    compositor_->OnResume();
  }
  ASSERT_NO_FATAL_FAILURE(Present(6));
  compositor_->WaitForLastFlip();
  EXPECT_FALSE(backend_->FlipPendingForTest());
  EXPECT_EQ(compositor_->SlotGateMissesForTest(), 0U);
}

// The fixture tears the compositor down with a frame still queued.
TEST_F(DrmBackendVkmsFrameQueue, ATeardownWaitsForTheQueuedFrame) {
  Start();
  if (IsSkipped() || HasFatalFailure()) {
    return;
  }
  ASSERT_NO_FATAL_FAILURE(Present(5));
}

TEST_F(DrmBackendVkmsSceneExplicit, NoFrameIsQueuedUnlessAskedFor) {
  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
  }
  compositor_->WaitForLastFlip();
  EXPECT_EQ(compositor_->FramesQueuedForTest(), 0U);
}

// Left to itself, only a driver known to honor the fence is given one.
TEST_F(DrmBackendVkmsScene, AnUncheckedDriverIsNotFenced) {
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
  }
  EXPECT_EQ(compositor_->SceneFramesFencedForTest(), 0U);
}

// A CRTC with several primaries: the scene may have lit any of them, so all but
// the one the frame goes on are turned off.
TEST(PlaneHandBack, TheFirstFreePrimaryShowsTheFrameAndTheRestGoOff) {
  using drm::planes::DRMPlaneType;
  std::vector<drm::planes::PlaneCapabilities> planes(6);
  const std::array<std::pair<uint32_t, DRMPlaneType>, 6> kPlanes = {{
      {97, DRMPlaneType::PRIMARY},
      {100, DRMPlaneType::PRIMARY},
      {112, DRMPlaneType::PRIMARY},
      {115, DRMPlaneType::OVERLAY},
      {118, DRMPlaneType::OVERLAY},
      {130, DRMPlaneType::CURSOR},
  }};
  std::vector<const drm::planes::PlaneCapabilities*> view;
  for (size_t i = 0; i < planes.size(); ++i) {
    planes[i].id = kPlanes[i].first;
    planes[i].type = kPlanes[i].second;
    view.push_back(&planes[i]);
  }
  const auto all = homescreen::PlanesToHandBack(view, {});
  EXPECT_EQ(all.primary, 97U);
  EXPECT_EQ(all.off, (std::vector<uint32_t>{100, 112, 115, 118}));

  // Another output on the card shows its picture on 97 and 118.
  const auto shared = homescreen::PlanesToHandBack(view, {97, 118});
  EXPECT_EQ(shared.primary, 100U);
  EXPECT_EQ(shared.off, (std::vector<uint32_t>{112, 115}));

  EXPECT_EQ(homescreen::PlanesToHandBack({}, {}).primary, 0U);
}

TEST(DriverProbe, FencesTheSceneOnlyOnCheckedDrivers) {
  using homescreen::driver_probe::FencesSceneByDefault;
  EXPECT_TRUE(FencesSceneByDefault("vc4"));
  EXPECT_TRUE(FencesSceneByDefault("msm_drm"));
  for (const char* other : {"", "msm", "vkms", "nvidia-drm", "amdgpu", "i915",
                            "rockchip", "imx-drm", "vc4x"}) {
    EXPECT_FALSE(FencesSceneByDefault(other)) << other;
  }
}

// --drm-explicit-sync no keeps the wait on the raster thread.
class DrmBackendVkmsSceneImplicit : public DrmBackendVkmsScene {
 protected:
  void Configure(DrmConfig& cfg) override {
    DrmBackendVkmsScene::Configure(cfg);
    cfg.explicit_sync = drm_config::TriState::kNo;
  }
};

TEST_F(DrmBackendVkmsSceneImplicit, NoFrameIsCommittedWithAFence) {
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(PresentStore(compositor_, content_w_, content_h_)) << i;
  }
  EXPECT_EQ(compositor_->SceneFramesFencedForTest(), 0U);
}

// The zero-copy path end to end: a producer's own dma-buf lands on a KMS plane
// and its pixels reach the display without the compositor drawing anything.
//
// This is the path the other fixtures cannot reach. A texture-only surface is
// invisible to it -- GetDmabuf defaults to kNotScanoutCapable, so the scene
// path routes the whole frame to GL and the view is never placed at all, which
// is exactly what happened when overlay planes first appeared on this host.
TEST_F(DrmBackendVkmsScene, AProducersBufferScansOutOnItsOwnPlane) {
  GbmSolidBuffer buffer;
  ASSERT_TRUE(buffer.Create(backend_->device().fd(), content_w_, content_h_,
                            0xFF1E7A46u))
      << "could not allocate a scanout dma-buf on the card";

  auto view = std::make_shared<FakeDmabufPlatformView>(21, buffer, 0);
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(21, view);

  ASSERT_TRUE(PresentPlatformView(21));
  EXPECT_EQ(view->delivered(), 1) << "the scene path never pulled the frame";

  const std::vector<uint32_t> planes = view->planes();
  ASSERT_FALSE(planes.empty())
      << "the view was never told which plane it is on";
  EXPECT_NE(planes.back(), 0u)
      << "reported off any plane, so it was GL-composited rather than scanned "
         "out -- the zero-copy path did not run";

#if IHS_TEST_HAVE_CAPTURE
  // The producer's buffer is what the display is showing. Only available with
  // blend2d; the plane assertions above run either way.
  ExpectCenterColor("scene_platform_view", 0x001E7A46u);
#endif

  compositor_->UnregisterSurface(21);
}

// The scanout release, which is the mechanism the GL paths lack and had to
// emulate. A second buffer displaces the first; once the flip that sampled it
// has completed, the first slot comes back to the producer.
TEST_F(DrmBackendVkmsScene, TheDisplacedSlotComesBackToTheProducer) {
  GbmSolidBuffer first;
  GbmSolidBuffer second;
  ASSERT_TRUE(first.Create(backend_->device().fd(), content_w_, content_h_,
                           0xFF1E7A46u));
  ASSERT_TRUE(second.Create(backend_->device().fd(), content_w_, content_h_,
                            0xFF7A1E46u));

  // Slot 0 first, deliberately: 0 is a ring slot like any other, and it is the
  // value that was mistaken for "no id" on the GL side.
  auto view = std::make_shared<FakeDmabufPlatformView>(23, first, 0);
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(23, view);

  ASSERT_TRUE(PresentPlatformView(23));
  EXPECT_TRUE(view->released().empty())
      << "released while it was the frame on the plane";

  view->Submit(&second, 1);
  ASSERT_TRUE(PumpUntil(23, [&] { return !view->released().empty(); }))
      << "slot 0 never came back";

  const std::vector<uint32_t> released = view->released();
  EXPECT_EQ(released.front(), 0u)
      << "buffer id 0 is ring slot 0, not a sentinel for 'no id'";
  EXPECT_EQ(view->delivered(), 2)
      << "GetDmabuf is deliver-once; a present with no new frame must not "
         "pull the same buffer again";

#if IHS_TEST_HAVE_CAPTURE
  // And the newer buffer is what is on screen.
  ExpectCenterColor("scene_second_buffer", 0x007A1E46u);
#endif

  compositor_->UnregisterSurface(23);
}

// More layers than the CRTC has planes: the frame is composited without the
// plane path taking a frame from the producer or importing anything, and the
// view is told it is on no plane.
TEST_F(DrmBackendVkmsScene, MoreLayersThanPlanesSkipsThePlanePath) {
  GbmSolidBuffer buffer;
  ASSERT_TRUE(buffer.Create(backend_->device().fd(), content_w_, content_h_,
                            0xFF1E7A46u));
  auto view = std::make_shared<FakeDmabufPlatformView>(25, buffer, 0);
  view->set_layer_count(64);  // more than any vkms has planes
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(25, view);

  ASSERT_TRUE(PresentPlatformView(25));
  ASSERT_TRUE(PresentPlatformView(25));

  EXPECT_EQ(view->polls(), 0)
      << "the plane path asked for a frame it could never place";
  const std::vector<uint32_t> planes = view->planes();
  ASSERT_FALSE(planes.empty());
  EXPECT_EQ(planes.back(), 0U) << "composited, so on no plane";

  // Back within the budget, the plane path is used again.
  view->set_layer_count(1);
  ASSERT_TRUE(PresentPlatformView(25));
  EXPECT_GT(view->polls(), 0);
  EXPECT_NE(view->planes().back(), 0U);

  compositor_->UnregisterSurface(25);
}

// A frame on a plane when GL takes the CRTC back is released, though the scene
// that holds it does not commit again. Its view stays, but every frame after
// needs more planes than the CRTC has.
TEST_F(DrmBackendVkmsScene, AFrameOnAPlaneIsReleasedWhenGlTakesTheCrtc) {
  GbmSolidBuffer first;
  GbmSolidBuffer second;
  ASSERT_TRUE(first.Create(backend_->device().fd(), content_w_, content_h_,
                           0xFF1E7A46u));
  ASSERT_TRUE(second.Create(backend_->device().fd(), content_w_, content_h_,
                            0xFF7A1E46u));
  auto view = std::make_shared<FakeDmabufPlatformView>(28, first, 0);
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(28, view);

  ASSERT_TRUE(PresentPlatformView(28));
  ASSERT_NE(view->planes().back(), 0U) << "the first frame is on no plane";
  ASSERT_TRUE(view->released().empty());

  view->set_layer_count(64);  // more than any vkms has planes
  view->Submit(&second, 1);
  EXPECT_TRUE(PumpUntil(28, [&] {
    const auto r = view->released();
    return std::find(r.begin(), r.end(), 0U) != r.end();
  })) << "the frame the scene held was never released";

  // Its next frame that fits goes back on a plane.
  view->set_layer_count(1);
  view->Submit(&first, 0);
  EXPECT_TRUE(PumpUntil(28, [&] { return view->planes().back() != 0U; }))
      << "the plane path never took the view back";

  compositor_->UnregisterSurface(28);
}

// The same when the view leaves: no later frame fits the planes, so the scene
// never commits again to retire the view's layer.
TEST_F(DrmBackendVkmsScene, AFrameOnAPlaneIsReleasedWhenItsViewLeavesForGl) {
  GbmSolidBuffer first;
  GbmSolidBuffer other;
  ASSERT_TRUE(first.Create(backend_->device().fd(), content_w_, content_h_,
                           0xFF1E7A46u));
  ASSERT_TRUE(other.Create(backend_->device().fd(), content_w_, content_h_,
                           0xFF7A1E46u));
  auto leaving = std::make_shared<FakeDmabufPlatformView>(29, first, 0);
  auto staying = std::make_shared<FakeDmabufPlatformView>(30, other, 0);
  staying->set_layer_count(64);
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(29, leaving);
  compositor_->RegisterSurface(30, staying);

  ASSERT_TRUE(PresentPlatformView(29));
  ASSERT_NE(leaving->planes().back(), 0U) << "the frame is on no plane";
  ASSERT_TRUE(leaving->released().empty());

  EXPECT_TRUE(PumpUntil(30, [&] { return !leaving->released().empty(); }))
      << "the frame of the view that left was never released";

  compositor_->UnregisterSurface(30);
  compositor_->UnregisterSurface(29);
}

// A frame the allocator turns down is not asked about again on every present:
// the same shape goes straight to composition until the retry interval, so a
// producer's new frames stop being imported only to be refused.
TEST_F(DrmBackendVkmsScene, ARejectedFrameShapeIsNotRetriedEveryPresent) {
  // A buffer a quarter the size of its layer: placing it needs a scaling
  // plane, and vkms has none.
  GbmSolidBuffer buffer;
  ASSERT_TRUE(buffer.Create(backend_->device().fd(), 32, 32, 0xFF1E7A46u));
  auto view = std::make_shared<FakeDmabufPlatformView>(27, buffer, 0);
  layer_w_ = 64;
  layer_h_ = 64;
  compositor_->RegisterSurface(27, view);

  ASSERT_TRUE(PresentPlatformView(27));
  const int first = view->polls();
  ASSERT_GT(first, 0) << "the plane path never looked at the view";
  ASSERT_EQ(view->planes().back(), 0U)
      << "vkms placed a scaled layer; this case needs a plane that cannot";

  for (int i = 0; i < 5; ++i) {
    view->Submit();
    ASSERT_TRUE(PresentPlatformView(27));
  }
  EXPECT_EQ(view->polls(), first)
      << "a frame shape the allocator just refused was offered to it again";

  // A frame of another shape is tried at once.
  layer_w_ = 32;
  layer_h_ = 32;
  view->Submit();
  ASSERT_TRUE(PresentPlatformView(27));
  EXPECT_GT(view->polls(), first);
  EXPECT_NE(view->planes().back(), 0U) << "an unscaled layer fits a plane";

  compositor_->UnregisterSurface(27);
}

// #332. GetDmabuf hands a frame over; that is not the same as the frame being
// taken. These three pin the difference down.

// The happy path: a frame that reaches a source is acked exactly once, and is
// not also released -- the two answers are exclusive.
TEST_F(DrmBackendVkmsScene, ATakenFrameIsAckedAndNotReleased) {
  GbmSolidBuffer buffer;
  ASSERT_TRUE(buffer.Create(backend_->device().fd(), content_w_, content_h_,
                            0xFF1E7A46u));

  auto view = std::make_shared<FakeDmabufPlatformView>(31, buffer, 7);
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(31, view);

  ASSERT_TRUE(PresentPlatformView(31));

  EXPECT_EQ(view->acked(), std::vector<uint32_t>{7u})
      << "a frame the scene took was never acked, so the view host cannot "
         "tell it apart from one that failed to import";
  EXPECT_TRUE(view->released().empty())
      << "acked and released: the slot is accounted for twice";

  compositor_->UnregisterSurface(31);
}

// The failure path: an import that fails after the hand-off must not ack. The
// frame is instead given back, which is what tells the producer its slot is
// free again.
TEST_F(DrmBackendVkmsScene, AFrameThatFailedToImportIsNotAcked) {
  GbmSolidBuffer buffer;
  ASSERT_TRUE(buffer.Create(backend_->device().fd(), content_w_, content_h_,
                            0xFF1E7A46u));

  auto view = std::make_shared<FakeDmabufPlatformView>(32, buffer, 5);
  view->set_offers_unimportable_frame(true);
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(32, view);

  ASSERT_TRUE(PresentPlatformView(32));

  EXPECT_TRUE(view->acked().empty())
      << "acked a frame that never reached a source; the producer would wait "
         "for a release that cannot come";
  EXPECT_FALSE(view->released().empty())
      << "neither acked nor released, so the ring slot is held forever";

  compositor_->UnregisterSurface(32);
}

// And the visible half. After that failed import the view has content but no
// new frame, and the present that follows must still composite it. Dropping it
// there is what blanked a static producer: it never submits again, so
// GetDmabuf never returns another frame and the view never comes back.
TEST_F(DrmBackendVkmsScene, AnIdleViewWithContentIsStillComposited) {
  GbmSolidBuffer buffer;
  ASSERT_TRUE(buffer.Create(backend_->device().fd(), content_w_, content_h_,
                            0xFF1E7A46u));

  auto view = std::make_shared<FakeDmabufPlatformView>(33, buffer, 3);
  view->set_offers_unimportable_frame(true);
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(33, view);

  ASSERT_TRUE(PresentPlatformView(33));
  const int after_first = view->presents();
  ASSERT_GT(after_first, 0) << "the view was never presented at all";

  // No new frame from here on -- a static producer.
  ASSERT_TRUE(PresentPlatformView(33));

  EXPECT_GT(view->presents(), after_first)
      << "the view stopped being composited once its frame was consumed, so a "
         "static producer blanks";

  compositor_->UnregisterSurface(33);
}

// The idle view above is composited from the frame it already has, not from
// one that lands while that present waits out the flip: that frame belongs to
// the present it nudged, which can put it on a plane. Taking it instead left
// that present nothing new either, and a client on a Pi 5 composited on every
// present at 40 fps, none of them on a plane.
TEST_F(DrmBackendVkmsScene, AnIdleViewIsCompositedFromTheFrameItHas) {
  GbmSolidBuffer buffer;
  ASSERT_TRUE(buffer.Create(backend_->device().fd(), content_w_, content_h_,
                            0xFF1E7A46u));

  auto view = std::make_shared<FakeDmabufPlatformView>(34, buffer, 3);
  view->set_offers_unimportable_frame(true);
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(34, view);

  ASSERT_TRUE(PresentPlatformView(34));
  EXPECT_EQ(view->held_presents(), 0)
      << "a present with a new frame held the view to its old one";

  // No new frame: composited, held to what it has.
  ASSERT_TRUE(PresentPlatformView(34));
  EXPECT_EQ(view->held_presents(), 1);
  EXPECT_FALSE(view->gl_held()) << "the hold outlived its present";

  compositor_->UnregisterSurface(34);
}

// The release fence (#513). Same displacement as the case above, but the
// producer also gets the OUT_FENCE of the commit that displaced its buffer --
// the precise "off the plane" edge, where the deferred eventfd only
// approximates it by holding the release until WaitForPendingFlip says the flip
// landed.
//
// drm-cxx already requested and imported this fence: ExternalDmaBufPool opts in
// via wants_release_fence(), so LayerScene attaches OUT_FENCE_PTR on every real
// commit with such a source and stamps the result per buffer. The shell was
// taking the key from on_release and dropping the fence on the floor.
TEST_F(DrmBackendVkmsScene, ADisplacedSlotComesBackWithItsReleaseFence) {
  GbmSolidBuffer first;
  GbmSolidBuffer second;
  ASSERT_TRUE(first.Create(backend_->device().fd(), content_w_, content_h_,
                           0xFF1E7A46u));
  ASSERT_TRUE(second.Create(backend_->device().fd(), content_w_, content_h_,
                            0xFF7A1E46u));

  auto view = std::make_shared<FakeDmabufPlatformView>(25, first, 0);
  layer_w_ = content_w_;
  layer_h_ = content_h_;
  compositor_->RegisterSurface(25, view);

  ASSERT_TRUE(PresentPlatformView(25));
  EXPECT_EQ(view->release_fences(), 0)
      << "a fence before anything was displaced";

  view->Submit(&second, 1);
  ASSERT_TRUE(PumpUntil(25, [&] { return !view->released().empty(); }))
      << "slot 0 never came back";

  if (view->release_fences() == 0) {
    GTEST_SKIP() << "no release fence published; this CRTC has no "
                    "OUT_FENCE_PTR, so the eventfd edge is the only signal";
  }

  // Published with the release, not instead of it: a producer that cannot wait
  // on a sync_file still has the eventfd, so both must arrive.
  EXPECT_EQ(view->released().front(), 0u) << "the eventfd release still fires";
  EXPECT_TRUE(view->ReleaseFenceSignals(1000))
      << "the fence handed back never signaled, so a producer waiting on it "
         "would stall rather than reuse the slot";

  compositor_->UnregisterSurface(25);
}

// ─── Explicit-sync acquire (#513) ────────────────────────────────────────
//
// EglDmabufImporter::WaitAcquireFence is what lets an EGL backend advertise
// IhsPvCapabilities::explicit_sync: instead of the raster thread blocking in
// poll() on the producer's sync_file, the fence is handed to the GL driver and
// the GPU waits.
//
// These drive the importer directly. The call site is IhsPluginView::
// GetGlTextureName, which lives in an anonymous namespace in the view host and
// cannot be constructed from a test -- the FakePlatformView above implements
// GetGlTextureName itself, so presenting it never reaches the real wait. What
// is coverable, and what is worth covering, is the fd-ownership contract:
// eglCreateSyncKHR takes the fd on success and leaves it on failure, and the
// caller closes it only in the second case. Get that backwards and the GL path
// either double-closes or leaks one fd per frame.
class EglAcquireFence : public DrmBackendVkmsBase {
 protected:
  void Configure(DrmConfig& cfg) override {
    cfg.compositor = drm_config::Compositor::kGl;
    content_w_ = card_.mode_w;
    content_h_ = card_.mode_h;
  }

  // Mint a real sync_file by fencing GL work on the backend's own context,
  // which is the same shape a producer's acquire fence has.
  [[nodiscard]] int MintFence() {
    auto create = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
        eglGetProcAddress("eglCreateSyncKHR"));
    auto destroy = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
        eglGetProcAddress("eglDestroySyncKHR"));
    auto dup_fd = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
        eglGetProcAddress("eglDupNativeFenceFDANDROID"));
    if (create == nullptr || destroy == nullptr || dup_fd == nullptr) {
      return -1;
    }
    const EGLDisplay dpy = backend_->egl_display();
    glClear(GL_COLOR_BUFFER_BIT);
    EGLSyncKHR s = create(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
    if (s == EGL_NO_SYNC_KHR) {
      return -1;
    }
    glFlush();
    const int fd = dup_fd(dpy, s);
    destroy(dpy, s);
    return fd;
  }

  static bool FdOpen(int fd) {
    return fcntl(fd, F_GETFD) != -1 || errno != EBADF;
  }
};

// On success EGL owns the fence: the caller must not close it, and after the
// sync is destroyed the fd is gone. This is the branch the GL path takes on any
// driver with native fence sync, so a leak here is a leak every frame.
TEST_F(EglAcquireFence, ASuccessfulWaitConsumesTheProducersFence) {
  ASSERT_TRUE(backend_->MakeCurrent());
  EglDmabufImporter importer;
  ASSERT_TRUE(importer.Init(backend_->egl_display()));
  if (!importer.has_native_fence_sync()) {
    GTEST_SKIP() << "display has no EGL_ANDROID_native_fence_sync; the GL path "
                    "falls back to the CPU wait here";
  }

  const int fence = MintFence();
  ASSERT_GE(fence, 0) << "could not mint a sync_file to stand in for the "
                         "producer's acquire fence";
  ASSERT_TRUE(FdOpen(fence));

  EXPECT_TRUE(importer.WaitAcquireFence(fence));
  EXPECT_FALSE(FdOpen(fence))
      << "EGL took ownership of the fence, so it must be closed -- the caller "
         "skipping its close() depends on exactly this";
}

// The importer reports the capability separately from ready(): a display that
// imports dma-bufs but cannot wait on a sync_file still imports, and is what
// leaves IhsPvCapabilities::explicit_sync at 0.
TEST_F(EglAcquireFence, ImportStaysAvailableIndependentOfFenceSync) {
  ASSERT_TRUE(backend_->MakeCurrent());
  EglDmabufImporter importer;
  ASSERT_TRUE(importer.Init(backend_->egl_display()));
  EXPECT_TRUE(importer.ready())
      << "dma-buf import is what Init's return value is about";
}

// A negative fd is the implicit-sync submit -- the producer stalled
// synchronously and handed over no fence. Nothing to wait on, and nothing to
// close, so the caller must not be told the fd was consumed.
TEST_F(EglAcquireFence, NoFenceIsNotConsumed) {
  ASSERT_TRUE(backend_->MakeCurrent());
  EglDmabufImporter importer;
  ASSERT_TRUE(importer.Init(backend_->egl_display()));
  EXPECT_FALSE(importer.WaitAcquireFence(-1));
}

// ─── The real ihs_pv host path (#602) ────────────────────────────────────
//
// Everything above drives ICompositorSurface directly, so it exercises the
// compositor and never HostSubmit. That is how #593 -- one leaked sync_file per
// explicit-sync submit -- reached a release: it lives in HostSubmit, and
// InstallPlatformViewHost is called from flutter_desktop.cc and nowhere else.
//
// The host needs less of an engine than it looks. BackendOf walks
// state->view_controller->view->GetBackend(), and InstallPlatformViewHost wants
// a non-null platform_view_registry; nothing on the install path touches
// flutter_engine. So a hand-built state over a FlutterView is enough, and
// FlutterView's constructor builds the backend itself (Backend::Create) --
// which is why this fixture does not extend DrmBackendVkmsBase: that one
// creates its own DrmBackend, and two cannot hold DRM master on one card.
//
// Initialize() is deliberately not called. It wants a live engine; the
// constructor alone is what stands the backend up.
class PvHostVkms : public ::testing::Test {
 protected:
  void SetUp() override {
    card_ = FindVkms();
    if (!card_.ok()) {
      GTEST_SKIP() << "no connected vkms card (sudo modprobe vkms)";
    }
    display_ = std::make_shared<DrmDisplay>(0, 0, 0.0, card_.path,
                                            /*no_seat=*/true);
    if (display_->SharedDevice() == nullptr) {
      GTEST_SKIP() << "no DRM master on " << card_.path;
    }

    // Production populates the registry on the way into App; nothing does in a
    // test, and an empty registry resolves to key='' rather than failing
    // loudly at the point of the mistake. Idempotent, so re-running per case is
    // fine.
    RegisterCompiledBackends(backend::BackendRegistry::Instance());

    Configuration::Config cfg{};
    cfg.view.backend = "drm-kms-egl";
    cfg.view.drm_device = card_.path;
    cfg.view.width = card_.mode_w;
    cfg.view.height = card_.mode_h;
    cfg.view.drm_no_seat = true;
    Tune(cfg);

    view_ = std::make_unique<FlutterView>(cfg, 0, "pv-host-test", display_);
    ASSERT_NE(view_->GetBackend(), nullptr)
        << "FlutterView built no backend for drm-kms-egl on " << card_.path;

    controller_.view = view_.get();
    state_.view_controller = &controller_;
    state_.platform_view_registry =
        std::make_unique<PlatformViewRegistry>(&state_);

    InstallPlatformViewHost(&state_);
    installed_ = true;
  }

  void TearDown() override {
    // The host is process-global. Leaving it installed would point a later case
    // at a destroyed engine state.
    if (installed_) {
      ihs_pv_unregister_factory(kViewType);
      ihs_pv_set_host(nullptr);
      installed_ = false;
    }
    state_.platform_view_registry.reset();
    view_.reset();
    display_.reset();
  }

  // A subclass's say in the configuration, before the backend is built.
  virtual void Tune(Configuration::Config& /*cfg*/) {}

  static constexpr const char* kViewType = "views/fd-audit";

  VkmsCard card_;
  std::shared_ptr<DrmDisplay> display_;
  std::unique_ptr<FlutterView> view_;
  FlutterDesktopViewControllerState controller_{};
  FlutterDesktopEngineState state_{};
  bool installed_{false};
};

// The producer the factory hands back: it keeps the IhsPlatformView so the case
// can submit against it, and counts the callbacks the registry drives.
struct FakeProducer {
  IhsPlatformView* view{nullptr};
  // Atomic: presented reads it from the display thread.
  std::atomic<int> disposed{0};
  // Reports that arrived once dispose had started.
  std::atomic<int> late_reports{0};

  // IhsPvCallbacks::presented, which arrives on the display thread.
  struct Presented {
    uint64_t seq;
    uint64_t ust_ns;
    uint32_t refresh_ns;
    uint64_t msc;
    uint32_t flags;
  };
  std::mutex mu;
  std::vector<Presented> presented;

  // IhsPvCallbacks::scanout_hint, also on the display thread.
  struct ScanoutHint {
    uint32_t layer_id;
    uint64_t dev;
    std::vector<IhsFormatModifier> formats;
  };
  std::vector<ScanoutHint> hints;

  std::vector<ScanoutHint> TakeHints() {
    const std::lock_guard<std::mutex> lock(mu);
    std::vector<ScanoutHint> out;
    out.swap(hints);
    return out;
  }

  std::vector<Presented> TakePresented() {
    const std::lock_guard<std::mutex> lock(mu);
    std::vector<Presented> out;
    out.swap(presented);
    return out;
  }
};

int fake_factory(const IhsPvCreateInfo* /*info*/,
                 void* factory_user_data,
                 IhsPlatformView* view,
                 IhsPvCallbacks* out_callbacks,
                 void** out_user_data) {
  auto* p = static_cast<FakeProducer*>(factory_user_data);
  p->view = view;
  out_callbacks->struct_size = sizeof(*out_callbacks);
  out_callbacks->dispose = [](void* u) {
    static_cast<FakeProducer*>(u)->disposed++;
  };
  out_callbacks->presented = [](void* u, uint64_t seq, uint64_t ust_ns,
                                uint32_t refresh_ns, uint64_t msc,
                                uint32_t flags) {
    auto* producer = static_cast<FakeProducer*>(u);
    if (producer->disposed.load() != 0) {
      producer->late_reports.fetch_add(1);
    }
    const std::lock_guard<std::mutex> lock(producer->mu);
    producer->presented.push_back({seq, ust_ns, refresh_ns, msc, flags});
  };
  out_callbacks->scanout_hint = [](void* u, uint32_t layer_id, uint64_t dev,
                                   const IhsFormatModifier* formats,
                                   size_t count) {
    auto* producer = static_cast<FakeProducer*>(u);
    const std::lock_guard<std::mutex> lock(producer->mu);
    producer->hints.push_back(
        {layer_id, dev,
         std::vector<IhsFormatModifier>(formats, formats + count)});
  };
  *out_user_data = p;
  return IHS_PV_OK;
}

// The explicit-sync submit loop must not cost an fd per frame.
//
// This is #593's shape. HandBackReleaseFence stores a dup of the compositor's
// release fence in out_release_fence_fd and HandBackReleaseEventfd then
// supersedes it; overwriting without closing leaked one sync_file per submit.
//
// Both of its preconditions have to be armed or the leaking line never runs:
// the submit must carry an acquire fence, and the view must already hold a
// release fence. The first is minted here; the second needs the plane path to
// have presented the view at least once, which is why this presents before it
// measures. An earlier draft of this test did neither, passed against a
// deliberately reintroduced leak, and would have been worthless.
TEST_F(PvHostVkms, ExplicitSyncSubmitLoopDoesNotLeakFds) {
  auto* drm = dynamic_cast<DrmBackend*>(view_->GetBackend());
  ASSERT_NE(drm, nullptr) << "not a DrmBackend";
  DrmCompositor* comp = drm->compositor();
  ASSERT_NE(comp, nullptr) << "built without BUILD_COMPOSITOR";

  FakeProducer producer;
  ASSERT_EQ(ihs_pv_register_factory(kViewType, &fake_factory, &producer),
            IHS_PV_OK);

  PlatformViewRegistry::CreateRequest req{};
  req.id = 1;
  req.view_type = kViewType;
  req.width = 64;
  req.height = 64;
  ASSERT_TRUE(state_.platform_view_registry->CreateViaFactory(req));
  ASSERT_NE(producer.view, nullptr) << "the factory was never invoked";

  IhsPvRequirements reqs{};
  reqs.struct_size = sizeof(reqs);
  reqs.kinds = IHS_PV_KIND_TEXTURE_DMABUF_IMPORT | IHS_PV_KIND_DRM_PLANE;
  reqs.sync = IHS_PV_SYNC_EXPLICIT_PREFERRED;
  IhsPvGrant grant{};
  grant.struct_size = sizeof(grant);
  ASSERT_EQ(ihs_pv_negotiate(producer.view, &reqs, &grant), IHS_PV_OK);
  if (grant.granted_kind == IHS_PV_KIND_SOFTWARE_SHM) {
    GTEST_SKIP() << "negotiated down to the software floor; HostSubmit's EGL "
                    "branch is not reachable on this display";
  }

  ASSERT_TRUE(drm->MakeCurrent());

  // The card fd off the display: GetBackend() hands back the base Backend,
  // which exposes no device().
  GbmSolidBuffer buffer;
  ASSERT_TRUE(
      buffer.Create(display_->SharedDevice()->fd(), 64, 64, 0xFF1E7A46u))
      << "could not allocate a dma-buf on the card";

  // A real producer acquire fence: fence some GL work and export the sync_file.
  auto mint_acquire = [&]() -> int {
    auto create = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
        eglGetProcAddress("eglCreateSyncKHR"));
    auto destroy = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
        eglGetProcAddress("eglDestroySyncKHR"));
    auto dup_fd = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
        eglGetProcAddress("eglDupNativeFenceFDANDROID"));
    if (create == nullptr || destroy == nullptr || dup_fd == nullptr) {
      return -1;
    }
    const EGLDisplay dpy = drm->egl_display();
    glClear(GL_COLOR_BUFFER_BIT);
    EGLSyncKHR s = create(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
    if (s == EGL_NO_SYNC_KHR) {
      return -1;
    }
    glFlush();
    const int fd = dup_fd(dpy, s);
    destroy(dpy, s);
    return fd;
  };

  auto submit = [&](uint32_t slot, int acquire_fd, int* out_release) {
    IhsFrame frame{};
    frame.struct_size = sizeof(frame);
    frame.format.fourcc = DRM_FORMAT_XRGB8888;
    frame.format.modifier = DRM_FORMAT_MOD_LINEAR;
    frame.width = 64;
    frame.height = 64;
    frame.plane_count = 1;
    frame.plane_fd[0] = buffer.ExportFd();
    frame.plane_offset[0] = 0;
    frame.plane_stride[0] = buffer.stride();
    frame.buffer_id = slot;
    // Plane fds are not closed here: ihs_pv_submit consumes them whatever it
    // returns (see FD OWNERSHIP on IhsFrame). Closing them is a double close,
    // which does not report itself -- it lands several submits later on an
    // unrelated fd that reused the number, and surfaces as the release write
    // failing with EINVAL. The first draft of this test did exactly that.
    return ihs_pv_submit(producer.view, &frame, acquire_fd, out_release);
  };

  auto present = [&]() {
    FlutterPlatformView pv{};
    pv.struct_size = sizeof(FlutterPlatformView);
    pv.identifier = 1;
    FlutterLayer layer{};
    layer.struct_size = sizeof(FlutterLayer);
    layer.type = kFlutterLayerContentTypePlatformView;
    layer.platform_view = &pv;
    layer.offset = FlutterPoint{0.0, 0.0};
    layer.size = FlutterSize{64.0, 64.0};
    const FlutterLayer* layers[] = {&layer};
    return comp->PresentLayers(layers, 1);
  };

  // Prime the release fence. The plane path hands one back through
  // SetReleaseFenceFd only after a commit has displaced a buffer, so this needs
  // a frame, a present that places it, and a second present whose flip wait
  // fires the deferred release.
  int rel = -1;
  ASSERT_EQ(submit(0, -1, &rel), IHS_PV_OK);
  if (rel >= 0) {
    ::close(rel);
  }
  present();
  ASSERT_EQ(submit(1, -1, &rel), IHS_PV_OK);
  if (rel >= 0) {
    ::close(rel);
  }
  present();

  // A real producer holds the release fd until it wants the slot back, so this
  // does too: the host signals a slot's eventfd when the next submit for that
  // buffer_id retires the stale entry, and that readability is the only outward
  // sign the host still holds a valid fd. A double close leaves the fd count
  // flat and shows up nowhere else.
  int held[2] = {-1, -1};
  int release_failures = 0;
  const auto submit_explicit = [&](uint32_t slot) {
    const int acquire = mint_acquire();
    int release_fd = -1;
    const int rc = submit(slot, acquire, &release_fd);
    if (held[slot] >= 0) {
      pollfd pfd{held[slot], POLLIN, 0};
      if (::poll(&pfd, 1, 0) != 1 || (pfd.revents & POLLIN) == 0) {
        ++release_failures;
      }
      ::close(held[slot]);
    }
    held[slot] = release_fd;
    return rc;
  };

  for (int i = 0; i < 8; ++i) {
    ASSERT_EQ(submit_explicit(static_cast<uint32_t>(i % 2)), IHS_PV_OK)
        << "warm-up submit " << i;
    present();
  }
  const int before = CountOpenFds();
  ASSERT_GT(before, 0) << "could not read /proc/self/fd";

  for (int i = 0; i < 64; ++i) {
    ASSERT_EQ(submit_explicit(static_cast<uint32_t>(i % 2)), IHS_PV_OK)
        << "submit " << i;
    present();
  }
  const int after = CountOpenFds();

  EXPECT_LE(after - before, 4)
      << "open fds grew from " << before << " to " << after
      << " over 64 explicit-sync submits; the submit path is leaking about one "
         "per frame (#593)";

  EXPECT_EQ(release_failures, 0)
      << "a release eventfd never signaled; the host could not write to an fd "
         "it owns, which means one was closed underneath it";

  for (int& fd : held) {
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
  }

  EXPECT_TRUE(state_.platform_view_registry->Dispose(1, false));
}

// What a plane is showing, read back from KMS rather than from what the
// compositor believes it committed.
struct PlaneState {
  uint32_t fb_id{0};
  uint64_t src_x{0};
  uint64_t src_y{0};
  uint64_t src_w{0};
  uint64_t src_h{0};
  int64_t crtc_x{0};
  int64_t crtc_y{0};
  uint64_t crtc_w{0};
  uint64_t crtc_h{0};
  uint64_t rotation{DRM_MODE_ROTATE_0};
  bool has_rotation{false};
};

// Every plane on @p path with a framebuffer attached.
std::vector<PlaneState> ActivePlanes(const std::string& path) {
  std::vector<PlaneState> out;
  const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return out;
  }
  // FB_ID, SRC_* and CRTC_* are atomic properties, listed only to a client
  // that has asked for atomic.
  drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
  drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1);
  if (drmModePlaneRes* pres = drmModeGetPlaneResources(fd); pres != nullptr) {
    for (uint32_t i = 0; i < pres->count_planes; ++i) {
      drmModeObjectProperties* props = drmModeObjectGetProperties(
          fd, pres->planes[i], DRM_MODE_OBJECT_PLANE);
      if (props == nullptr) {
        continue;
      }
      PlaneState st;
      for (uint32_t p = 0; p < props->count_props; ++p) {
        drmModePropertyRes* prop = drmModeGetProperty(fd, props->props[p]);
        if (prop == nullptr) {
          continue;
        }
        const std::string name = prop->name;
        const uint64_t v = props->prop_values[p];
        if (name == "FB_ID") {
          st.fb_id = static_cast<uint32_t>(v);
        } else if (name == "SRC_X") {
          st.src_x = v;
        } else if (name == "SRC_Y") {
          st.src_y = v;
        } else if (name == "SRC_W") {
          st.src_w = v;
        } else if (name == "SRC_H") {
          st.src_h = v;
        } else if (name == "CRTC_X") {
          st.crtc_x = static_cast<int64_t>(v);
        } else if (name == "CRTC_Y") {
          st.crtc_y = static_cast<int64_t>(v);
        } else if (name == "CRTC_W") {
          st.crtc_w = v;
        } else if (name == "CRTC_H") {
          st.crtc_h = v;
        } else if (name == "rotation") {
          st.rotation = v;
          st.has_rotation = true;
        }
        drmModeFreeProperty(prop);
      }
      drmModeFreeObjectProperties(props);
      if (st.fb_id != 0) {
        out.push_back(st);
      }
    }
    drmModeFreePlaneResources(pres);
  }
  ::close(fd);
  return out;
}

// Whether any plane on @p path can rotate.
bool AnyPlaneRotates(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
  bool found = false;
  if (drmModePlaneRes* pres = drmModeGetPlaneResources(fd); pres != nullptr) {
    for (uint32_t i = 0; i < pres->count_planes && !found; ++i) {
      drmModeObjectProperties* props = drmModeObjectGetProperties(
          fd, pres->planes[i], DRM_MODE_OBJECT_PLANE);
      if (props == nullptr) {
        continue;
      }
      for (uint32_t p = 0; p < props->count_props && !found; ++p) {
        drmModePropertyRes* prop = drmModeGetProperty(fd, props->props[p]);
        if (prop != nullptr) {
          found = std::string(prop->name) == "rotation";
          drmModeFreeProperty(prop);
        }
      }
      drmModeFreeObjectProperties(props);
    }
    drmModeFreePlaneResources(pres);
  }
  ::close(fd);
  return found;
}

// The view host on the plane compositor, pinned rather than left to the driver
// probe, with the helpers the layer cases share.
class PvHostVkmsPlanes : public PvHostVkms {
 protected:
  // The present path the case runs on.
  [[nodiscard]] virtual const char* CompositorMode() const { return "planes"; }

  void SetUp() override {
    const VkmsCard card = FindVkms();
    if (card.ok() && card.overlays < 2 &&
        std::string(CompositorMode()) == "planes") {
      GTEST_SKIP() << "vkms needs two overlay planes for a view's layers "
                      "(modprobe vkms enable_overlay=1)";
    }
    PvHostVkms::SetUp();
    if (IsSkipped()) {
      return;
    }
    auto* drm = dynamic_cast<DrmBackend*>(view_->GetBackend());
    ASSERT_NE(drm, nullptr) << "not a DrmBackend";
    comp_ = drm->compositor();
    ASSERT_NE(comp_, nullptr) << "built without BUILD_COMPOSITOR";
    ASSERT_TRUE(drm->MakeCurrent());

    ASSERT_EQ(ihs_pv_register_factory(kViewType, &fake_factory, &producer_),
              IHS_PV_OK);
    PlatformViewRegistry::CreateRequest req{};
    req.id = 1;
    req.view_type = kViewType;
    req.width = kViewW;
    req.height = kViewH;
    ASSERT_TRUE(state_.platform_view_registry->CreateViaFactory(req));
    ASSERT_NE(producer_.view, nullptr) << "the factory was never invoked";
  }

  void TearDown() override {
    if (producer_.view != nullptr) {
      state_.platform_view_registry->Dispose(1, false);
      producer_.view = nullptr;
    }
    PvHostVkms::TearDown();
  }

  void Tune(Configuration::Config& cfg) override {
    cfg.view.drm_compositor = CompositorMode();
  }

  // Submit @p buffer whole as one layer, under @p seq.
  int SubmitSeq(const GbmSolidBuffer& buffer,
                const uint32_t buffer_id,
                const uint64_t seq) const {
    IhsFrame f = FrameOf(buffer, buffer_id);
    IhsLayer layer = LayerOf(&f, 1);
    int release = -1;
    const int rc =
        ihs_pv_submit_layers(producer_.view, &layer, 1, seq, &release);
    if (release >= 0) {
      ::close(release);
    }
    return rc;
  }

  // SubmitSeq, keeping the release fence in *@p release.
  int SubmitKeepingRelease(const GbmSolidBuffer& buffer,
                           const uint32_t buffer_id,
                           const uint64_t seq,
                           int* release) const {
    IhsFrame f = FrameOf(buffer, buffer_id);
    IhsLayer layer = LayerOf(&f, 1);
    return ihs_pv_submit_layers(producer_.view, &layer, 1, seq, release);
  }

  // A frame on a plane when its view leaves the scene is released once the
  // scene retires the view's layer, whether the view is disposed before the
  // frames without it are presented or after. The release rides the scene's
  // later commits, which present the UI alone.
  void ExpectAFrameOnAPlaneReleasedOnceTheViewLeaves(const bool dispose_first) {
    const int fd = display_->SharedDevice()->fd();
    GbmSolidBuffer a;
    GbmSolidBuffer b;
    ASSERT_TRUE(a.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
    ASSERT_TRUE(b.Create(fd, kViewW, kViewH, 0xFF7A1E46u));
    ASSERT_EQ(SubmitSeq(a, 0, 1), IHS_PV_OK);
    ASSERT_EQ(PresentUntilReported(1).size(), 1U);

    int release = -1;
    ASSERT_EQ(SubmitKeepingRelease(b, 1, 2, &release), IHS_PV_OK);
    ASSERT_GE(release, 0) << "no release fence for the frame";
    ASSERT_TRUE(Present());
    ASSERT_TRUE(Present());
    ASSERT_FALSE(Readable(release)) << "released while still on screen";

    FlutterBackingStoreConfig cfg{};
    cfg.struct_size = sizeof(FlutterBackingStoreConfig);
    cfg.size = FlutterSize{static_cast<double>(card_.mode_w),
                           static_cast<double>(card_.mode_h)};
    FlutterBackingStore bs{};
    ASSERT_TRUE(comp_->CreateBackingStore(&cfg, &bs));
    FlutterLayer ui{};
    ui.struct_size = sizeof(FlutterLayer);
    ui.type = kFlutterLayerContentTypeBackingStore;
    ui.backing_store = &bs;
    ui.size = cfg.size;
    const FlutterLayer* layers[] = {&ui};

    if (dispose_first) {
      ASSERT_TRUE(state_.platform_view_registry->Dispose(1, false));
      producer_.view = nullptr;
    }
    bool fired = false;
    for (int i = 0; i < 10 && !fired; ++i) {
      ASSERT_TRUE(comp_->PresentLayers(layers, 1)) << "present " << i;
      fired = Readable(release);
      if (i == 0 && !dispose_first) {
        ASSERT_TRUE(state_.platform_view_registry->Dispose(1, false));
        producer_.view = nullptr;
      }
    }
    ::close(release);
    EXPECT_TRUE(fired) << "the frame on the plane was never released";
    comp_->CollectBackingStore(&bs);
  }

  // A frame the compositor still holds when its view is disposed is released
  // once the compositor lets go of it. Its release fence used to be closed at
  // dispose without firing, so a producer that keeps its buffers past the
  // view waited on it forever.
  void ExpectAHeldFrameReleasedAfterDispose() {
    const int fd = display_->SharedDevice()->fd();
    GbmSolidBuffer a;
    GbmSolidBuffer b;
    ASSERT_TRUE(a.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
    ASSERT_TRUE(b.Create(fd, kViewW, kViewH, 0xFF7A1E46u));
    ASSERT_EQ(SubmitSeq(a, 0, 1), IHS_PV_OK);
    ASSERT_EQ(PresentUntilReported(1).size(), 1U);

    int release = -1;
    ASSERT_EQ(SubmitKeepingRelease(b, 1, 2, &release), IHS_PV_OK);
    ASSERT_GE(release, 0) << "no release fence for the frame";
    ASSERT_TRUE(Present());
    ASSERT_TRUE(state_.platform_view_registry->Dispose(1, false));
    producer_.view = nullptr;

    bool fired = Readable(release);
    for (int i = 0; i < 10 && !fired; ++i) {
      Present();
      fired = Readable(release);
    }
    ::close(release);
    EXPECT_TRUE(fired) << "the frame held at dispose was never released";
  }

  // Present until the producer has been told about @p want frames, or give up.
  std::vector<FakeProducer::Presented> PresentUntilReported(size_t want,
                                                            int max = 10) {
    std::vector<FakeProducer::Presented> got;
    for (int i = 0; i < max && got.size() < want; ++i) {
      if (!Present()) {
        break;
      }
      for (const auto& p : producer_.TakePresented()) {
        got.push_back(p);
      }
    }
    return got;
  }

  // A frame for @p buffer, which ihs_pv_submit_layers consumes.
  static IhsFrame FrameOf(const GbmSolidBuffer& buffer, uint32_t buffer_id) {
    IhsFrame frame{};
    frame.struct_size = sizeof(frame);
    frame.format.fourcc = DRM_FORMAT_XRGB8888;
    frame.format.modifier = DRM_FORMAT_MOD_LINEAR;
    frame.width = buffer.width();
    frame.height = buffer.height();
    frame.plane_count = 1;
    frame.plane_fd[0] = buffer.ExportFd();
    frame.plane_stride[0] = buffer.stride();
    frame.buffer_id = buffer_id;
    return frame;
  }

  static IhsLayer LayerOf(const IhsFrame* frame, uint32_t layer_id) {
    IhsLayer layer{};
    layer.struct_size = sizeof(layer);
    layer.frame = frame;
    layer.acquire_fence_fd = -1;
    layer.layer_id = layer_id;
    return layer;
  }

  bool Present() {
    FlutterPlatformView pv{};
    pv.struct_size = sizeof(FlutterPlatformView);
    pv.identifier = 1;
    FlutterLayer layer{};
    layer.struct_size = sizeof(FlutterLayer);
    layer.type = kFlutterLayerContentTypePlatformView;
    layer.platform_view = &pv;
    layer.offset = FlutterPoint{0.0, 0.0};
    layer.size =
        FlutterSize{static_cast<double>(kViewW), static_cast<double>(kViewH)};
    const FlutterLayer* layers[] = {&layer};
    return comp_->PresentLayers(layers, 1);
  }

  static bool Readable(int fd) {
    pollfd pfd{fd, POLLIN, 0};
    return ::poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN) != 0;
  }

  static constexpr uint32_t kViewW = 128;
  static constexpr uint32_t kViewH = 128;
  DrmCompositor* comp_{nullptr};
  FakeProducer producer_;
};

// An import-granted view is placed on a plane like any other dma-buf, so the
// plane accessor reports the plane it is on rather than 0. It used to return 0
// for anything but a DRM_PLANE grant, which answered "what kind was granted"
// when the caller asked "where did my frame land" -- and an import grant is
// scanned out routinely, so the answer was wrong rather than merely narrow
// (ivi-homescreen#704).
TEST_F(PvHostVkmsPlanes, AnImportGrantReportsThePlaneItIsScannedOutOn) {
  IhsPvRequirements reqs{};
  reqs.struct_size = sizeof(reqs);
  // Import only: no DRM_PLANE in the mask, so the grant cannot be that.
  reqs.kinds = IHS_PV_KIND_TEXTURE_DMABUF_IMPORT;
  reqs.sync = IHS_PV_SYNC_IMPLICIT;
  IhsPvGrant grant{};
  grant.struct_size = sizeof(grant);
  ASSERT_EQ(ihs_pv_negotiate(producer_.view, &reqs, &grant), IHS_PV_OK);
  ASSERT_EQ(grant.granted_kind, IHS_PV_KIND_TEXTURE_DMABUF_IMPORT)
      << "this case is about what an import grant reports";

  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer buffer;
  ASSERT_TRUE(buffer.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
  ASSERT_EQ(SubmitSeq(buffer, 3, 1), IHS_PV_OK);
  ASSERT_TRUE(Present());

  // KMS first: the view really is on a plane. Without this the accessor could
  // agree with a compositor that never placed anything.
  const std::vector<PlaneState> planes = ActivePlanes(card_.path);
  const auto placed =
      std::find_if(planes.begin(), planes.end(), [](const PlaneState& p) {
        return p.crtc_w == kViewW && p.crtc_h == kViewH;
      });
  ASSERT_NE(placed, planes.end())
      << "the import-granted view was not scanned out on a plane, so there is "
         "nothing for the accessor to report";
  EXPECT_NE(ihs_pv_grant_drm_plane_id(producer_.view), 0U)
      << "on a plane per KMS, but the accessor still reports 0";
}

// A bottom-up frame is never scanned out, even one that fits a plane: a plane
// would show it upside down. It is composited instead, flipped as it is
// sampled, and the producer is not hinted toward a format, since none would
// put it on a plane. The same buffer top-first goes back to a plane.
TEST_F(PvHostVkmsPlanes, ABottomUpFrameIsCompositedNotScannedOut) {
  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer a;
  GbmSolidBuffer b;
  ASSERT_TRUE(a.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
  ASSERT_TRUE(b.Create(fd, kViewW, kViewH, 0xFF7A1E46u));
  const auto on_plane = [this] {
    const std::vector<PlaneState> planes = ActivePlanes(card_.path);
    return std::any_of(planes.begin(), planes.end(), [](const PlaneState& p) {
      return p.crtc_w == kViewW && p.crtc_h == kViewH;
    });
  };
  const auto submit = [this](const GbmSolidBuffer& buffer, uint32_t buffer_id,
                             uint8_t flags, uint64_t seq) {
    IhsFrame f = FrameOf(buffer, buffer_id);
    f.flags = flags;
    IhsLayer layer = LayerOf(&f, 1);
    int release = -1;
    const int rc =
        ihs_pv_submit_layers(producer_.view, &layer, 1, seq, &release);
    if (release >= 0) {
      ::close(release);
    }
    return rc;
  };

  ASSERT_EQ(submit(a, 0, IHS_PV_FRAME_BOTTOM_UP, 1), IHS_PV_OK);
  auto got = PresentUntilReported(1);
  ASSERT_EQ(got.size(), 1U) << "the bottom-up frame was never reported";
  EXPECT_EQ(got[0].seq, 1U);
  EXPECT_EQ(got[0].flags & IHS_PV_PRESENTED_ZERO_COPY, 0U)
      << "reported zero-copy, so it was scanned out";
  EXPECT_FALSE(on_plane()) << "a bottom-up frame is on a plane";
  EXPECT_EQ(ihs_pv_grant_drm_plane_id(producer_.view), 0U);
  EXPECT_TRUE(producer_.TakeHints().empty())
      << "hinted a format for a frame no format puts on a plane";

  ASSERT_EQ(submit(b, 1, 0, 2), IHS_PV_OK);
  got = PresentUntilReported(1);
  ASSERT_EQ(got.size(), 1U) << "the top-first frame was never reported";
  EXPECT_EQ(got[0].seq, 2U);
  EXPECT_NE(got[0].flags & IHS_PV_PRESENTED_ZERO_COPY, 0U);
  EXPECT_TRUE(on_plane()) << "the top-first frame did not go back to a plane";
}

// The other half of the rule: a kind that cannot reach a plane reports 0. shm
// is CPU-filled, so there is no plane to name whatever the compositor does.
TEST_F(PvHostVkmsPlanes, ASoftwareGrantReportsNoPlane) {
  IhsPvRequirements reqs{};
  reqs.struct_size = sizeof(reqs);
  reqs.kinds = IHS_PV_KIND_SOFTWARE_SHM;
  reqs.sync = IHS_PV_SYNC_IMPLICIT;
  IhsPvGrant grant{};
  grant.struct_size = sizeof(grant);
  ASSERT_EQ(ihs_pv_negotiate(producer_.view, &reqs, &grant), IHS_PV_OK);
  ASSERT_EQ(grant.granted_kind, IHS_PV_KIND_SOFTWARE_SHM);
  EXPECT_EQ(ihs_pv_grant_drm_plane_id(producer_.view), 0U);
}

// Each layer of a view is scanned out on a plane of its own, with its own
// crop, place and rotation -- read back from KMS, not from the compositor.
TEST_F(PvHostVkmsPlanes, EachLayerOfAViewGetsItsOwnPlane) {
  if (!AnyPlaneRotates(card_.path)) {
    GTEST_SKIP() << "no plane on this vkms has a rotation property";
  }
  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer bottom;
  GbmSolidBuffer top;
  ASSERT_TRUE(bottom.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
  ASSERT_TRUE(top.Create(fd, 64, 32, 0xFF7A1E46u));

  IhsFrame f0 = FrameOf(bottom, 0);
  IhsFrame f1 = FrameOf(top, 1);
  IhsLayer layers[2] = {LayerOf(&f0, 10), LayerOf(&f1, 11)};
  // The top layer shows a 48x24 crop of its buffer at (4, 2), rotated: at 90
  // degrees that is a 24x48 rect, placed at (16, 8) within the view.
  layers[1].src_x = 4 << 16;
  layers[1].src_y = 2 << 16;
  layers[1].src_w = 48U << 16U;
  layers[1].src_h = 24U << 16U;
  layers[1].dst_x = 16;
  layers[1].dst_y = 8;
  layers[1].dst_w = 24;
  layers[1].dst_h = 48;
  layers[1].transform = IHS_TRANSFORM_90;
  int release[2] = {-1, -1};
  ASSERT_EQ(ihs_pv_submit_layers(producer_.view, layers, 2, 1, release),
            IHS_PV_OK);
  for (int& r : release) {
    if (r >= 0) {
      ::close(r);
    }
  }
  ASSERT_TRUE(Present());

  // Three planes: the view's two layers, plus the shell's background under
  // them, full mode on the primary. The frame has no backing store, so the
  // shell puts one there; the primary used to keep whatever the modeset left,
  // until the scene started turning off, on its first commit, the planes it
  // did not light.
  // Assert what is on each plane rather than a bare count, so the next
  // allocator change that adds or merges a plane fails on content and not on
  // arithmetic.
  const std::vector<PlaneState> planes = ActivePlanes(card_.path);
  const auto shell =
      std::find_if(planes.begin(), planes.end(), [this](const PlaneState& p) {
        return p.crtc_w == card_.mode_w && p.crtc_h == card_.mode_h;
      });
  ASSERT_NE(shell, planes.end())
      << "the shell's own frame is not on a plane; the view's layers are not "
         "the only thing that has to reach the display";
  ASSERT_EQ(planes.size(), 3U)
      << "expected the view's two layers plus the shell's frame, nothing else";
  const auto whole =
      std::find_if(planes.begin(), planes.end(), [](const PlaneState& p) {
        return p.crtc_w == kViewW && p.crtc_h == kViewH;
      });
  const auto placed = std::find_if(
      planes.begin(), planes.end(),
      [](const PlaneState& p) { return p.crtc_w == 24 && p.crtc_h == 48; });
  ASSERT_NE(whole, planes.end()) << "the bottom layer is not the whole view";
  ASSERT_NE(placed, planes.end()) << "the top layer is not where it was put";
  EXPECT_EQ(whole->src_w, uint64_t{kViewW} << 16U);
  EXPECT_EQ(whole->src_h, uint64_t{kViewH} << 16U);
  EXPECT_EQ(placed->crtc_x, 16);
  EXPECT_EQ(placed->crtc_y, 8);
  EXPECT_EQ(placed->src_x, uint64_t{4} << 16U);
  EXPECT_EQ(placed->src_y, uint64_t{2} << 16U);
  EXPECT_EQ(placed->src_w, uint64_t{48} << 16U);
  EXPECT_EQ(placed->src_h, uint64_t{24} << 16U);
  // Undoing a producer's counter-clockwise quarter turn is a clockwise one.
  EXPECT_EQ(placed->rotation, static_cast<uint64_t>(DRM_MODE_ROTATE_270));
}

// A retired id submitted again for new memory scans out that memory -- the
// plane path's framebuffer cache is keyed by generation, not by id alone --
// and a late release of the old memory does not hand the new frame back while
// it is on screen.
TEST_F(PvHostVkmsPlanes, AReusedRetiredIdScansOutItsNewMemory) {
  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer first;
  GbmSolidBuffer second;
  ASSERT_TRUE(first.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
  ASSERT_TRUE(second.Create(fd, kViewW, kViewH, 0xFF7A1E46u));

  const auto submit = [&](const GbmSolidBuffer& buffer, int* release) {
    IhsFrame f = FrameOf(buffer, 5);
    IhsLayer layer = LayerOf(&f, 1);
    return ihs_pv_submit_layers(producer_.view, &layer, 1, 0, release);
  };

  int first_release = -1;
  ASSERT_EQ(submit(first, &first_release), IHS_PV_OK);
  ASSERT_TRUE(Present());
  // Two planes: the view's single layer and the shell's own full-mode frame --
  // see EachLayerOfAViewGetsItsOwnPlane for why the shell's frame gets one.
  // Find the view's plane by its size; it is not necessarily first.
  const auto view_plane = [this](const std::vector<PlaneState>& ps) {
    return std::find_if(ps.begin(), ps.end(), [this](const PlaneState& p) {
      return p.crtc_w == kViewW && p.crtc_h == kViewH;
    });
  };
  std::vector<PlaneState> planes = ActivePlanes(card_.path);
  ASSERT_EQ(planes.size(), 2U);
  auto view_it = view_plane(planes);
  ASSERT_NE(view_it, planes.end()) << "the view's layer is not on a plane";
  const uint32_t first_fb = view_it->fb_id;

  ASSERT_EQ(ihs_pv_retire_buffer(producer_.view, 5), IHS_PV_OK);
  int second_release = -1;
  ASSERT_EQ(submit(second, &second_release), IHS_PV_OK);
  // One present places the new memory and displaces the old; the old memory's
  // release arrives a present or two later, off the flip that retired it.
  // Several, so it has certainly been and gone.
  for (int i = 0; i < 6; ++i) {
    ASSERT_TRUE(Present());
  }

  planes = ActivePlanes(card_.path);
  ASSERT_EQ(planes.size(), 2U);
  view_it = view_plane(planes);
  ASSERT_NE(view_it, planes.end()) << "the view's layer left the display";
  EXPECT_NE(view_it->fb_id, first_fb)
      << "the reused id is still scanned out through the framebuffer of the "
         "memory it used to name";
  if (second_release >= 0) {
    EXPECT_FALSE(Readable(second_release))
        << "the new frame was handed back while it is on the plane";
  }

  for (const int r : {first_release, second_release}) {
    if (r >= 0) {
      ::close(r);
    }
  }
}

// A frame reaches the producer's presented callback with the seq it was
// submitted under, timed by the flip that showed it.
TEST_F(PvHostVkmsPlanes, AFrameOnAPlaneIsReportedPresented) {
  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer a;
  GbmSolidBuffer b;
  ASSERT_TRUE(a.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
  ASSERT_TRUE(b.Create(fd, kViewW, kViewH, 0xFF7A1E46u));

  // The first present is the blocking modeset, which has no flip event to
  // time it; the next one flips.
  ASSERT_EQ(SubmitSeq(a, 0, 41), IHS_PV_OK);
  auto got = PresentUntilReported(1);
  ASSERT_EQ(got.size(), 1U) << "the first frame was never reported";
  EXPECT_EQ(got[0].seq, 41U);
  EXPECT_NE(got[0].flags & IHS_PV_PRESENTED_ZERO_COPY, 0U)
      << "a frame scanned out from the producer's buffer is zero-copy";

  ASSERT_EQ(SubmitSeq(b, 1, 42), IHS_PV_OK);
  got = PresentUntilReported(1);
  ASSERT_EQ(got.size(), 1U) << "the flipped frame was never reported";
  EXPECT_EQ(got[0].seq, 42U);
  constexpr uint32_t kFlipped =
      IHS_PV_PRESENTED_VSYNC | IHS_PV_PRESENTED_HW_CLOCK |
      IHS_PV_PRESENTED_HW_COMPLETION | IHS_PV_PRESENTED_ZERO_COPY;
  EXPECT_EQ(got[0].flags, kFlipped);
  EXPECT_NE(got[0].msc, 0U) << "a flip carries the CRTC's vblank count";
  EXPECT_NE(got[0].ust_ns, 0U);
  EXPECT_GT(got[0].refresh_ns, 10'000'000U) << "vkms runs at 60 Hz";
  EXPECT_LT(got[0].refresh_ns, 20'000'000U);

  // Nothing new: nothing more to report however often the view is presented.
  EXPECT_TRUE(PresentUntilReported(1, 3).empty())
      << "a frame already reported was reported again";
}

// A frame replaced before any present took it is never reported; the one that
// replaced it is.
TEST_F(PvHostVkmsPlanes, AFrameReplacedBeforeItWasShownIsNotReported) {
  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer a;
  GbmSolidBuffer b;
  GbmSolidBuffer c;
  ASSERT_TRUE(a.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
  ASSERT_TRUE(b.Create(fd, kViewW, kViewH, 0xFF7A1E46u));
  ASSERT_TRUE(c.Create(fd, kViewW, kViewH, 0xFF461E7Au));
  ASSERT_EQ(SubmitSeq(a, 0, 1), IHS_PV_OK);
  ASSERT_EQ(PresentUntilReported(1).size(), 1U);

  ASSERT_EQ(SubmitSeq(b, 1, 2), IHS_PV_OK);
  ASSERT_EQ(SubmitSeq(c, 2, 3), IHS_PV_OK);
  const auto got = PresentUntilReported(2, 4);
  ASSERT_EQ(got.size(), 1U);
  EXPECT_EQ(got[0].seq, 3U) << "seq 2 was never on screen";
}

// A frame still on its way to the screen when its view is disposed is never
// reported: the plugin may already have freed what the report would reach.
TEST_F(PvHostVkmsPlanes, NoReportReachesAPluginOnceItsDisposeHasStarted) {
  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer a;
  GbmSolidBuffer b;
  ASSERT_TRUE(a.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
  ASSERT_TRUE(b.Create(fd, kViewW, kViewH, 0xFF7A1E46u));
  ASSERT_EQ(SubmitSeq(a, 0, 1), IHS_PV_OK);
  ASSERT_EQ(PresentUntilReported(1).size(), 1U);

  // Committed, its flip not yet complete, and then the view goes away.
  ASSERT_EQ(SubmitSeq(b, 1, 2), IHS_PV_OK);
  ASSERT_TRUE(Present());
  ASSERT_TRUE(state_.platform_view_registry->Dispose(1, false));
  producer_.view = nullptr;
  ASSERT_EQ(producer_.disposed.load(), 1);

  // Let the flip complete, and a few more.
  for (int i = 0; i < 3; ++i) {
    Present();
  }
  EXPECT_EQ(producer_.late_reports.load(), 0)
      << "a presented report reached the plugin after its dispose";
}

// A layer whose buffer no plane scans out -- here, one that claims a tiling
// the vkms planes do not offer -- is hinted the formats that would reach one;
// once it switches, the hint is withdrawn, and a steady state says nothing.
TEST_F(PvHostVkmsPlanes, AnUnscannableFormatIsHintedAndThenWithdrawn) {
  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer a;
  GbmSolidBuffer b;
  ASSERT_TRUE(a.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
  ASSERT_TRUE(b.Create(fd, kViewW, kViewH, 0xFF7A1E46u));
  struct stat st{};
  ASSERT_EQ(fstat(fd, &st), 0);

  // Layer 5 of @p buffer, claiming @p modifier.
  const auto submit = [this](const GbmSolidBuffer& buffer, uint32_t buffer_id,
                             uint64_t modifier, uint64_t seq) {
    IhsFrame f = FrameOf(buffer, buffer_id);
    f.format.modifier = modifier;
    IhsLayer layer = LayerOf(&f, 5);
    int release = -1;
    const int rc =
        ihs_pv_submit_layers(producer_.view, &layer, 1, seq, &release);
    if (release >= 0) {
      ::close(release);
    }
    return rc;
  };

  // An X-tiled claim: no vkms plane lists it.
  ASSERT_EQ(submit(a, 0, I915_FORMAT_MOD_X_TILED, 1), IHS_PV_OK);
  Present();
  auto hints = producer_.TakeHints();
  ASSERT_EQ(hints.size(), 1U) << "no hint for a format no plane scans out";
  EXPECT_EQ(hints[0].layer_id, 5U);
  EXPECT_EQ(hints[0].dev, static_cast<uint64_t>(st.st_rdev));
  ASSERT_FALSE(hints[0].formats.empty());
  const bool offers_linear_xrgb =
      std::any_of(hints[0].formats.begin(), hints[0].formats.end(),
                  [](const IhsFormatModifier& fm) {
                    return fm.fourcc == DRM_FORMAT_XRGB8888 &&
                           fm.modifier == DRM_FORMAT_MOD_LINEAR;
                  });
  EXPECT_TRUE(offers_linear_xrgb) << "the planes' own formats were not offered";

  // Switched to what the planes scan: the hint is withdrawn, once.
  ASSERT_EQ(submit(b, 1, DRM_FORMAT_MOD_LINEAR, 2), IHS_PV_OK);
  ASSERT_TRUE(Present());
  hints = producer_.TakeHints();
  ASSERT_EQ(hints.size(), 1U) << "the hint was not withdrawn";
  EXPECT_EQ(hints[0].layer_id, 5U);
  EXPECT_EQ(hints[0].formats.size(), 0U);

  // Nothing changes from here: nothing more is said.
  ASSERT_EQ(submit(a, 2, DRM_FORMAT_MOD_LINEAR, 3), IHS_PV_OK);
  ASSERT_TRUE(Present());
  EXPECT_TRUE(producer_.TakeHints().empty());
}

// The same through the GL compositor: the frame is composited, so it is not
// zero-copy, and it reaches the screen through the backend's own page flip.
class PvHostVkmsGl : public PvHostVkmsPlanes {
 protected:
  [[nodiscard]] const char* CompositorMode() const override { return "gl"; }
};

// A platform view frees its GL imports when it is disposed, on the platform
// thread, which has no GL context: glDeleteTextures there did nothing, the
// textures stayed, and some drivers kept each one's dma-buf open for good. The
// backend queues the free and runs it at the next present, on the raster
// thread with its context current.
TEST_F(PvHostVkmsGl, AFreeQueuedOffTheRasterThreadRunsAtTheNextPresent) {
  auto* drm = dynamic_cast<DrmBackend*>(view_->GetBackend());
  ASSERT_NE(drm, nullptr);
  bool ran = false;
  EGLContext context = EGL_NO_CONTEXT;
  std::thread platform([&] {
    drm->ScheduleDeferredDestroy([&] {
      ran = true;
      context = eglGetCurrentContext();
    });
  });
  platform.join();
  EXPECT_FALSE(ran) << "freed on the thread that queued it";

  ASSERT_TRUE(Present());
  EXPECT_TRUE(ran) << "the next present did not run the free";
  EXPECT_NE(context, EGL_NO_CONTEXT) << "freed with no GL context current";
}

// A frame the shell cannot import is never drawn, so nothing else releases
// it. It used to be dropped with its release still out, and a producer waited
// on that buffer for good.
TEST_F(PvHostVkmsGl, AFrameThatFailsToImportIsReleased) {
  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer a;
  ASSERT_TRUE(a.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
  IhsFrame f = FrameOf(a, 0);
  // A tiling this device does not have: the import is refused.
  f.format.modifier = I915_FORMAT_MOD_X_TILED;
  IhsLayer layer = LayerOf(&f, 1);
  int release = -1;
  ASSERT_EQ(ihs_pv_submit_layers(producer_.view, &layer, 1, 1, &release),
            IHS_PV_OK);
  ASSERT_GE(release, 0) << "no release fence for the frame";
  ASSERT_TRUE(Present());
  EXPECT_TRUE(Readable(release)) << "a frame that failed to import was held";
  ::close(release);
}

TEST_F(PvHostVkmsGl, ACompositedFrameIsReportedPresented) {
  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer a;
  GbmSolidBuffer b;
  ASSERT_TRUE(a.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
  ASSERT_TRUE(b.Create(fd, kViewW, kViewH, 0xFF7A1E46u));

  ASSERT_EQ(SubmitSeq(a, 0, 7), IHS_PV_OK);
  auto got = PresentUntilReported(1);
  ASSERT_EQ(got.size(), 1U) << "the first frame was never reported";
  EXPECT_EQ(got[0].seq, 7U);

  ASSERT_EQ(SubmitSeq(b, 1, 8), IHS_PV_OK);
  got = PresentUntilReported(1);
  ASSERT_EQ(got.size(), 1U) << "the flipped frame was never reported";
  EXPECT_EQ(got[0].seq, 8U);
  EXPECT_EQ(got[0].flags, IHS_PV_PRESENTED_VSYNC | IHS_PV_PRESENTED_HW_CLOCK |
                              IHS_PV_PRESENTED_HW_COMPLETION)
      << "composited, so not zero-copy";
  EXPECT_NE(got[0].msc, 0U);
}

// Producers cycling rings get every buffer back, with more views than there
// are planes for: some views composite and some scan out, and which is which
// can change from frame to frame. Half way through, two frames arrive per
// present, so each view's first is replaced before it is shown.
TEST_F(PvHostVkmsPlanes, EveryBufferOfManyRingsComesBack) {
  constexpr uint32_t kViews = 6;
  constexpr uint32_t kRing = 3;
  ASSERT_GE(card_.mode_w, kViews * kViewW);
  const int fd = display_->SharedDevice()->fd();
  // View 1 is the fixture's; the rest are made here.
  FakeProducer extra[kViews - 1];
  std::vector<std::string> types;
  for (uint32_t v = 1; v < kViews; ++v) {
    types.push_back("views/ring-" + std::to_string(v));
  }
  for (uint32_t v = 1; v < kViews; ++v) {
    ASSERT_EQ(ihs_pv_register_factory(types[v - 1].c_str(), &fake_factory,
                                      &extra[v - 1]),
              IHS_PV_OK);
    PlatformViewRegistry::CreateRequest req{};
    req.id = static_cast<int32_t>(1 + v);
    req.view_type = types[v - 1];
    req.width = kViewW;
    req.height = kViewH;
    ASSERT_TRUE(state_.platform_view_registry->CreateViaFactory(req));
    ASSERT_NE(extra[v - 1].view, nullptr);
  }
  const auto view_of = [&](uint32_t v) {
    return v == 0 ? producer_.view : extra[v - 1].view;
  };
  const auto present_all = [&] {
    FlutterPlatformView pv[kViews]{};
    FlutterLayer layer[kViews]{};
    const FlutterLayer* layers[kViews];
    for (uint32_t v = 0; v < kViews; ++v) {
      pv[v].struct_size = sizeof(FlutterPlatformView);
      pv[v].identifier = 1 + v;
      layer[v].struct_size = sizeof(FlutterLayer);
      layer[v].type = kFlutterLayerContentTypePlatformView;
      layer[v].platform_view = &pv[v];
      layer[v].offset = FlutterPoint{static_cast<double>(v * kViewW), 0.0};
      layer[v].size =
          FlutterSize{static_cast<double>(kViewW), static_cast<double>(kViewH)};
      layers[v] = &layer[v];
    }
    return comp_->PresentLayers(layers, kViews);
  };

  GbmSolidBuffer ring[kViews][kRing];
  int out[kViews][kRing];
  for (uint32_t v = 0; v < kViews; ++v) {
    for (uint32_t i = 0; i < kRing; ++i) {
      ASSERT_TRUE(ring[v][i].Create(fd, kViewW, kViewH, 0xFF1E7A46u + v));
      out[v][i] = -1;
    }
  }
  constexpr int kFrames = 30;
  for (int frame = 0; frame < kFrames; ++frame) {
    const uint32_t id = static_cast<uint32_t>(frame) % kRing;
    for (uint32_t v = 0; v < kViews; ++v) {
      for (int i = 0; i < 10 && out[v][id] >= 0 && !Readable(out[v][id]); ++i) {
        ASSERT_TRUE(present_all());
      }
      ASSERT_TRUE(out[v][id] < 0 || Readable(out[v][id]))
          << "view " << v << " slot " << id << " was never released (frame "
          << frame << ")";
      if (out[v][id] >= 0) {
        ::close(out[v][id]);
        out[v][id] = -1;
      }
      IhsFrame f = FrameOf(ring[v][id], id);
      IhsLayer l = LayerOf(&f, 1);
      ASSERT_EQ(
          ihs_pv_submit_layers(view_of(v), &l, 1,
                               static_cast<uint64_t>(frame) + 1, &out[v][id]),
          IHS_PV_OK);
    }
    if (frame < kFrames / 2 || frame % 2 == 1) {
      ASSERT_TRUE(present_all());
    }
  }
  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(present_all());
  }
  const uint32_t shown = (kFrames - 1) % kRing;
  for (uint32_t v = 0; v < kViews; ++v) {
    for (uint32_t id = 0; id < kRing; ++id) {
      if (id != shown) {
        EXPECT_TRUE(out[v][id] < 0 || Readable(out[v][id]))
            << "view " << v << " slot " << id << " is still held";
      }
      if (out[v][id] >= 0) {
        ::close(out[v][id]);
      }
    }
  }
  for (uint32_t v = 1; v < kViews; ++v) {
    state_.platform_view_registry->Dispose(static_cast<int32_t>(1 + v), false);
    ihs_pv_unregister_factory(types[v - 1].c_str());
  }
}

// The same with each producer on a thread of its own, submitting while the
// compositor presents, the way a real producer does: a submit can land while
// a present is choosing what to show, or between a commit and its flip.
TEST_F(PvHostVkmsPlanes, EveryBufferOfRingsSubmittedConcurrentlyComesBack) {
  constexpr uint32_t kViews = 4;
  constexpr uint32_t kRing = 3;
  constexpr int kFrames = 150;
  ASSERT_GE(card_.mode_w, kViews * kViewW);
  const int fd = display_->SharedDevice()->fd();
  FakeProducer extra[kViews - 1];
  std::vector<std::string> types;
  for (uint32_t v = 1; v < kViews; ++v) {
    types.push_back("views/concurrent-" + std::to_string(v));
  }
  for (uint32_t v = 1; v < kViews; ++v) {
    ASSERT_EQ(ihs_pv_register_factory(types[v - 1].c_str(), &fake_factory,
                                      &extra[v - 1]),
              IHS_PV_OK);
    PlatformViewRegistry::CreateRequest req{};
    req.id = static_cast<int32_t>(1 + v);
    req.view_type = types[v - 1];
    req.width = kViewW;
    req.height = kViewH;
    ASSERT_TRUE(state_.platform_view_registry->CreateViaFactory(req));
    ASSERT_NE(extra[v - 1].view, nullptr);
  }
  const auto view_of = [&](uint32_t v) {
    return v == 0 ? producer_.view : extra[v - 1].view;
  };
  GbmSolidBuffer ring[kViews][kRing];
  for (uint32_t v = 0; v < kViews; ++v) {
    for (uint32_t i = 0; i < kRing; ++i) {
      ASSERT_TRUE(ring[v][i].Create(fd, kViewW, kViewH, 0xFF1E7A46u + v));
    }
  }

  std::atomic<uint32_t> done{0};
  // Per view: the frame and slot it gave up waiting on, or -1.
  std::atomic<int> stalled_frame[kViews];
  std::atomic<int> stalled_slot[kViews];
  std::vector<std::thread> producers;
  for (uint32_t v = 0; v < kViews; ++v) {
    stalled_frame[v] = -1;
    stalled_slot[v] = -1;
    producers.emplace_back([&, v] {
      int out[kRing] = {-1, -1, -1};
      for (int frame = 0; frame < kFrames; ++frame) {
        const uint32_t id = static_cast<uint32_t>(frame) % kRing;
        if (out[id] >= 0) {
          pollfd pfd{out[id], POLLIN, 0};
          if (::poll(&pfd, 1, 2000) != 1) {
            stalled_frame[v] = frame;
            stalled_slot[v] = static_cast<int>(id);
            break;
          }
          ::close(out[id]);
          out[id] = -1;
        }
        IhsFrame f = FrameOf(ring[v][id], id);
        IhsLayer l = LayerOf(&f, 1);
        if (ihs_pv_submit_layers(view_of(v), &l, 1,
                                 static_cast<uint64_t>(frame) + 1,
                                 &out[id]) != IHS_PV_OK) {
          break;
        }
        // Faster than the display some of the time, so frames are replaced
        // before they are shown; slower the rest.
        std::this_thread::sleep_for(
            std::chrono::milliseconds((frame / 10) % 2 == 0 ? 4 : 20));
      }
      for (int r : out) {
        if (r >= 0) {
          ::close(r);
        }
      }
      done.fetch_add(1);
    });
  }

  FlutterPlatformView pv[kViews]{};
  FlutterLayer layer[kViews]{};
  const FlutterLayer* layers[kViews];
  for (uint32_t v = 0; v < kViews; ++v) {
    pv[v].struct_size = sizeof(FlutterPlatformView);
    pv[v].identifier = 1 + v;
    layer[v].struct_size = sizeof(FlutterLayer);
    layer[v].type = kFlutterLayerContentTypePlatformView;
    layer[v].platform_view = &pv[v];
    layer[v].offset = FlutterPoint{static_cast<double>(v * kViewW), 0.0};
    layer[v].size =
        FlutterSize{static_cast<double>(kViewW), static_cast<double>(kViewH)};
    layers[v] = &layer[v];
  }
  for (int i = 0; i < 4000 && done.load() < kViews; ++i) {
    comp_->PresentLayers(layers, kViews);
  }
  for (auto& t : producers) {
    t.join();
  }
  for (uint32_t v = 0; v < kViews; ++v) {
    EXPECT_EQ(stalled_frame[v].load(), -1)
        << "view " << v << " waited for good on slot " << stalled_slot[v]
        << " at frame " << stalled_frame[v];
  }
  for (uint32_t v = 1; v < kViews; ++v) {
    state_.platform_view_registry->Dispose(static_cast<int32_t>(1 + v), false);
    ihs_pv_unregister_factory(types[v - 1].c_str());
  }
}

// The same for a ring of two: the first buffer comes back once the second is
// on screen, with no present after that. The scene used to hold a displaced
// buffer until its next commit, so a producer with two buffers that waits for
// one before rendering waited for good.
TEST_F(PvHostVkmsPlanes, ARingOfTwoGetsItsFirstBackWithoutAnotherPresent) {
  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer ring[2];
  int release[2] = {-1, -1};
  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(ring[i].Create(fd, kViewW, kViewH, 0xFF1E7A46u + i));
  }
  for (int i = 0; i < 2; ++i) {
    ASSERT_EQ(SubmitKeepingRelease(ring[i], i, i + 1, &release[i]), IHS_PV_OK);
    ASSERT_GE(release[i], 0) << "no release fence for slot " << i;
    ASSERT_TRUE(Present());
  }
  // Nothing presents from here on.
  pollfd pfd{release[0], POLLIN, 0};
  EXPECT_EQ(::poll(&pfd, 1, 500), 1)
      << "slot 0 waits for a commit that a producer out of buffers never "
         "asks for";
  EXPECT_FALSE(Readable(release[1])) << "the buffer on screen was released";
  for (int r : release) {
    ::close(r);
  }
}

// A producer with a ring of three gets its first buffer back once its third
// is on screen, with no present after that. Each submit asks for one present
// and no more, so a producer out of free buffers asks for none: a release
// that waits for another present never comes, and the producer waits for
// good. The releases used to wait for the top of the next present.
TEST_F(PvHostVkmsPlanes, ARingOfThreeGetsItsFirstBackWithoutAnotherPresent) {
  const int fd = display_->SharedDevice()->fd();
  constexpr int kRing = 3;
  GbmSolidBuffer ring[kRing];
  int release[kRing] = {-1, -1, -1};
  for (int i = 0; i < kRing; ++i) {
    ASSERT_TRUE(ring[i].Create(fd, kViewW, kViewH, 0xFF1E7A46u + i));
  }
  for (int i = 0; i < kRing; ++i) {
    ASSERT_EQ(SubmitKeepingRelease(ring[i], i, i + 1, &release[i]), IHS_PV_OK);
    ASSERT_GE(release[i], 0) << "no release fence for slot " << i;
    ASSERT_TRUE(Present());
  }
  // Nothing presents from here on.
  pollfd pfd{release[0], POLLIN, 0};
  EXPECT_EQ(::poll(&pfd, 1, 500), 1)
      << "slot 0 waits for a present that a producer out of buffers never "
         "asks for";
  EXPECT_FALSE(Readable(release[kRing - 1]))
      << "the buffer on screen was released";
  for (int r : release) {
    ::close(r);
  }
}

// A frame of platform views alone has the shell's background under it, on a
// plane covering the mode; one with a backing store at the bottom has that
// store there instead, and going back brings the background back.
TEST_F(PvHostVkmsPlanes, AFrameWithNoBackingStoreHasTheBackgroundUnderIt) {
  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer a;
  ASSERT_TRUE(a.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
  const auto planes_showing = [this] {
    const std::vector<PlaneState> planes = ActivePlanes(card_.path);
    int full = 0;
    int view = 0;
    for (const PlaneState& p : planes) {
      full += p.crtc_w == card_.mode_w && p.crtc_h == card_.mode_h ? 1 : 0;
      view += p.crtc_w == kViewW && p.crtc_h == kViewH ? 1 : 0;
    }
    return std::make_tuple(planes.size(), full, view);
  };

  ASSERT_EQ(SubmitSeq(a, 0, 1), IHS_PV_OK);
  ASSERT_TRUE(Present());
  auto [count, full, view] = planes_showing();
  EXPECT_EQ(full, 1) << "no plane covers the mode under the view";
  EXPECT_EQ(view, 1);
  EXPECT_EQ(count, 2U);

  FlutterBackingStoreConfig cfg{};
  cfg.struct_size = sizeof(FlutterBackingStoreConfig);
  cfg.size = FlutterSize{static_cast<double>(card_.mode_w),
                         static_cast<double>(card_.mode_h)};
  FlutterBackingStore bs{};
  ASSERT_TRUE(comp_->CreateBackingStore(&cfg, &bs));
  FlutterLayer ui{};
  ui.struct_size = sizeof(FlutterLayer);
  ui.type = kFlutterLayerContentTypeBackingStore;
  ui.backing_store = &bs;
  ui.size = cfg.size;
  FlutterPlatformView pv{};
  pv.struct_size = sizeof(FlutterPlatformView);
  pv.identifier = 1;
  FlutterLayer layer{};
  layer.struct_size = sizeof(FlutterLayer);
  layer.type = kFlutterLayerContentTypePlatformView;
  layer.platform_view = &pv;
  layer.size =
      FlutterSize{static_cast<double>(kViewW), static_cast<double>(kViewH)};
  const FlutterLayer* with_store[] = {&ui, &layer};
  ASSERT_TRUE(comp_->PresentLayers(with_store, 2));
  std::tie(count, full, view) = planes_showing();
  EXPECT_EQ(full, 1) << "the backing store is not on a plane";
  EXPECT_EQ(count, 2U) << "the background stayed beside the backing store";

  ASSERT_TRUE(Present());
  std::tie(count, full, view) = planes_showing();
  EXPECT_EQ(full, 1) << "the background did not come back";
  EXPECT_EQ(view, 1);
  EXPECT_EQ(count, 2U);
  comp_->CollectBackingStore(&bs);
}

TEST_F(PvHostVkmsPlanes, AFrameOnAPlaneIsReleasedWhenTheViewLeavesFirst) {
  ExpectAFrameOnAPlaneReleasedOnceTheViewLeaves(/*dispose_first=*/false);
}

TEST_F(PvHostVkmsPlanes, AFrameOnAPlaneIsReleasedWhenTheViewIsDisposedFirst) {
  ExpectAFrameOnAPlaneReleasedOnceTheViewLeaves(/*dispose_first=*/true);
}

TEST_F(PvHostVkmsGl, AFrameHeldAtDisposeIsStillReleased) {
  ExpectAHeldFrameReleasedAfterDispose();
}

// A view disposed while a release is still queued for it, and a new view in
// its place: the release must not reach the new view. It used to run against
// the disposed view's freed memory, which the new view most often reuses, and
// retire the new view's frame before it was shown. That view never reached the
// screen, and its producer ran out of buffers.
TEST_F(PvHostVkmsGl, AReleaseQueuedForADisposedViewMissesItsSuccessor) {
  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer a;
  GbmSolidBuffer b;
  GbmSolidBuffer c;
  ASSERT_TRUE(a.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
  ASSERT_TRUE(b.Create(fd, kViewW, kViewH, 0xFF7A1E46u));
  ASSERT_TRUE(c.Create(fd, kViewW, kViewH, 0xFF461E7Au));
  ASSERT_EQ(SubmitSeq(a, 0, 1), IHS_PV_OK);
  ASSERT_EQ(PresentUntilReported(1).size(), 1U);

  // b displaces a, whose release waits on this flip; the view goes first.
  ASSERT_EQ(SubmitSeq(b, 1, 2), IHS_PV_OK);
  ASSERT_TRUE(Present());
  ASSERT_TRUE(state_.platform_view_registry->Dispose(1, false));
  producer_.view = nullptr;
  producer_.TakePresented();

  PlatformViewRegistry::CreateRequest req{};
  req.id = 1;
  req.view_type = kViewType;
  req.width = kViewW;
  req.height = kViewH;
  ASSERT_TRUE(state_.platform_view_registry->CreateViaFactory(req));
  ASSERT_NE(producer_.view, nullptr);

  // The new view's first frame, under the buffer id a's release names.
  ASSERT_EQ(SubmitSeq(c, 0, 3), IHS_PV_OK);
  const auto got = PresentUntilReported(1);
  ASSERT_EQ(got.size(), 1U) << "the new view's first frame was never shown";
  EXPECT_EQ(got[0].seq, 3U);
}

// An early flip completion must not leave the latch armed.
//
// The legacy present path publishes its flip state and raises flip_pending_
// around a NONBLOCK ioctl. If the card's reader dispatches that flip's
// completion before the raster thread gets back, a latch raised afterwards
// describes a flip that has already retired -- and the next vsync baton parks
// against it with no event coming to return it. The display stops (#649).
//
// on_commit_returned_ forces exactly that order: it runs on the raster thread
// with the flip in flight, and blocks until the reader has handled it. What is
// asserted afterwards is the latch, because that is the thing that goes stale.
// On a build that raises the latch after the ioctl this fails.
TEST_F(DrmBackendVkms, AnEarlyFlipCompletionLeavesNoStaleLatch) {
  auto view = std::make_shared<FakePlatformView>(11);
  view->set_texture(tex_);
  compositor_->RegisterSurface(11, view);

  // First present brings the pipeline up; the flip that matters is the next.
  ASSERT_TRUE(PresentPlatformView(11));

  const uint64_t before = backend_->FlipsHandledForTest();
  backend_->on_commit_returned_ = [this, before] {
    // Bounded: if the reader never dispatches, say so rather than hang the
    // suite. Two seconds is ~120 vblanks at 60Hz.
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (backend_->FlipsHandledForTest() == before &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
  };
  const bool presented = PresentPlatformView(11);
  backend_->on_commit_returned_ = nullptr;
  ASSERT_TRUE(presented);

  ASSERT_GT(backend_->FlipsHandledForTest(), before)
      << "the completion never landed inside the commit window, so this case "
         "did not reproduce the order it exists to test";

  EXPECT_FALSE(backend_->FlipPendingForTest())
      << "the flip retired while we were still in Present, so nothing is in "
         "flight -- a latch left up here parks the next baton forever (#649)";

  compositor_->UnregisterSurface(11);
}

// A window too tight for the composite makes room for it. It used to widen
// only after missed vblanks, which needed each flip judged against the vblank
// its present waited for: the next present cleared that on its way in, before
// the flip had landed, so no flip was ever judged, the window never moved, and
// a GL composite slower than it ran at 20 Hz for good. Now the composite is
// timed and the window allows for it before anything misses (#995); a miss
// still widens the window underneath.
TEST_F(DrmBackendVkmsTightWindow, AWindowTooTightForTheCompositeMakesRoom) {
  auto view = std::make_shared<FakePlatformView>(12);
  view->set_texture(tex_);
  compositor_->RegisterSurface(12, view);

  const uint64_t base = compositor_->RepaintWindowNsForTest();
  for (int i = 0; i < 10; ++i) {
    ASSERT_TRUE(PresentPlatformView(12)) << "present " << i;
  }
  const uint64_t waited = compositor_->EffectiveRepaintWindowNsForTest();
  EXPECT_TRUE(waited == 0 || waited > base)
      << "the window the presents waited for (" << waited
      << " ns) still leaves the composite no room";
  EXPECT_GE(compositor_->RepaintWindowNsForTest(), base);

  compositor_->UnregisterSurface(12);
}

// A held present's composite is timed, so the window can leave room for it
// rather than only widen after misses (#995).
TEST_F(DrmBackendVkmsTightWindow, AHeldPresentsCompositeIsTimed) {
  auto view = std::make_shared<FakePlatformView>(13);
  view->set_texture(tex_);
  compositor_->RegisterSurface(13, view);

  EXPECT_EQ(compositor_->CompositeNsForTest(), 0U);
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(PresentPlatformView(13)) << "present " << i;
  }
  EXPECT_GT(compositor_->CompositeNsForTest(), 0U)
      << "no present was timed from its window to its commit";

  compositor_->UnregisterSurface(13);
}

// The repaint window holds a present only for a frame with a platform view
// in it (#980): nothing else is latched late, and the hold is Flutter's
// raster thread's.
TEST(DrmCompositorRepaintWindow, OnlyAFrameWithAPlatformViewIsHeld) {
  FlutterLayer store{};
  store.type = kFlutterLayerContentTypeBackingStore;
  FlutterLayer pv{};
  pv.type = kFlutterLayerContentTypePlatformView;
  const FlutterLayer* none[] = {&store, &store};
  const FlutterLayer* some[] = {&store, &pv, &store};
  EXPECT_FALSE(DrmCompositor::LatchesPlatformViews(nullptr, 0));
  EXPECT_FALSE(DrmCompositor::LatchesPlatformViews(none, 2));
  EXPECT_TRUE(DrmCompositor::LatchesPlatformViews(some, 3));
}

// A present just after a flip waits most of a refresh for the window -- but
// not one with no platform view, which commits at once.
//
// Judged by the hold the present worked out, not by timing the call (#1072).
// The window is widened to fit the composite and dropped when none can, and
// a software renderer's composite can take most of a refresh; and a call
// with no hold in it still takes as long as the machine makes it.
TEST_F(DrmBackendVkmsFixedWindow, AFrameWithNoPlatformViewIsNotHeld) {
  auto view = std::make_shared<FakePlatformView>(13);
  view->set_texture(tex_);
  compositor_->RegisterSurface(13, view);
  const auto settle = [&] {
    ASSERT_TRUE(PresentPlatformView(13));
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    while (backend_->FlipPendingForTest() &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    ASSERT_FALSE(backend_->FlipPendingForTest()) << "no flip completed";
  };
  const uint64_t period = backend_->RefreshPeriodNs();
  ASSERT_GT(period, 0U);

  // The first flip is the modeset's, which leaves no vblank to time the
  // window from.
  settle();
  // A present that starts late in the refresh has less of it to wait, down
  // to none, and on a loaded machine the test's thread can be that late.
  // Try until one starts early.
  constexpr int kTries = 10;
  uint64_t hold = 0;
  std::chrono::steady_clock::duration took{};
  for (int i = 0; i < kTries && hold <= period / 4; ++i) {
    settle();
    compositor_->ForgetCompositeTimeForTest();
    const auto t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(PresentPlatformView(13));
    took = std::chrono::steady_clock::now() - t0;
    hold = compositor_->LastHoldNsForTest();
  }
  EXPECT_GT(hold, period / 4)
      << "no platform view's frame was held for the window in " << kTries
      << " tries";
  EXPECT_GE(std::chrono::nanoseconds(took).count(), static_cast<int64_t>(hold))
      << "the present returned before its hold was over";

  settle();
  ASSERT_TRUE(compositor_->PresentLayers(nullptr, 0));
  EXPECT_EQ(compositor_->LastHoldNsForTest(), 0U)
      << "a frame with no platform view waited for the window";
}

// An early flip completion must not strand a slot generation.
//
// The backing-store slot pipeline is what decides when Flutter may render into
// a pool slot again. PresentLayers used to push the generation it had just
// committed onto in_flight_slots_ *after* the commit; if the card's reader
// dispatched that flip first, the handler popped nothing and the generation
// arrived a beat late. Every later event then freed one generation too old, so
// at pool_size 3 no slot was ever Free when the next frame needed one and the
// rotate fell back to reusing the buffer being scanned out.
//
// on_commit_returned_ forces that order: it runs on the raster thread with the
// commit in flight and blocks until the reader has handled it. The assertion is
// the gate-miss counter, which is exactly "the rotate found no free slot".
TEST_F(DrmBackendVkmsScene, AnEarlyFlipCompletionDoesNotStrandASlotGeneration) {
  // A Flutter backing-store layer, not a platform view: only a backing store
  // owns a rotating slot pool, so a platform-view-only frame never reaches the
  // code under test.
  FlutterBackingStoreConfig cfg{};
  cfg.struct_size = sizeof(FlutterBackingStoreConfig);
  cfg.size = FlutterSize{1024.0, 768.0};
  FlutterBackingStore bs{};
  ASSERT_TRUE(compositor_->CreateBackingStore(&cfg, &bs));

  FlutterLayer layer{};
  layer.struct_size = sizeof(FlutterLayer);
  layer.type = kFlutterLayerContentTypeBackingStore;
  layer.backing_store = &bs;
  layer.offset = FlutterPoint{0.0, 0.0};
  layer.size = cfg.size;
  const FlutterLayer* layers[] = {&layer};

  // Bring the pipeline up: the first commit is a blocking modeset and gets no
  // event, so the generation that matters is a later one.
  ASSERT_TRUE(compositor_->PresentLayers(layers, 1));
  ASSERT_TRUE(compositor_->PresentLayers(layers, 1));
  ASSERT_GT(compositor_->SlotRotationsForTest(), 0U)
      << "no slot was rotated, so this case never reached the pipeline it "
         "exists to test -- a backing store with pool_size > 1 is required";

  // Force the completion to land inside the commit window, once.
  bool forced = false;
  compositor_->on_commit_returned_ = [this, &forced] {
    if (forced) {
      return;
    }
    forced = true;
    const uint64_t before = backend_->FlipsHandledForTest();
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (backend_->FlipsHandledForTest() == before &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
  };
  ASSERT_TRUE(compositor_->PresentLayers(layers, 1));
  compositor_->on_commit_returned_ = nullptr;
  ASSERT_TRUE(forced) << "the hook never ran, so the order was never forced";

  // Now run the pool round. With the generation published before the commit
  // the pipeline stays in step and a slot is always free; published after, it
  // is one generation behind from here on and the gate starves.
  for (int i = 0; i < 6; ++i) {
    ASSERT_TRUE(compositor_->PresentLayers(layers, 1)) << "frame " << i;
  }

  EXPECT_EQ(compositor_->SlotGateMissesForTest(), 0U)
      << "the rotate found no free slot, so it reused a buffer the kernel is "
         "still scanning out -- the generation reached the pipeline late";
}

// An early flip completion must report the frame it showed, not the one before.
//
// OnFlipEvent reads atomic_serial_ to name the serial a flip carried. That
// serial used to be published *after* the commit, so when the card's reader
// dispatched the flip before the raster thread returned from the ioctl, the
// event named serial-1 -- a frame already reported -- and the frame actually on
// screen went unreported. The skew is permanent: each commit adds one serial
// and each event consumes one, so the offset never closes and every later frame
// is reported one flip late.
//
// on_commit_returned_ forces that order once. What is asserted is the
// producer's own feedback, which is the thing a late report actually breaks.
TEST_F(PvHostVkmsPlanes, AnEarlyFlipCompletionReportsTheFrameItShowed) {
  const int fd = display_->SharedDevice()->fd();
  GbmSolidBuffer a;
  GbmSolidBuffer b;
  ASSERT_TRUE(a.Create(fd, kViewW, kViewH, 0xFF1E7A46u));
  ASSERT_TRUE(b.Create(fd, kViewW, kViewH, 0xFF7A1E46u));

  // Bring the pipeline up. The first present is the blocking modeset, reported
  // inline, so the commit that matters is the next one.
  ASSERT_EQ(SubmitSeq(a, 0, 11), IHS_PV_OK);
  ASSERT_EQ(PresentUntilReported(1).size(), 1U)
      << "the first frame was never reported, so the case cannot run";

  // Block on the raster thread with the flip in flight, until the reader has
  // dispatched its completion.
  auto* drm = dynamic_cast<DrmBackend*>(view_->GetBackend());
  ASSERT_NE(drm, nullptr);
  bool forced = false;
  comp_->on_commit_returned_ = [drm, &forced] {
    if (forced) {
      return;
    }
    forced = true;
    const uint64_t before = drm->FlipsHandledForTest();
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (drm->FlipsHandledForTest() == before &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
  };
  ASSERT_EQ(SubmitSeq(b, 1, 12), IHS_PV_OK);
  // Exactly one present: a second would report this frame off the *next* flip
  // and hide the defect.
  const auto got = PresentUntilReported(1, 1);
  comp_->on_commit_returned_ = nullptr;
  ASSERT_TRUE(forced) << "the hook never ran, so the order was never forced";

  ASSERT_EQ(got.size(), 1U)
      << "the flip that showed this frame reported nothing -- it named the "
         "previous serial, which was already finished";
  EXPECT_EQ(got[0].seq, 12U)
      << "reported a frame other than the one this flip showed";
}

// A flip event that never arrives must not leave Flutter waiting forever.
//
// The baton comes back on the flip event for the commit in flight. If that
// event is lost the baton is never returned, no frame is built, and because no
// frame is built Present never runs -- so its own WaitForPendingFlip guard
// never fires either. The display stops until a VT switch (#649). The detector
// watches from the task runner's io_context, which is alive exactly then.
//
// Two ticks with no progress is the signal, so one tick must not fire: a baton
// parked for less than the threshold is just a frame in flight.
TEST_F(DrmBackendVkms, AStalledFlipIsRecoveredNotWaitedOnForever) {
  auto view = std::make_shared<FakePlatformView>(31);
  view->set_texture(tex_);
  compositor_->RegisterSurface(31, view);
  ASSERT_TRUE(PresentPlatformView(31));

  // Delivery needs a runner: PostOnVsync marshals onto it, and without one the
  // provider leaves the baton parked whatever the detector decides. Wire it on
  // the provider directly rather than through SetPlatformTaskRunner, which
  // would also start the real timer on an io_context nothing here runs.
  FLUTTER_API_SYMBOL(FlutterEngine) no_engine{nullptr};
  TaskRunner runner("stall-test", no_engine);
  backend_->VsyncForTest().SetEngine(nullptr, &runner);

  // The state the detector exists for: a commit in flight whose event will
  // never arrive, and Flutter waiting on it.
  backend_->SetFlipPendingForTest(true);
  backend_->VsyncForTest().SubmitBaton(nullptr, 0x5151);
  ASSERT_TRUE(backend_->VsyncForTest().HasParkedBaton())
      << "the latch is up, so the baton must park -- otherwise there is no "
         "stall to detect and this case proves nothing";

  const uint64_t before = backend_->StallRecoveriesForTest();
  backend_->CheckForStallForTest();
  EXPECT_TRUE(backend_->VsyncForTest().HasParkedBaton())
      << "one tick is not evidence of a stall; a frame may simply be in flight";
  EXPECT_EQ(backend_->StallRecoveriesForTest(), before);

  // Second tick, nothing moved in between.
  backend_->CheckForStallForTest();
  EXPECT_FALSE(backend_->FlipPendingForTest())
      << "the latch has to go, or the baton parks again immediately";
  EXPECT_FALSE(backend_->VsyncForTest().HasParkedBaton())
      << "the baton must be handed back; nothing else is going to";
  EXPECT_EQ(backend_->StallRecoveriesForTest(), before + 1);

  compositor_->UnregisterSurface(31);
}

// The other half: a display that is merely busy must never be recovered. Flips
// advancing between ticks is progress, however long a baton has been parked.
TEST_F(DrmBackendVkms, AFlipInFlightIsNotMistakenForAStall) {
  auto view = std::make_shared<FakePlatformView>(32);
  view->set_texture(tex_);
  compositor_->RegisterSurface(32, view);
  ASSERT_TRUE(PresentPlatformView(32));

  const uint64_t before = backend_->StallRecoveriesForTest();
  for (int i = 0; i < 4; ++i) {
    // A tick between real frames. Presenting advances flips_handled_, which is
    // the progress the detector looks for -- so however a baton happens to be
    // parked at the moment of the tick, nothing here is stalled.
    backend_->CheckForStallForTest();
    ASSERT_TRUE(PresentPlatformView(32)) << "frame " << i;
  }
  EXPECT_EQ(backend_->StallRecoveriesForTest(), before)
      << "flips were advancing the whole time; nothing was stalled";

  compositor_->UnregisterSurface(32);
}

// A revoked session looks exactly like a lost flip event -- a baton parked, the
// latch up, no events coming -- and must not be reported as one. The latch
// stays up across a VT switch-out by design; OnResume is what clears it.
TEST_F(DrmBackendVkms, APausedSessionIsNotReportedAsAStall) {
  auto view = std::make_shared<FakePlatformView>(33);
  view->set_texture(tex_);
  compositor_->RegisterSurface(33, view);
  ASSERT_TRUE(PresentPlatformView(33));

  FLUTTER_API_SYMBOL(FlutterEngine) no_engine{nullptr};
  TaskRunner runner("stall-pause-test", no_engine);
  backend_->VsyncForTest().SetEngine(nullptr, &runner);

  const uint64_t before = backend_->StallRecoveriesForTest();
  backend_->OnSessionPaused();
  // Put the latch back: OnSessionPaused drops the legacy one, but the scene
  // path's stays up until OnResume -- which is the case this guards.
  backend_->SetFlipPendingForTest(true);
  backend_->VsyncForTest().SubmitBaton(nullptr, 0x5353);
  ASSERT_TRUE(backend_->VsyncForTest().HasParkedBaton())
      << "no baton parked, so there is no stall to mistake this for";

  for (int i = 0; i < 4; ++i) {
    backend_->CheckForStallForTest();
  }
  EXPECT_EQ(backend_->StallRecoveriesForTest(), before)
      << "a VT switch-out was reported as a lost flip event";
  EXPECT_TRUE(backend_->FlipPendingForTest())
      << "the latch is OnResume's to clear while the session is revoked";

  backend_->OnSessionResumed(display_->SharedDevice()->fd());
  compositor_->UnregisterSurface(33);
}

// #732: the refresh rate the engine is told must come from the selected mode,
// not the 60.0 the display is constructed with.
//
// This needs a mode whose vrefresh is not 60, or it passes against the old
// hardcoded value and proves nothing. A default vkms offers 800x600@56
// alongside its 60Hz modes, which is what this pins; it skips rather than
// lies if the card on this host has no such mode.
class DrmBackendVkmsRefreshRate : public ::testing::Test {
 protected:
  void SetUp() override {
    card_ = FindVkms();
    if (card_.path.empty()) {
      GTEST_SKIP() << "no vkms card on this host (sudo modprobe vkms)";
    }
    if (!card_.ok()) {
      GTEST_SKIP() << card_.path << " is vkms but exposes no connected "
                   << "connector with modes";
    }
    display_ = std::make_unique<DrmDisplay>(0, 0, 60.0, card_.path,
                                            /*no_seat=*/true);
    if (display_->SharedDevice() == nullptr) {
      GTEST_SKIP() << "no DRM master on " << card_.path;
    }
  }

  std::unique_ptr<DrmBackend> BackendWithMode(const std::string& spec) {
    DrmConfig cfg{card_.path, std::nullopt, std::nullopt,
                  /*debug_backend=*/false};
    cfg.no_seat = true;
    cfg.disable_cursor = true;
    cfg.mode_spec = spec;
    return DrmBackend::Create(cfg, display_->session(),
                              display_->SharedDevice(), display_.get());
  }

  VkmsCard card_;
  std::unique_ptr<DrmDisplay> display_;
};

TEST_F(DrmBackendVkmsRefreshRate, ReportsTheSelectedModesRateNot60) {
  auto backend = BackendWithMode("800x600@56");
  if (backend == nullptr) {
    GTEST_SKIP() << "this vkms has no 800x600@56 mode; nothing non-60 to pin";
  }

  // The selected mode really is the one asked for, so the rate below is its.
  EXPECT_EQ(backend->vrefresh(), 56u);

  // What FlutterView reports as FlutterEngineDisplay::refresh_rate.
  EXPECT_NEAR(backend->RefreshRateHz(), 56.0, 0.5);
  EXPECT_GT(backend->RefreshRateHz(), 0.0);
  EXPECT_LT(backend->RefreshRateHz(), 59.0) << "the hardcoded 60 is back";

  // Derived from the period, so the two cannot disagree.
  EXPECT_GT(backend->RefreshPeriodNs(), 0u);
  EXPECT_NEAR(backend->RefreshRateHz(),
              1e9 / static_cast<double>(backend->RefreshPeriodNs()), 1e-6);
}

TEST_F(DrmBackendVkmsRefreshRate, A60HzModeStillReports60) {
  auto backend = BackendWithMode("1024x768@60");
  if (backend == nullptr) {
    GTEST_SKIP() << "this vkms has no 1024x768@60 mode";
  }
  EXPECT_EQ(backend->vrefresh(), 60u);
  EXPECT_NEAR(backend->RefreshRateHz(), 60.0, 0.5);
}

// #765: a connector reconfigure re-resolves the mode. A refresh-only change is
// adopted on the spot; an extent change is latched for the raster thread,
// which rebuilds the scanout surfaces at the new extent.
//
// vkms exposes connector status through configfs but no way to change a
// connector's mode, so a genuine same-connector reconfigure cannot be
// synthesized here. The resolve is re-run directly instead, and the extent
// cases go through RequestModeChange with a mode taken from the connector's
// own list -- so the mode asked for is one this card would really drive.
class DrmBackendVkmsReconfigure : public ::testing::Test {
 protected:
  void SetUp() override {
    card_ = FindVkms();
    if (card_.path.empty()) {
      GTEST_SKIP() << "no vkms card on this host (sudo modprobe vkms)";
    }
    if (!card_.ok()) {
      GTEST_SKIP() << card_.path << " is vkms but exposes no connected "
                   << "connector with modes";
    }
    display_ = std::make_unique<DrmDisplay>(0, 0, 60.0, card_.path,
                                            /*no_seat=*/true);
    if (display_->SharedDevice() == nullptr) {
      GTEST_SKIP() << "no DRM master on " << card_.path;
    }
  }

  std::unique_ptr<DrmBackend> BackendWithMode(const std::string& spec) {
    DrmConfig cfg{card_.path, std::nullopt, std::nullopt,
                  /*debug_backend=*/false};
    cfg.no_seat = true;
    cfg.disable_cursor = true;
    cfg.mode_spec = spec;
    return DrmBackend::Create(cfg, display_->session(),
                              display_->SharedDevice(), display_.get());
  }

  // A mode this card offers whose extent differs from @p current. Taken from
  // the connector rather than synthesized, so the rebuild under test is asked
  // for something the card can actually be driven at. nullopt when the card
  // offers only one extent, which is a skip rather than a failure.
  std::optional<drmModeModeInfo> AModeOfADifferentExtent(
      const drmModeModeInfo& current) const {
    const int fd = display_->SharedDevice()->fd();
    drmModeRes* res = drmModeGetResources(fd);
    if (res == nullptr) {
      return std::nullopt;
    }
    std::optional<drmModeModeInfo> found;
    for (int i = 0; i < res->count_connectors && !found.has_value(); ++i) {
      drmModeConnector* c = drmModeGetConnector(fd, res->connectors[i]);
      if (c == nullptr) {
        continue;
      }
      if (c->connection == DRM_MODE_CONNECTED) {
        for (int m = 0; m < c->count_modes; ++m) {
          if (c->modes[m].hdisplay != current.hdisplay ||
              c->modes[m].vdisplay != current.vdisplay) {
            found = c->modes[m];
            break;
          }
        }
      }
      drmModeFreeConnector(c);
    }
    drmModeFreeResources(res);
    return found;
  }

  VkmsCard card_;
  std::unique_ptr<DrmDisplay> display_;
};

// Nothing changed: the connector still reports the mode we picked, so the
// re-resolve is a no-op and the caller is told not to bother re-reporting.
TEST_F(DrmBackendVkmsReconfigure, AnUnchangedConnectorAdoptsNothing) {
  auto backend = BackendWithMode("1024x768@60");
  if (backend == nullptr) {
    GTEST_SKIP() << "this vkms has no 1024x768@60 mode";
  }
  const uint32_t before = backend->RefreshPeriodNs();

  EXPECT_FALSE(backend->OnOutputReconfigured());
  EXPECT_EQ(backend->RefreshPeriodNs(), before);
  EXPECT_EQ(backend->vrefresh(), 60u);
}

// The decision itself, over synthetic modes, because the vkms path cannot
// reach two of the three branches: with a mode_spec set, re-resolving picks
// the same mode and stops at kNone before any refusal is considered. An
// earlier version of this file asserted the refusal and passed for that
// reason, proving nothing.
//
// 1920x1080 at 60 and at 59.94 is the case that matters: both report
// vrefresh 60, so a classifier comparing on vrefresh would call them
// identical and never adopt the change (#762).
TEST(DrmBackendModeChange, SameTimingIsNoChange) {
  drmModeModeInfo a{};
  a.hdisplay = 1920;
  a.vdisplay = 1080;
  a.clock = 148500;
  a.htotal = 2200;
  a.vtotal = 1125;
  a.vrefresh = 60;
  EXPECT_EQ(DrmBackend::ClassifyModeChange(a, a),
            DrmBackend::ModeChange::kNone);
}

TEST(DrmBackendModeChange, A5994VariantIsARefreshOnlyChange) {
  drmModeModeInfo sixty{};
  sixty.hdisplay = 1920;
  sixty.vdisplay = 1080;
  sixty.clock = 148500;
  sixty.htotal = 2200;
  sixty.vtotal = 1125;
  sixty.vrefresh = 60;

  drmModeModeInfo fifty_nine_94 = sixty;
  fifty_nine_94.clock = 148352;  // same totals, different pixel clock
  ASSERT_EQ(fifty_nine_94.vrefresh, sixty.vrefresh)
      << "the point of this case is that vrefresh cannot tell them apart";

  EXPECT_EQ(DrmBackend::ClassifyModeChange(fifty_nine_94, sixty),
            DrmBackend::ModeChange::kRefreshOnly);
}

TEST(DrmBackendModeChange, ADifferentExtentIsAnExtentChange) {
  drmModeModeInfo current{};
  current.hdisplay = 1920;
  current.vdisplay = 1080;
  current.clock = 148500;
  current.htotal = 2200;
  current.vtotal = 1125;
  current.vrefresh = 60;

  drmModeModeInfo smaller = current;
  smaller.hdisplay = 1280;
  smaller.vdisplay = 720;
  EXPECT_EQ(DrmBackend::ClassifyModeChange(smaller, current),
            DrmBackend::ModeChange::kExtent);

  // kExtent even when the timing also differs, so the extent check has to come
  // first: the surface rebuild subsumes the re-modeset, and classifying this
  // as kRefreshOnly would adopt the new timing at the old extent.
  smaller.clock = 74250;
  EXPECT_EQ(DrmBackend::ClassifyModeChange(smaller, current),
            DrmBackend::ModeChange::kExtent);

  // Each axis alone is enough. A mode that only grows vertically is the
  // rotation case, and an hdisplay-only comparison would miss it.
  drmModeModeInfo taller = current;
  taller.vdisplay = 1200;
  EXPECT_EQ(DrmBackend::ClassifyModeChange(taller, current),
            DrmBackend::ModeChange::kExtent);
  drmModeModeInfo wider = current;
  wider.hdisplay = 2560;
  EXPECT_EQ(DrmBackend::ClassifyModeChange(wider, current),
            DrmBackend::ModeChange::kExtent);
}

// #765: the FB extent rule, which an extent change re-runs. Pure, so both the
// configured and the clamped case are reachable without a card -- and the
// clamp is the one a change can newly trigger: a request that fitted the old
// mode need not fit a smaller new one.
TEST(DrmBackendFbExtent, FullScreenWhenNothingIsConfigured) {
  drmModeModeInfo mode{};
  mode.hdisplay = 1920;
  mode.vdisplay = 1080;
  const auto [w, h] =
      DrmBackend::FbExtentForMode(std::nullopt, std::nullopt, mode);
  EXPECT_EQ(w, 1920u);
  EXPECT_EQ(h, 1080u);
}

TEST(DrmBackendFbExtent, AConfiguredSizeWinsAndSurvivesAModeChange) {
  drmModeModeInfo mode{};
  mode.hdisplay = 1920;
  mode.vdisplay = 1080;
  auto [w, h] = DrmBackend::FbExtentForMode(1280u, 720u, mode);
  EXPECT_EQ(w, 1280u);
  EXPECT_EQ(h, 720u);

  // Still framed at the same size on a bigger mode: the request is the FB,
  // not a fraction of the panel.
  mode.hdisplay = 2560;
  mode.vdisplay = 1440;
  std::tie(w, h) = DrmBackend::FbExtentForMode(1280u, 720u, mode);
  EXPECT_EQ(w, 1280u);
  EXPECT_EQ(h, 720u);
}

TEST(DrmBackendFbExtent, AModeSmallerThanTheRequestClampsPerAxis) {
  drmModeModeInfo mode{};
  mode.hdisplay = 1024;
  mode.vdisplay = 768;

  // CRTC_W greater than the mode fails the atomic TEST, so the clamp is what
  // keeps a configured size valid across a shrink.
  auto [w, h] = DrmBackend::FbExtentForMode(1920u, 1080u, mode);
  EXPECT_EQ(w, 1024u);
  EXPECT_EQ(h, 768u);

  // Per axis, not all-or-nothing: a request that overflows only one axis keeps
  // its own value on the other.
  std::tie(w, h) = DrmBackend::FbExtentForMode(1920u, 480u, mode);
  EXPECT_EQ(w, 1024u);
  EXPECT_EQ(h, 480u);
}

// #848: a turned display scans out the whole mode and Flutter renders at the
// mode turned. Unturned, the two are FbExtentForMode's one extent.
TEST(DrmBackendFbExtent, ATurnedDisplayRendersAtTheTurnedMode) {
  drmModeModeInfo mode{};
  mode.hdisplay = 1920;
  mode.vdisplay = 1080;
  for (const int deg : {90, 270}) {
    const auto e =
        DrmBackend::ExtentsForMode(std::nullopt, std::nullopt, deg, mode);
    EXPECT_EQ(e.fb_w, 1920u);
    EXPECT_EQ(e.fb_h, 1080u);
    EXPECT_EQ(e.render_w, 1080u);
    EXPECT_EQ(e.render_h, 1920u);
  }
  const auto half =
      DrmBackend::ExtentsForMode(std::nullopt, std::nullopt, 180, mode);
  EXPECT_EQ(half.render_w, 1920u);
  EXPECT_EQ(half.render_h, 1080u);
  const auto none = DrmBackend::ExtentsForMode(1280u, 720u, 0, mode);
  EXPECT_EQ(none.fb_w, 1280u);
  EXPECT_EQ(none.fb_h, 720u);
  EXPECT_EQ(none.render_w, 1280u);
  EXPECT_EQ(none.render_h, 720u);
}

// A configured size is what Flutter renders at, clamped to the mode as the
// turned picture sees it; the FB stays the whole mode and the composite
// centers the picture in it. No plane is framed, so no overlay is needed.
TEST(DrmBackendFbExtent, ATurnedDisplayClampsTheRequestToTheTurnedMode) {
  drmModeModeInfo mode{};
  mode.hdisplay = 1024;
  mode.vdisplay = 768;
  auto e = DrmBackend::ExtentsForMode(600u, 1000u, 90, mode);
  EXPECT_EQ(e.fb_w, 1024u);
  EXPECT_EQ(e.fb_h, 768u);
  EXPECT_EQ(e.render_w, 600u);
  EXPECT_EQ(e.render_h, 1000u);
  // 1000 high fits a 1024-wide panel turned; 1000 wide does not fit 768.
  e = DrmBackend::ExtentsForMode(1000u, 1000u, 270, mode);
  EXPECT_EQ(e.render_w, 768u);
  EXPECT_EQ(e.render_h, 1000u);
}

// #765, the other half: an extent change applied for real. The classifier
// tests above cover the decision; this covers the rebuild, which is where the
// EGL/GBM lifetime mistakes would be. vkms offers more than one extent, so the
// mode requested here is one the card would actually drive.
TEST_F(DrmBackendVkmsReconfigure, AnExtentChangeIsLatchedThenApplied) {
  auto backend = BackendWithMode("1024x768@60");
  if (backend == nullptr) {
    GTEST_SKIP() << "this vkms has no 1024x768@60 mode";
  }
  const auto other = AModeOfADifferentExtent(backend->mode());
  if (!other.has_value()) {
    GTEST_SKIP() << "this vkms offers only one extent; nothing to change to";
  }

  // Requested, not applied. Nothing the raster thread owns has moved yet --
  // the point of the split, since the surfaces are still being drawn into.
  EXPECT_EQ(backend->RequestModeChange(*other),
            DrmBackend::ModeChange::kExtent);
  EXPECT_EQ(backend->mode_width(), 1024u);
  EXPECT_EQ(backend->mode_height(), 768u);
  EXPECT_EQ(backend->width(), 1024u);
  EXPECT_EQ(backend->height(), 768u);

  // The raster-thread half, with the context the renderer's present hook would
  // have made current.
  ASSERT_TRUE(backend->MakeCurrent());
  ASSERT_TRUE(backend->ApplyPendingExtentChange());

  EXPECT_EQ(backend->mode_width(), other->hdisplay);
  EXPECT_EQ(backend->mode_height(), other->vdisplay);
  // No configured size, so the FB follows the mode.
  EXPECT_EQ(backend->width(), other->hdisplay);
  EXPECT_EQ(backend->height(), other->vdisplay);
  // Derived from the new timings, so what the engine paces to and what is on
  // screen cannot disagree (#758).
  EXPECT_EQ(backend->RefreshPeriodNs(),
            ModeRefreshPeriodNs(other->clock, other->htotal, other->vtotal));

  // The latch is consumed. A second pass must not tear down surfaces that are
  // live again.
  EXPECT_FALSE(backend->ApplyPendingExtentChange());

  // The surfaces really did come back: a present has something to swap, and
  // the modeset the rebuild armed goes out on it.
  EXPECT_TRUE(backend->Present());
}

// A render size the app asks for (ihs/platform resize, #953) is adopted like
// an extent change on the same mode: framed on it, and back to the panel's
// size when handed back to the config.
TEST_F(DrmBackendVkmsReconfigure, ARenderSizeIsLatchedThenApplied) {
  auto backend = BackendWithMode("1024x768@60");
  if (backend == nullptr) {
    GTEST_SKIP() << "this vkms has no 1024x768@60 mode";
  }
  ASSERT_TRUE(backend->RequestRenderSize(640, 480));
  EXPECT_TRUE(backend->ExtentChangePending());
  EXPECT_EQ(backend->width(), 1024u) << "applied before the raster thread ran";

  ASSERT_TRUE(backend->MakeCurrent());
  ASSERT_TRUE(backend->ApplyPendingExtentChange());
  EXPECT_FALSE(backend->ExtentChangePending());
  EXPECT_EQ(backend->mode_width(), 1024u) << "the mode is not the app's";
  EXPECT_EQ(backend->mode_height(), 768u);
  EXPECT_EQ(backend->width(), 640u);
  EXPECT_EQ(backend->height(), 480u);
  // A framed size presents through the compositor, as a configured one does;
  // the backend's own Present is the legacy path, which cannot frame.

  // Larger than the mode is clamped to it.
  ASSERT_TRUE(backend->RequestRenderSize(4000, 300));
  ASSERT_TRUE(backend->ApplyPendingExtentChange());
  EXPECT_EQ(backend->width(), 1024u);
  EXPECT_EQ(backend->height(), 300u);

  // Handed back: no configured size, so the panel's.
  ASSERT_TRUE(backend->RequestRenderSize(std::nullopt, std::nullopt));
  ASSERT_TRUE(backend->ApplyPendingExtentChange());
  EXPECT_EQ(backend->width(), 1024u);
  EXPECT_EQ(backend->height(), 768u);
  EXPECT_TRUE(backend->Present());
}

// A connector reconfigure that lands on the mode being driven drops a queued
// mode change, but not a render size the app asked for (#953).
TEST_F(DrmBackendVkmsReconfigure, ARenderSizeOutlastsADroppedModeChange) {
  auto backend = BackendWithMode("1024x768@60");
  if (backend == nullptr) {
    GTEST_SKIP() << "this vkms has no 1024x768@60 mode";
  }
  const auto other = AModeOfADifferentExtent(backend->mode());
  if (!other.has_value()) {
    GTEST_SKIP() << "this vkms offers only one extent";
  }
  ASSERT_TRUE(backend->RequestRenderSize(800, 600));
  EXPECT_EQ(backend->RequestModeChange(*other),
            DrmBackend::ModeChange::kExtent);
  // Back to the mode being driven: the queued mode goes, the size stays.
  (void)backend->RequestModeChange(backend->mode());
  EXPECT_TRUE(backend->ExtentChangePending());
  ASSERT_TRUE(backend->MakeCurrent());
  ASSERT_TRUE(backend->ApplyPendingExtentChange());
  EXPECT_EQ(backend->mode_width(), 1024u);
  EXPECT_EQ(backend->width(), 800u);
  EXPECT_EQ(backend->height(), 600u);
}

// Re-requesting the extent we just adopted is kNone, so a uevent storm does
// not rebuild the ring once per event.
TEST_F(DrmBackendVkmsReconfigure, ReRequestingTheAppliedModeIsNoChange) {
  auto backend = BackendWithMode("1024x768@60");
  if (backend == nullptr) {
    GTEST_SKIP() << "this vkms has no 1024x768@60 mode";
  }
  const auto other = AModeOfADifferentExtent(backend->mode());
  if (!other.has_value()) {
    GTEST_SKIP() << "this vkms offers only one extent; nothing to change to";
  }
  ASSERT_EQ(backend->RequestModeChange(*other),
            DrmBackend::ModeChange::kExtent);
  ASSERT_TRUE(backend->MakeCurrent());
  ASSERT_TRUE(backend->ApplyPendingExtentChange());

  EXPECT_EQ(backend->RequestModeChange(*other), DrmBackend::ModeChange::kNone);
  EXPECT_FALSE(backend->ApplyPendingExtentChange());
}

// While an extent change waits for the raster thread, PhysicalSize() pairs the
// connector's millimeters with the queued mode, which is the one they belong
// to; the reference_dpi ratio is resolved from it.
TEST_F(DrmBackendVkmsReconfigure, PhysicalSizeReportsTheQueuedMode) {
  auto backend = BackendWithMode("1024x768@60");
  if (backend == nullptr) {
    GTEST_SKIP() << "this vkms has no 1024x768@60 mode";
  }
  const auto other = AModeOfADifferentExtent(backend->mode());
  if (!other.has_value()) {
    GTEST_SKIP() << "this vkms offers only one extent; nothing to change to";
  }
  ASSERT_EQ(backend->RequestModeChange(*other),
            DrmBackend::ModeChange::kExtent);
  EXPECT_TRUE(backend->ExtentChangePending());
  EXPECT_EQ(backend->PhysicalSize()->width_px, other->hdisplay);
  EXPECT_EQ(backend->PhysicalSize()->height_px, other->vdisplay);
  ASSERT_TRUE(backend->MakeCurrent());
  ASSERT_TRUE(backend->ApplyPendingExtentChange());
  EXPECT_FALSE(backend->ExtentChangePending());
  EXPECT_EQ(backend->PhysicalSize()->width_px, other->hdisplay);
}

// #985: a connector that asks for another extent and then for the mode being
// driven again, before a present ran, leaves nothing queued. The queued mode
// is not adopted later, and PhysicalSize() goes back to the driven one.
TEST_F(DrmBackendVkmsReconfigure, ReturningToTheDrivenModeDropsTheQueuedOne) {
  auto backend = BackendWithMode("1024x768@60");
  if (backend == nullptr) {
    GTEST_SKIP() << "this vkms has no 1024x768@60 mode";
  }
  const drmModeModeInfo driven = backend->mode();
  const auto other = AModeOfADifferentExtent(driven);
  if (!other.has_value()) {
    GTEST_SKIP() << "this vkms offers only one extent; nothing to change to";
  }
  ASSERT_EQ(backend->RequestModeChange(*other),
            DrmBackend::ModeChange::kExtent);

  // Not kNone: PhysicalSize() moved back, so the caller has a ratio to redo.
  EXPECT_EQ(backend->RequestModeChange(driven),
            DrmBackend::ModeChange::kExtentCancelled);
  EXPECT_FALSE(backend->ExtentChangePending());
  EXPECT_EQ(backend->PhysicalSize()->width_px, 1024u);
  EXPECT_EQ(backend->PhysicalSize()->height_px, 768u);

  ASSERT_TRUE(backend->MakeCurrent());
  EXPECT_FALSE(backend->ApplyPendingExtentChange());
  EXPECT_EQ(backend->mode_width(), 1024u);
  EXPECT_EQ(backend->mode_height(), 768u);

  // Nothing is left to drop the second time.
  EXPECT_EQ(backend->RequestModeChange(driven), DrmBackend::ModeChange::kNone);
}

// #985: with the compositor installed the engine presents through
// present_view_callback and never calls open_gl.present, so that callback has
// to adopt a queued extent change. The frame it is handed was rendered at the
// old extent and is acked without being presented.
TEST_F(DrmBackendVkmsReconfigure, TheCompositorsPresentAdoptsTheQueuedChange) {
  auto backend = BackendWithMode("1024x768@60");
  if (backend == nullptr) {
    GTEST_SKIP() << "this vkms has no 1024x768@60 mode";
  }
  if (backend->compositor() == nullptr) {
    GTEST_SKIP() << "built without BUILD_COMPOSITOR";
  }
  const auto other = AModeOfADifferentExtent(backend->mode());
  if (!other.has_value()) {
    GTEST_SKIP() << "this vkms offers only one extent; nothing to change to";
  }
  ASSERT_EQ(backend->RequestModeChange(*other),
            DrmBackend::ModeChange::kExtent);

  const FlutterCompositor compositor = backend->GetCompositorConfig();
  ASSERT_NE(compositor.present_view_callback, nullptr);
  FlutterPresentViewInfo info{};
  info.struct_size = sizeof(info);
  info.view_id = 0;
  info.layers = nullptr;
  info.layers_count = 0;
  info.user_data = compositor.user_data;

  // The context the engine's raster thread has current when it presents.
  ASSERT_TRUE(backend->MakeCurrent());
  EXPECT_TRUE(compositor.present_view_callback(&info));
  EXPECT_FALSE(backend->ExtentChangePending());
  EXPECT_EQ(backend->mode_width(), other->hdisplay);
  EXPECT_EQ(backend->mode_height(), other->vdisplay);
  EXPECT_EQ(backend->width(), other->hdisplay);
  EXPECT_EQ(backend->height(), other->vdisplay);
}

// #762: the reported period comes from the mode's timings, not its vrefresh.
//
// Driven against whatever modes this host's vkms offers rather than a
// hardcoded one: find a mode where the exact period and the integer-vrefresh
// period actually differ, select it, and require the backend to report the
// exact figure. A default vkms has several -- 2560x1600 advertises vrefresh
// 60 and is really 59.9866Hz, a 3727ns gap -- but which ones exist is a
// kernel detail, so the case looks rather than assumes.
TEST_F(DrmBackendVkmsRefreshRate, ReportsThePeriodFromTheModesTimings) {
  drmModeConnector* connector = nullptr;
  drmModeRes* res = drmModeGetResources(display_->SharedDevice()->fd());
  ASSERT_NE(res, nullptr);
  for (int i = 0; i < res->count_connectors && connector == nullptr; ++i) {
    drmModeConnector* c =
        drmModeGetConnector(display_->SharedDevice()->fd(), res->connectors[i]);
    if (c != nullptr && c->connection == DRM_MODE_CONNECTED &&
        c->count_modes > 0) {
      connector = c;
    } else if (c != nullptr) {
      drmModeFreeConnector(c);
    }
  }
  ASSERT_NE(connector, nullptr) << "no connected vkms connector with modes";

  // A mode whose two periods disagree by enough to be unambiguous.
  std::string spec;
  uint32_t want_exact = 0;
  uint32_t want_integer = 0;
  for (int i = 0; i < connector->count_modes; ++i) {
    const drmModeModeInfo& m = connector->modes[i];
    if (m.vrefresh == 0 || m.clock == 0) {
      continue;
    }
    const uint32_t exact = ModeRefreshPeriodNs(m.clock, m.htotal, m.vtotal);
    const uint32_t integer = 1'000'000'000U / m.vrefresh;
    if (exact != 0 && exact != integer) {
      spec = std::to_string(m.hdisplay) + "x" + std::to_string(m.vdisplay) +
             "@" + std::to_string(m.vrefresh);
      want_exact = exact;
      want_integer = integer;
      break;
    }
  }
  drmModeFreeConnector(connector);
  drmModeFreeResources(res);
  if (spec.empty()) {
    GTEST_SKIP() << "every mode on this vkms has vrefresh exactly matching its "
                 << "timings; nothing to tell the two apart";
  }

  auto backend = BackendWithMode(spec);
  ASSERT_NE(backend, nullptr) << "could not select " << spec;

  EXPECT_EQ(backend->RefreshPeriodNs(), want_exact)
      << spec << ": expected the timing-derived period";
  EXPECT_NE(backend->RefreshPeriodNs(), want_integer)
      << spec << ": that is the integer-vrefresh period, which is the bug";

  // And the rate the view reports is just that period inverted, so the two
  // cannot disagree.
  EXPECT_NEAR(backend->RefreshRateHz(), 1e9 / static_cast<double>(want_exact),
              1e-6);
}

}  // namespace

// #979: the factory is told which Flutter view to expect -- the one the create
// names, else IHS_PV_VIEW_UNKNOWN when there is no engine to ask -- and
// struct_size says the field is there to read.
TEST_F(PvHostVkms, TheFactoryIsToldTheViewToExpect) {
  struct Seen {
    size_t struct_size = 0;
    int64_t view_id = 99;
    int calls = 0;
  } seen;
  const auto factory = [](const IhsPvCreateInfo* info, void* user_data,
                          IhsPlatformView* /*view*/,
                          IhsPvCallbacks* out_callbacks,
                          void** out_user_data) -> int {
    auto* s = static_cast<Seen*>(user_data);
    s->struct_size = info->struct_size;
    s->view_id = info->view_id;
    s->calls++;
    out_callbacks->struct_size = sizeof(*out_callbacks);
    *out_user_data = s;
    return IHS_PV_OK;
  };
  ASSERT_EQ(ihs_pv_register_factory("test/view-hint", factory, &seen),
            IHS_PV_OK);

  PlatformViewRegistry::CreateRequest req{};
  req.id = 1;
  req.view_type = "test/view-hint";
  req.width = 64;
  req.height = 64;
  req.view_id = 2;
  ASSERT_TRUE(state_.platform_view_registry->CreateViaFactory(req));
  ASSERT_EQ(seen.calls, 1);
  EXPECT_GE(seen.struct_size,
            offsetof(IhsPvCreateInfo, view_id) + sizeof(int64_t));
  EXPECT_EQ(seen.view_id, 2);
  (void)state_.platform_view_registry->Dispose(1, false);

  ASSERT_EQ(state_.engine, nullptr) << "this fixture runs no Engine";
  req.id = 2;
  req.view_id.reset();
  ASSERT_TRUE(state_.platform_view_registry->CreateViaFactory(req));
  ASSERT_EQ(seen.calls, 2);
  EXPECT_EQ(seen.view_id, IHS_PV_VIEW_UNKNOWN);
  (void)state_.platform_view_registry->Dispose(2, false);
}

// ihs_pv_flutter_frame_clock through the real host: the backend's vsync
// provider is attached at install, and its first delivered vblank is what the
// call reports.
TEST_F(PvHostVkms, TheFrameClockReportsTheBackendsVblanks) {
  IhsFlutterFrameClock c{};
  c.struct_size = sizeof(c);
  EXPECT_EQ(ihs_pv_flutter_frame_clock(&c), IHS_PV_ERR_UNSUPPORTED)
      << "reported a clock before any vblank";

  auto* backend = dynamic_cast<DrmBackend*>(view_->GetBackend());
  ASSERT_NE(backend, nullptr);
  backend->VsyncForTest().DeliverVsync(7'000'000'000);
  ASSERT_EQ(ihs_pv_flutter_frame_clock(&c), IHS_PV_OK);
  EXPECT_EQ(c.vblank_ns, 7'000'000'000u);
  EXPECT_EQ(c.period_ns, backend->RefreshPeriodNs());

  // Uninstalling the host is the engine going away.
  ihs_pv_set_host(nullptr);
  installed_ = false;
  ivi::FrameClock::Instance().SetState(ivi::FrameClock::State::kNoEngine);
  EXPECT_EQ(ihs_pv_flutter_frame_clock(&c), IHS_PV_ERR_NO_BACKEND);
}

// ihs_pv_flutter_view_frame_clock through the real host (#966): view 0 is the
// engine's clock, marked as driving it; an added view reports its display's
// vblanks once the engine has it, with no hand-out and no pacing of its own;
// a view the engine does not have reports nothing.
TEST_F(PvHostVkms, TheViewFrameClockReportsEachViewsDisplay) {
  ivi::ViewFrameClocks::Instance().Clear();
  IhsFlutterFrameClock c{};
  c.struct_size = sizeof(c);
  auto* backend = dynamic_cast<DrmBackend*>(view_->GetBackend());
  ASSERT_NE(backend, nullptr);
  backend->VsyncForTest().DeliverVsync(7'000'000'000);
  ASSERT_EQ(ihs_pv_flutter_view_frame_clock(0, &c), IHS_PV_OK);
  EXPECT_EQ(c.vblank_ns, 7'000'000'000u);
  EXPECT_NE(c.flags & IHS_FLUTTER_FRAME_DRIVES_ENGINE, 0u);

  EXPECT_EQ(ihs_pv_flutter_view_frame_clock(1, &c), IHS_PV_ERR_UNSUPPORTED)
      << "reported a view the engine does not have";
  ivi::ViewFrameClocks::Instance().Track(1);
  ivi::ViewFrameClocks::Instance().Publish(1, 9'000'000'000, 8'333'333);
  ASSERT_EQ(ihs_pv_flutter_view_frame_clock(1, &c), IHS_PV_OK);
  EXPECT_EQ(c.vblank_ns, 9'000'000'000u);
  EXPECT_EQ(c.period_ns, 8'333'333u);
  EXPECT_EQ(c.hand_out_ns, 0);
  EXPECT_EQ(c.flags, 0u);

  ihs_pv_set_host(nullptr);
  installed_ = false;
  ivi::FrameClock::Instance().SetState(ivi::FrameClock::State::kNoEngine);
  ivi::ViewFrameClocks::Instance().Clear();
  EXPECT_EQ(ihs_pv_flutter_view_frame_clock(1, &c), IHS_PV_ERR_NO_BACKEND);
}

// ihs_pv_texture_registrar through the real host: the registrar comes back
// only while there is an engine to register a texture with.
TEST_F(PvHostVkms, TheTextureRegistrarIsOfferedOnlyWhileTheEngineRuns) {
  // No engine yet: Initialize() was never called on this fixture's view.
  EXPECT_EQ(ihs_pv_texture_registrar(), nullptr);

  // Only compared against null by the host, never called through.
  int engine_stand_in = 0;
  state_.flutter_engine =
      reinterpret_cast<FLUTTER_API_SYMBOL(FlutterEngine)>(&engine_stand_in);
  EXPECT_EQ(ihs_pv_texture_registrar(), nullptr) << "no registrar made yet";

  state_.texture_registrar = std::make_unique<FlutterDesktopTextureRegistrar>();
  EXPECT_EQ(ihs_pv_texture_registrar(), state_.texture_registrar.get());

  // Teardown latches this before the engine state goes; a library asking then
  // must not be handed a registrar that is about to be freed.
  state_.texture_registrar->shutting_down.store(true);
  EXPECT_EQ(ihs_pv_texture_registrar(), nullptr);

  state_.texture_registrar.reset();
  state_.flutter_engine = nullptr;
}

// Own main rather than gtest_main: the shell's logging has to be started
// before any of it runs, and a compositor failure that logs nothing is very
// hard to tell apart from one that did not happen. IHS_LOG_LEVEL=debug shows
// the per-layer decisions PresentFramed makes.
// The EGL backend reports its repaint window to producers too.
TEST_F(PvHostVkms, CapabilitiesReportWhenTheShellTakesAFrame) {
  IhsPvCapabilities caps{};
  caps.struct_size = sizeof(caps);
  ASSERT_EQ(ihs_pv_query_capabilities(&caps), IHS_PV_OK);
  EXPECT_EQ(caps.latch_lead_ns, 5'000'000U) << "the default repaint window";
}

int main(int argc, char** argv) {
  // The MSAA cases read the compositor's log from stderr, so the console sink
  // unless the caller chose another. A build with DLT would default to it.
  ::setenv("IHS_LOG_SINK", "console", 0);
  IHS_LOGGING_START("TEST", "drm_backend vkms test");
#if IHS_TEST_HAVE_CAPTURE
  std::cerr << "frame readback: available\n";
#else
  std::cerr << "frame readback: unavailable (built without blend2d, so drm-cxx "
               "has no capture module); pixel cases are compiled out\n";
#endif
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
