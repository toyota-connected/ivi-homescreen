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

// A real VulkanDrmBackend on a vkms card, driven the way the engine drives it.
//
// The backend had no test at all before this: it refuses a CPU/software Vulkan
// device, and a CI runner has no GPU, so nothing could bring it up.
// IVI_DRMVK_ALLOW_SOFTWARE=1 lifts that refusal, and llvmpipe then does real
// zero-copy scanout on vkms -- dma-buf exported from the ICD, imported as a KMS
// framebuffer, flipped on a plane.
//
// The fixture stands in for the engine: it takes a backing store through the
// compositor callback, draws nothing into it, and presents it. That is enough
// to drive a real commit and a real page flip, which is what every ordering
// question about this backend needs.

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#if IHS_TEST_HAVE_CAPTURE
#include "capture/png.hpp"
#include "capture/snapshot.hpp"
#endif

#include "backend/backend_registry.h"
#include "backend/drm_kms_egl/drm_cursor.h"
#include "backend/drm_kms_vulkan/vulkan_drm_backend.h"
#include "backend/register_backends.h"
#include "config/common.h"
#include "configuration/configuration.h"
#include "display/drm_display.h"
#include "logging/logger.hpp"
#include "platform/homescreen/flutter_desktop_engine_state.h"
#include "platform/homescreen/flutter_desktop_view_controller_state.h"
#include "platform/homescreen/platform_views/dmabuf_vulkan_import.h"
#if IVI_HAVE_EGL
#include "platform/homescreen/platform_views/egl_dmabuf_import.h"
#endif
#include "platform/homescreen/platform_views/platform_view_host.h"
#include "platform/homescreen/platform_views/platform_view_registry.h"
#include "platform/homescreen/text_input_plugin.h"
#include "task_runner.h"
#include "view/flutter_view.h"

#include "ihs/platform_view.h"
#include "ihs/platform_view_host.h"

extern "C" {
#include <dirent.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <sys/mman.h>
#if IVI_HAVE_EGL
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
}

namespace {

constexpr const char* kAllowSoftware = "IVI_DRMVK_ALLOW_SOFTWARE";

// While set, a commit that asks a plane for a turn fails with EINVAL, tests
// included, as on a display that rotates only layouts the GPU cannot export.
std::atomic<bool> g_refuse_rotation{false};
std::atomic<int> g_refused_commits{0};

// The properties of each request that could be a turn, by their place in it:
// which of them is "rotation" is looked up when the request is committed.
struct MaybeTurn {
  int cursor;
  uint32_t property;
};
std::mutex g_turns_mu;
std::map<drmModeAtomicReqPtr, std::vector<MaybeTurn>> g_turns;

template <typename F>
F Next(const char* name) {
  return reinterpret_cast<F>(::dlsym(RTLD_NEXT, name));
}

bool AsksForATurn(const int fd, drmModeAtomicReqPtr req) {
  const std::lock_guard<std::mutex> lock(g_turns_mu);
  const auto it = g_turns.find(req);
  if (it == g_turns.end()) {
    return false;
  }
  return std::any_of(
      it->second.begin(), it->second.end(), [fd](const MaybeTurn& t) {
        drmModePropertyRes* p = drmModeGetProperty(fd, t.property);
        const bool turn = p != nullptr && std::string(p->name) == "rotation";
        drmModeFreeProperty(p);
        return turn;
      });
}

}  // namespace

// In front of libdrm's own, which these call.
extern "C" int drmModeAtomicAddProperty(drmModeAtomicReqPtr req,
                                        uint32_t object_id,
                                        uint32_t property_id,
                                        uint64_t value) {
  static const auto next =
      Next<decltype(&drmModeAtomicAddProperty)>("drmModeAtomicAddProperty");
  const int cursor = next(req, object_id, property_id, value);
  if (g_refuse_rotation && cursor > 0 &&
      (value == DRM_MODE_ROTATE_90 || value == DRM_MODE_ROTATE_180 ||
       value == DRM_MODE_ROTATE_270)) {
    const std::lock_guard<std::mutex> lock(g_turns_mu);
    g_turns[req].push_back({cursor, property_id});
  }
  return cursor;
}

extern "C" void drmModeAtomicSetCursor(drmModeAtomicReqPtr req, int cursor) {
  static const auto next =
      Next<decltype(&drmModeAtomicSetCursor)>("drmModeAtomicSetCursor");
  next(req, cursor);
  const std::lock_guard<std::mutex> lock(g_turns_mu);
  if (const auto it = g_turns.find(req); it != g_turns.end()) {
    auto& turns = it->second;
    turns.erase(std::remove_if(
                    turns.begin(), turns.end(),
                    [cursor](const MaybeTurn& t) { return t.cursor > cursor; }),
                turns.end());
  }
}

extern "C" void drmModeAtomicFree(drmModeAtomicReqPtr req) {
  static const auto next =
      Next<decltype(&drmModeAtomicFree)>("drmModeAtomicFree");
  {
    const std::lock_guard<std::mutex> lock(g_turns_mu);
    g_turns.erase(req);
  }
  next(req);
}

extern "C" int drmModeAtomicCommit(int fd,
                                   drmModeAtomicReqPtr req,
                                   uint32_t flags,
                                   void* user_data) {
  static const auto next =
      Next<decltype(&drmModeAtomicCommit)>("drmModeAtomicCommit");
  if (g_refuse_rotation && AsksForATurn(fd, req)) {
    ++g_refused_commits;
    return -EINVAL;
  }
  return next(fd, req, flags, user_data);
}

namespace {

struct VkmsCard {
  std::string path;
  uint32_t mode_w{0};
  uint32_t mode_h{0};
  int connectors{0};
  int connected{0};
  // False for a real card named by IHS_TEST_DRM_CARD.
  bool is_vkms{true};

  [[nodiscard]] bool ok() const { return !path.empty() && mode_w != 0; }
};

// Same discovery as the EGL vkms fixture: match drmGetVersion, then take the
// first connected connector that has a mode. Duplicated rather than shared
// because the two fixtures are separate binaries with no common header.
//
// IHS_TEST_DRM_CARD names a card to use instead, vkms or not. That is how this
// fixture is run on a board: against the real display controller and the real
// Vulkan driver, with nothing else holding DRM master.
VkmsCard FindVkms() {
  VkmsCard out;
  const char* forced = std::getenv("IHS_TEST_DRM_CARD");
  const bool use_forced = forced != nullptr && *forced != '\0';
  for (int i = 0; i < (use_forced ? 1 : 8); ++i) {
    const std::string path =
        use_forced ? std::string(forced) : "/dev/dri/card" + std::to_string(i);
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
    if (!is_vkms && !use_forced) {
      ::close(fd);
      continue;
    }
    out.is_vkms = is_vkms;
    out.path = path;
    if (drmModeRes* res = drmModeGetResources(fd); res != nullptr) {
      for (int c = 0; c < res->count_connectors; ++c) {
        drmModeConnector* conn = drmModeGetConnector(fd, res->connectors[c]);
        if (conn == nullptr) {
          continue;
        }
        out.connectors++;
        if (conn->connection == DRM_MODE_CONNECTED) {
          out.connected++;
          if (out.mode_w == 0 && conn->count_modes > 0) {
            out.mode_w = conn->modes[0].hdisplay;
            out.mode_h = conn->modes[0].vdisplay;
          }
        }
        drmModeFreeConnector(conn);
      }
      drmModeFreeResources(res);
    }
    ::close(fd);
    if (out.ok()) {
      break;
    }
  }
  return out;
}

class VulkanDrmVkms : public ::testing::Test {
 protected:
  void SetUp() override {
    card_ = FindVkms();
    if (card_.path.empty()) {
      GTEST_SKIP() << "no vkms card on this host (sudo modprobe vkms)";
    }
    if (!card_.ok()) {
      GTEST_SKIP() << card_.path << " is vkms but exposes no connected "
                   << "connector with modes (connectors=" << card_.connectors
                   << " connected=" << card_.connected << ")";
    }

    // Before Create: device selection reads this, and without it the backend
    // refuses every CPU device -- which on a runner is the only kind there is.
    if (const char* prev = std::getenv(kAllowSoftware); prev != nullptr) {
      saved_allow_ = prev;
    }
    ::setenv(kAllowSoftware, "1", 1);

    // No DrmDisplay here, deliberately. This backend opens the card and
    // acquires DRM master itself; a DrmDisplay would take master first and
    // Create would then refuse with EACCES against our own handle -- which
    // reads exactly like "another display server holds this card".
    // No session and no shared device: the backend opens the card and takes
    // master itself, which is the --drm-no-seat arrangement. Handing it a
    // DrmDisplay's device instead would mean master was already held, and
    // Create would refuse against our own handle.
    // IHS_TEST_DRM_MODE picks the mode, as --drm-mode does ("1280x720"): on a
    // real monitor the preferred mode may be the one extent with a single
    // timing, which leaves the mode-change cases nothing to change to.
    const char* mode_spec = std::getenv("IHS_TEST_DRM_MODE");
    backend_ = VulkanDrmBackend::Create(
        card_.path, /*enable_validation=*/false, /*session=*/nullptr,
        /*shared_device=*/nullptr, mode_spec != nullptr ? mode_spec : "",
        /*connector_name=*/"", Rotation());
    if (backend_ == nullptr) {
      // No Vulkan loader, or no device that can import dma-buf at all. A skip,
      // not a failure: the host simply cannot run this backend.
      GTEST_SKIP() << "VulkanDrmBackend::Create refused on " << card_.path
                   << " (no usable Vulkan device for zero-copy scanout)";
    }
  }

  void TearDown() override {
    backend_.reset();
    if (saved_allow_) {
      ::setenv(kAllowSoftware, saved_allow_->c_str(), 1);
    } else {
      ::unsetenv(kAllowSoftware);
    }
  }

  // The --drm-rotation the backend is created with. The rotation fixture below
  // overrides it.
  [[nodiscard]] virtual int Rotation() const { return 0; }

  // One frame: take a store, present it as the single layer. The engine would
  // render into it first; nothing here needs its contents, only that a real
  // buffer reaches a real commit. Sized to the backend's render extent, which
  // a 90/270 rotation swaps against the mode.
  bool PresentOneFrame() {
    return PresentOneFrameAt(backend_->width(), backend_->height());
  }

  bool PresentOneFrameAt(const uint32_t w, const uint32_t h) {
    FlutterBackingStoreConfig cfg{};
    cfg.struct_size = sizeof(FlutterBackingStoreConfig);
    cfg.size = FlutterSize{static_cast<double>(w), static_cast<double>(h)};
    FlutterBackingStore bs{};
    if (!backend_->CreateBackingStoreForTest(&cfg, &bs)) {
      return false;
    }

    FlutterLayer layer{};
    layer.struct_size = sizeof(FlutterLayer);
    layer.type = kFlutterLayerContentTypeBackingStore;
    layer.backing_store = &bs;
    layer.offset = FlutterPoint{0.0, 0.0};
    layer.size = cfg.size;
    const FlutterLayer* layers[] = {&layer};

    const bool ok = backend_->PresentLayersForTest(layers, 1);
    backend_->CollectBackingStoreForTest(&bs);
    return ok;
  }

  VkmsCard card_;
  std::shared_ptr<VulkanDrmBackend> backend_;

 private:
  std::optional<std::string> saved_allow_;
};

}  // namespace

// The bring-up this fixture exists to make possible. Before
// IVI_DRMVK_ALLOW_SOFTWARE there was no way to reach this line without a GPU.
TEST_F(VulkanDrmVkms, TheBackendComesUpOnVkms) {
  ASSERT_NE(backend_, nullptr);
  EXPECT_GT(backend_->width(), 0u);
  EXPECT_GT(backend_->height(), 0u);
}

// A real commit and a real flip, which every ordering question about this
// backend needs -- the presentation serial (#662) cannot be asserted from a
// seam, only from a frame that actually reached the display.
TEST_F(VulkanDrmVkms, APresentedFrameReachesTheDisplay) {
  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";
  for (int i = 0; i < 4; ++i) {
    EXPECT_TRUE(PresentOneFrame()) << "frame " << i << " was not presented";
  }
  // Not the return value alone: the backend's own commit count, so a present
  // that succeeded without reaching a commit cannot pass this.
  EXPECT_GE(backend_->PresentedFramesForTest(), 5u)
      << "five presents returned true but the backend committed fewer frames";
}

// Frames ready before the one ahead of them is shown stay a refresh behind for
// as long as they come; quick ones leave a vblank out now and then to catch up.
TEST_F(VulkanDrmVkms, QuickFramesThatStayBehindCatchUp) {
  for (int i = 0; i < 60; ++i) {
    ASSERT_TRUE(PresentOneFrame()) << i;
  }
  EXPECT_GE(backend_->CaughtUpForTest(), 1U);
  EXPECT_LE(backend_->CaughtUpForTest(), 2U);
}

// Nor does a display kept up with leave any out.
TEST_F(VulkanDrmVkms, FramesInStepLeaveNoVblankOut) {
  for (int i = 0; i < 60; ++i) {
    ASSERT_TRUE(PresentOneFrame()) << i;
    for (int k = 0; k < 100 && backend_->FlipPendingForTest(); ++k) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  EXPECT_EQ(backend_->CaughtUpForTest(), 0U);
}

// --drm-rotation on a display that can do it. vkms rotates every plane by any
// angle but scans out LINEAR only, which is the case a blanket "90/270 needs a
// tiled modifier" rule gets wrong (#838): the rotation has to come up, swap the
// render extent for 90/270, and have its frames reach the display.
class VulkanDrmVkmsRotation : public VulkanDrmVkms,
                              public ::testing::WithParamInterface<int> {
 protected:
  [[nodiscard]] int Rotation() const override { return GetParam(); }
};

TEST_P(VulkanDrmVkmsRotation, ARotatedFrameReachesTheDisplay) {
  ASSERT_NE(backend_, nullptr);
  EXPECT_EQ(backend_->rotation(), GetParam());
  const bool swap = GetParam() == 90 || GetParam() == 270;
  EXPECT_EQ(backend_->width(), swap ? card_.mode_h : card_.mode_w);
  EXPECT_EQ(backend_->height(), swap ? card_.mode_w : card_.mode_h);

  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";
  for (int i = 0; i < 4; ++i) {
    EXPECT_TRUE(PresentOneFrame()) << "frame " << i << " was not presented";
  }
  EXPECT_GE(backend_->PresentedFramesForTest(), 5u)
      << "five rotated presents returned true but fewer frames committed";
  // Committed is not the same as rotated: a layer composited instead of placed
  // on a plane commits fine and comes out unrotated.
  EXPECT_TRUE(backend_->RotationOnPlaneForTest())
      << "the scanout layer did not land on a plane that rotates by "
      << GetParam();
}

INSTANTIATE_TEST_SUITE_P(Angles,
                         VulkanDrmVkmsRotation,
                         ::testing::Values(90, 180, 270),
                         [](const ::testing::TestParamInfo<int>& info) {
                           return "Rotate" + std::to_string(info.param);
                         });

// A display whose planes list the angle and refuse it for the buffers the GPU
// exports, as rockchip's do for LINEAR: vkms refuses nothing, so the commits
// that ask a plane for a turn are refused on its behalf (drmModeAtomicCommit
// above). The backend has to find out before its first frame and turn on the
// GPU, rather than show the picture unturned.
class VulkanDrmVkmsRefusedRotation : public VulkanDrmVkmsRotation {
 protected:
  void SetUp() override {
    g_refused_commits = 0;
    g_refuse_rotation = true;
    VulkanDrmVkmsRotation::SetUp();
  }
  void TearDown() override {
    VulkanDrmVkmsRotation::TearDown();
    g_refuse_rotation = false;
  }
};

TEST_P(VulkanDrmVkmsRefusedRotation, IsTurnedOnTheGpu) {
  ASSERT_NE(backend_, nullptr);
  EXPECT_GT(g_refused_commits, 0) << "the kernel was never asked";
  EXPECT_TRUE(backend_->TurnedOnGpuForTest());
  const bool swap = GetParam() == 90 || GetParam() == 270;
  EXPECT_EQ(backend_->width(), swap ? card_.mode_h : card_.mode_w);
  EXPECT_EQ(backend_->height(), swap ? card_.mode_w : card_.mode_h);

  const int asked = g_refused_commits;
  for (int i = 0; i < 9; ++i) {
    EXPECT_TRUE(PresentOneFrame()) << "frame " << i << " was not presented";
  }
  EXPECT_GE(backend_->PresentedFramesForTest(), 9u);
  EXPECT_EQ(g_refused_commits, asked) << "a frame still asked for the turn";
}

INSTANTIATE_TEST_SUITE_P(Angles,
                         VulkanDrmVkmsRefusedRotation,
                         ::testing::Values(90, 180, 270),
                         [](const ::testing::TestParamInfo<int>& info) {
                           return "Rotate" + std::to_string(info.param);
                         });

// --drm-rotation turned on the GPU (#848): what a display whose planes cannot
// rotate gets. vkms planes rotate any angle, so IVI_DRMVK_GPU_ROTATION forces
// the turn here; the plane path above stays what vkms picks on its own.
class VulkanDrmVkmsGpuTurn : public VulkanDrmVkms,
                             public ::testing::WithParamInterface<int> {
 protected:
  void SetUp() override {
    ::setenv(kGpuRotation, "1", 1);
    VulkanDrmVkms::SetUp();
    ::unsetenv(kGpuRotation);
  }
  [[nodiscard]] int Rotation() const override { return GetParam(); }

  static constexpr const char* kGpuRotation = "IVI_DRMVK_GPU_ROTATION";
};

TEST_P(VulkanDrmVkmsGpuTurn, ATurnedFrameReachesTheDisplay) {
  ASSERT_NE(backend_, nullptr);
  EXPECT_TRUE(backend_->TurnedOnGpuForTest());
  const bool swap = GetParam() == 90 || GetParam() == 270;
  EXPECT_EQ(backend_->width(), swap ? card_.mode_h : card_.mode_w);
  EXPECT_EQ(backend_->height(), swap ? card_.mode_w : card_.mode_h);

  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";
  // More presents than there are turn targets, so every one is drawn into and
  // reused while another is scanning.
  for (int i = 0; i < 8; ++i) {
    EXPECT_TRUE(PresentOneFrame()) << "frame " << i << " was not presented";
  }
  EXPECT_GE(backend_->PresentedFramesForTest(), 9u);
  // The plane scans the turned buffer out unrotated.
  EXPECT_FALSE(backend_->RotationOnPlaneForTest());
}

INSTANTIATE_TEST_SUITE_P(Angles,
                         VulkanDrmVkmsGpuTurn,
                         ::testing::Values(90, 180, 270),
                         [](const ::testing::TestParamInfo<int>& info) {
                           return "Rotate" + std::to_string(info.param);
                         });

#if IHS_TEST_HAVE_CAPTURE
// The GPU turn puts the picture on the panel the right way round: a
// four-color frame read back off the CRTC. 0 (unturned) says the readback
// itself is the right way up.
//
// The plane path at 90/180/270 is not here because this readback cannot see
// it: drm::capture composites each plane's framebuffer as stored, without its
// rotation property, so a correctly rotated plane reads back unrotated.
struct TurnCase {
  int degrees;
  bool gpu;
};

class VulkanDrmVkmsTurnPixels : public VulkanDrmVkms,
                                public ::testing::WithParamInterface<TurnCase> {
 protected:
  void SetUp() override {
    if (GetParam().gpu) {
      ::setenv("IVI_DRMVK_GPU_ROTATION", "1", 1);
    }
    VulkanDrmVkms::SetUp();
    ::unsetenv("IVI_DRMVK_GPU_ROTATION");
  }
  [[nodiscard]] int Rotation() const override { return GetParam().degrees; }

  static constexpr uint32_t kRed = 0x00FF0000u;
  static constexpr uint32_t kGreen = 0x0000FF00u;
  static constexpr uint32_t kBlue = 0x000000FFu;
  static constexpr uint32_t kWhite = 0x00FFFFFFu;

  // Counter-clockwise, as DRM_MODE_ROTATE_* turns a plane: at 90 the
  // picture's top-right corner is the panel's top-left. Panel quadrants TL,
  // TR, BL, BR, for the picture red TL, green TR, blue BL, white BR. Written
  // out rather than derived, as in the EGL fixture.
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

  // Upload the picture into @p image (a backing store, in
  // COLOR_ATTACHMENT_OPTIMAL as the engine is handed it) and leave it there,
  // as if the engine had rendered it. Waits for the queue to drain.
  bool Paint(VkImage image, uint32_t w, uint32_t h) {
    BackendVulkanContext vk{};
    if (!backend_->GetVulkanContext(&vk)) {
      return false;
    }
    const auto gipa =
        reinterpret_cast<PFN_vkGetInstanceProcAddr>(vk.get_instance_proc_addr);
    const auto instance = static_cast<VkInstance>(vk.instance);
    const auto device = static_cast<VkDevice>(vk.device);
    const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        gipa(instance, "vkGetDeviceProcAddr"));
    const auto dfn = [&](const char* name) { return gdpa(device, name); };
#define IHS_FN(name) const auto name = reinterpret_cast<PFN_##name>(dfn(#name))
    IHS_FN(vkCreateBuffer);
    IHS_FN(vkDestroyBuffer);
    IHS_FN(vkGetBufferMemoryRequirements);
    IHS_FN(vkAllocateMemory);
    IHS_FN(vkFreeMemory);
    IHS_FN(vkBindBufferMemory);
    IHS_FN(vkMapMemory);
    IHS_FN(vkUnmapMemory);
    IHS_FN(vkCreateCommandPool);
    IHS_FN(vkDestroyCommandPool);
    IHS_FN(vkAllocateCommandBuffers);
    IHS_FN(vkBeginCommandBuffer);
    IHS_FN(vkEndCommandBuffer);
    IHS_FN(vkCmdPipelineBarrier);
    IHS_FN(vkCmdCopyBufferToImage);
    IHS_FN(vkQueueSubmit);
    IHS_FN(vkQueueWaitIdle);
#undef IHS_FN
    const auto mem_props =
        reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            gipa(instance, "vkGetPhysicalDeviceMemoryProperties"));

    const VkDeviceSize size = VkDeviceSize{w} * h * 4;
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    if (vkCreateBuffer(device, &bci, nullptr, &buffer) != VK_SUCCESS) {
      return false;
    }
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device, buffer, &req);
    VkPhysicalDeviceMemoryProperties props{};
    mem_props(static_cast<VkPhysicalDevice>(vk.physical_device), &props);
    constexpr VkMemoryPropertyFlags kHost =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
      if ((req.memoryTypeBits & (1U << i)) != 0U &&
          (props.memoryTypes[i].propertyFlags & kHost) == kHost) {
        type = i;
        break;
      }
    }
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    bool ok = type != UINT32_MAX &&
              vkAllocateMemory(device, &mai, nullptr, &memory) == VK_SUCCESS &&
              vkBindBufferMemory(device, buffer, memory, 0) == VK_SUCCESS;
    void* mapped = nullptr;
    ok = ok && vkMapMemory(device, memory, 0, size, 0, &mapped) == VK_SUCCESS;
    if (ok) {
      // B8G8R8A8: bytes B, G, R, A.
      auto* px = static_cast<uint8_t*>(mapped);
      for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
          const bool right = x >= w / 2;
          const bool bottom = y >= h / 2;
          const uint32_t c =
              bottom ? (right ? kWhite : kBlue) : (right ? kGreen : kRed);
          uint8_t* p = px + (static_cast<size_t>(y) * w + x) * 4;
          p[0] = static_cast<uint8_t>(c);
          p[1] = static_cast<uint8_t>(c >> 8U);
          p[2] = static_cast<uint8_t>(c >> 16U);
          p[3] = 0xFF;
        }
      }
      vkUnmapMemory(device, memory);
    }

    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.queueFamilyIndex = vk.queue_family_index;
    ok = ok && vkCreateCommandPool(device, &pci, nullptr, &pool) == VK_SUCCESS;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cai{};
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    ok = ok && vkAllocateCommandBuffers(device, &cai, &cmd) == VK_SUCCESS;
    if (ok) {
      VkCommandBufferBeginInfo bi{};
      bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      vkBeginCommandBuffer(cmd, &bi);
      VkImageMemoryBarrier b{};
      b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.image = image;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &b);
      VkBufferImageCopy region{};
      region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.imageExtent = {w, h, 1};
      vkCmdCopyBufferToImage(cmd, buffer, image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
      b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &b);
      vkEndCommandBuffer(cmd);
      VkSubmitInfo si{};
      si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
      si.commandBufferCount = 1;
      si.pCommandBuffers = &cmd;
      const auto queue = static_cast<VkQueue>(vk.queue);
      ok = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS &&
           vkQueueWaitIdle(queue) == VK_SUCCESS;
    }
    if (pool != VK_NULL_HANDLE) {
      vkDestroyCommandPool(device, pool, nullptr);
    }
    if (memory != VK_NULL_HANDLE) {
      vkFreeMemory(device, memory, nullptr);
    }
    vkDestroyBuffer(device, buffer, nullptr);
    return ok;
  }

  // The active CRTC: vkms has one, driving the connector the backend took.
  static uint32_t ActiveCrtc(int fd) {
    uint32_t id = 0;
    if (drmModeRes* res = drmModeGetResources(fd); res != nullptr) {
      for (int i = 0; i < res->count_crtcs && id == 0; ++i) {
        if (drmModeCrtc* crtc = drmModeGetCrtc(fd, res->crtcs[i]);
            crtc != nullptr) {
          if (crtc->mode_valid != 0) {
            id = crtc->crtc_id;
          }
          drmModeFreeCrtc(crtc);
        }
      }
      drmModeFreeResources(res);
    }
    return id;
  }
};

TEST_P(VulkanDrmVkmsTurnPixels, ThePictureIsTurnedOnThePanel) {
  ASSERT_NE(backend_, nullptr);
  EXPECT_EQ(backend_->TurnedOnGpuForTest(), GetParam().gpu);
  const uint32_t w = backend_->width();
  const uint32_t h = backend_->height();

  FlutterBackingStoreConfig cfg{};
  cfg.struct_size = sizeof(FlutterBackingStoreConfig);
  cfg.size = FlutterSize{static_cast<double>(w), static_cast<double>(h)};
  FlutterBackingStore bs{};
  ASSERT_TRUE(backend_->CreateBackingStoreForTest(&cfg, &bs));
  ASSERT_TRUE(Paint(reinterpret_cast<VkImage>(bs.vulkan.image->image), w, h));

  FlutterLayer layer{};
  layer.struct_size = sizeof(FlutterLayer);
  layer.type = kFlutterLayerContentTypeBackingStore;
  layer.backing_store = &bs;
  layer.offset = FlutterPoint{0.0, 0.0};
  layer.size = cfg.size;
  const FlutterLayer* layers[] = {&layer};
  ASSERT_TRUE(backend_->PresentLayersForTest(layers, 1));
  backend_->CollectBackingStoreForTest(&bs);

  const drm::Device dev = drm::Device::from_fd(backend_->DrmFdForTest());
  const uint32_t crtc = ActiveCrtc(dev.fd());
  ASSERT_NE(crtc, 0u);
  auto shot = drm::capture::snapshot(dev, crtc);
  if (!shot) {
    // The capture maps the scanout buffer through its dma-buf, which a
    // hardware GPU's export into vkms need not allow. CPU-memory Vulkan
    // (lavapipe, all a CI runner has) does.
    GTEST_SKIP() << "the CRTC cannot be read back from this Vulkan device ("
                 << shot.error().message()
                 << "); VK_DRIVER_FILES=<lavapipe ICD> runs this case";
  }
  const drm::capture::Image& img = shot.value();
  if (const char* dir = std::getenv("IHS_TEST_CAPTURE_DIR"); dir != nullptr) {
    const std::string path = std::string(dir) + "/vk_turn_" +
                             std::to_string(GetParam().degrees) +
                             (GetParam().gpu ? "_gpu" : "_plane") + ".png";
    (void)drm::capture::write_png(img, path);
  }
  ASSERT_EQ(img.width(), card_.mode_w);
  ASSERT_EQ(img.height(), card_.mode_h);
  const auto at = [&img](uint32_t x, uint32_t y) {
    return img.pixels()[static_cast<size_t>(y) * img.width() + x] & 0x00FFFFFFu;
  };
  const uint32_t pw = img.width();
  const uint32_t ph = img.height();
  const auto want = PanelQuadrants(GetParam().degrees);
  EXPECT_EQ(at(pw / 4, ph / 4), want[0]) << "top-left";
  EXPECT_EQ(at(3 * pw / 4, ph / 4), want[1]) << "top-right";
  EXPECT_EQ(at(pw / 4, 3 * ph / 4), want[2]) << "bottom-left";
  EXPECT_EQ(at(3 * pw / 4, 3 * ph / 4), want[3]) << "bottom-right";
}

INSTANTIATE_TEST_SUITE_P(Paths,
                         VulkanDrmVkmsTurnPixels,
                         ::testing::Values(TurnCase{0, false},
                                           TurnCase{90, true},
                                           TurnCase{180, true},
                                           TurnCase{270, true}),
                         [](const ::testing::TestParamInfo<TurnCase>& info) {
                           return "Rotate" +
                                  std::to_string(info.param.degrees) +
                                  (info.param.gpu ? "Gpu" : "Plane");
                         });
#endif  // IHS_TEST_HAVE_CAPTURE

// The serial a flip event will report must already name this frame by the time
// the commit is in flight.
//
// OnFlipEvent reads c.presentation_serial to say which frame a flip showed.
// That serial used to be published after the commit returned, and every commit
// here is NONBLOCK -- so an event dispatched before the raster thread got back
// named serial-1, a frame already reported, while the frame on screen went
// unreported. The skew is permanent: each commit adds one serial and each event
// consumes one.
//
// on_commit_returned_ runs on the raster thread with the flip in flight, which
// is precisely where the event would read it. Asserting there needs no producer
// and no real flip -- the value at that instant is the whole question.
TEST_F(VulkanDrmVkms, TheSerialNamesThisFrameWhileItsCommitIsInFlight) {
  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";

  const uint64_t before = backend_->PresentationSerialForTest();
  ASSERT_GT(before, 0u) << "no serial was ever staged, so this case cannot run";

  uint64_t seen_in_flight = 0;
  int hook_runs = 0;
  backend_->on_commit_returned_ = [this, &seen_in_flight, &hook_runs] {
    ++hook_runs;
    seen_in_flight = backend_->PresentationSerialForTest();
  };
  const bool presented = PresentOneFrame();
  backend_->on_commit_returned_ = nullptr;
  ASSERT_TRUE(presented);
  ASSERT_EQ(hook_runs, 1) << "the hook never ran, so nothing was observed";

  EXPECT_EQ(seen_in_flight, before + 1)
      << "while this frame's commit was in flight the serial still named the "
         "previous frame, so a flip event dispatched then would report the "
         "wrong "
         "one -- and every later flip would too";
}

// A VT switch must be survivable: master goes away, comes back, and the display
// has to return.
//
// This backend registered no libseat pause/resume handlers at all -- it stored
// the session and never used it -- so it kept committing into a revoked fd, its
// layer sources kept fd-bound state a resume invalidates, and nothing
// re-established the mode on the way back. The EGL backend has had this since
// drm_backend.cc:319; this is the Vulkan half.
//
// Driven directly rather than through libseat: the fixture has no seat (the
// backend self-acquires master), and what matters is the state either side of
// the callbacks, not who invoked them.
TEST_F(VulkanDrmVkms, AVtSwitchLeavesTheBackendAbleToPresent) {
  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";
  ASSERT_TRUE(PresentOneFrame()) << "and a steady-state flip after it";
  const uint64_t before = backend_->PresentedFramesForTest();

  // Force it up rather than hoping the last flip's event has not landed yet:
  // otherwise the assertion below passes whether pause clears the latch or not.
  backend_->SetFlipPendingForTest(true);
  ASSERT_TRUE(backend_->FlipPendingForTest());

  backend_->OnSessionPaused();
  EXPECT_TRUE(backend_->SessionPaused());
  EXPECT_FALSE(backend_->FlipPendingForTest())
      << "no flip event is coming for a commit made before the revoke, so the "
         "latch it raised must not stand";

  backend_->OnSessionResumed(backend_->DrmFdForTest());
  EXPECT_FALSE(backend_->SessionPaused());
  EXPECT_FALSE(backend_->FlipPendingForTest());

  // The real assertion: frames again. Without a resume that puts first_commit
  // back, the next commit is a plain non-blocking flip against a CRTC whose
  // mode went away with master.
  EXPECT_TRUE(PresentOneFrame()) << "nothing presented after the switch back";
  EXPECT_GT(backend_->PresentedFramesForTest(), before)
      << "the backend returned true but committed nothing after resume";
}

// A quick switch away and back is over before a present that began ahead of it.
// The resume rebuilds the scene that present is committing, so it has to wait.
// on_commit_returned_ runs on the raster thread in the middle of the present.
TEST_F(VulkanDrmVkms, AResumeWaitsForThePresentUnderWay) {
  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";

  std::atomic<bool> resumed{false};
  bool resumed_inside = false;
  std::thread session;
  backend_->on_commit_returned_ = [&] {
    if (session.joinable()) {
      return;
    }
    session = std::thread([&] {
      backend_->OnSessionPaused();
      backend_->OnSessionResumed(backend_->DrmFdForTest());
      resumed.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    resumed_inside = resumed.load();
  };
  const bool presented = PresentOneFrame();
  backend_->on_commit_returned_ = nullptr;
  ASSERT_TRUE(session.joinable()) << "the hook never ran";
  session.join();
  EXPECT_TRUE(presented);
  EXPECT_FALSE(resumed_inside)
      << "the scene was rebuilt while a present was using it";
  EXPECT_TRUE(resumed.load());
  EXPECT_TRUE(PresentOneFrame()) << "nothing presented after the switch back";
}

// The kernel completes a flip that was in flight at the pause, and its event
// can be read only after the resume. It must not stand for a newer flip: the
// next commit would go too early and fail with EBUSY.
TEST_F(VulkanDrmVkms, AFlipEventFromBeforeThePauseReleasesNothing) {
  const auto now_ns = [] {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
  };
  ASSERT_TRUE(PresentOneFrame());
  const uint64_t before_pause = now_ns();
  backend_->OnSessionPaused();
  backend_->OnSessionResumed(backend_->DrmFdForTest());
  ASSERT_TRUE(PresentOneFrame()) << "the modeset that follows a resume";

  backend_->SetFlipPendingForTest(true);
  backend_->HandleFlipForTest(before_pause);
  EXPECT_TRUE(backend_->FlipPendingForTest())
      << "a flip from before the pause released the one in flight";
  backend_->HandleFlipForTest(now_ns());
  EXPECT_FALSE(backend_->FlipPendingForTest());
}

// #765: a refresh-only mode change is adopted. The platform thread latches it
// and the raster thread applies it at its next commit, which becomes a
// blocking modeset; the scanout buffers are untouched because the extent is.
class VulkanDrmVkmsModeChange : public VulkanDrmVkms {
 protected:
  // What the kernel says the CRTC is driving.
  [[nodiscard]] std::optional<drmModeModeInfo> KernelMode() const {
    drmModeCrtc* crtc = drmModeGetCrtc(backend_->DrmFdForTest(),
                                       backend_->ScanoutCrtcForTest());
    if (crtc == nullptr) {
      return std::nullopt;
    }
    std::optional<drmModeModeInfo> mode;
    if (crtc->mode_valid != 0) {
      mode = crtc->mode;
    }
    drmModeFreeCrtc(crtc);
    return mode;
  }

  // A mode with @p current's extent and a different period. One the connector
  // lists when it has one, since that is a timing the card will really drive.
  // vkms lists a single timing per extent and accepts any, so there a 1000/1001
  // variant is made up; a real card gets a made-up timing only when asked.
  [[nodiscard]] std::optional<drmModeModeInfo> ARefreshVariant(
      const drmModeModeInfo& current) const {
    const uint32_t current_ns =
        ModeRefreshPeriodNs(current.clock, current.htotal, current.vtotal);
    std::optional<drmModeModeInfo> found;
    if (drmModeConnector* conn = drmModeGetConnector(
            backend_->DrmFdForTest(), backend_->ScanoutConnectorForTest());
        conn != nullptr) {
      for (int m = 0; m < conn->count_modes && !found.has_value(); ++m) {
        const drmModeModeInfo& cand = conn->modes[m];
        if (cand.hdisplay == current.hdisplay &&
            cand.vdisplay == current.vdisplay &&
            (cand.flags & DRM_MODE_FLAG_INTERLACE) == 0 &&
            ModeRefreshPeriodNs(cand.clock, cand.htotal, cand.vtotal) !=
                current_ns) {
          found = cand;
        }
      }
      drmModeFreeConnector(conn);
    }
    // IHS_TEST_MADE_UP_TIMING=1 asks for it on a real card too: a panel with
    // one mode has nothing else to change to.
    const char* made_up = std::getenv("IHS_TEST_MADE_UP_TIMING");
    if (!found.has_value() &&
        (card_.is_vkms || (made_up != nullptr && *made_up == '1'))) {
      drmModeModeInfo made = current;
      made.clock = static_cast<uint32_t>(static_cast<uint64_t>(current.clock) *
                                         1000U / 1001U);
      found = made;
    }
    return found;
  }

  // A mode the connector lists at another extent.
  [[nodiscard]] std::optional<drmModeModeInfo> AModeOfADifferentExtent(
      const drmModeModeInfo& current) const {
    std::optional<drmModeModeInfo> found;
    if (drmModeConnector* conn = drmModeGetConnector(
            backend_->DrmFdForTest(), backend_->ScanoutConnectorForTest());
        conn != nullptr) {
      for (int m = 0; m < conn->count_modes && !found.has_value(); ++m) {
        if (conn->modes[m].hdisplay != current.hdisplay ||
            conn->modes[m].vdisplay != current.vdisplay) {
          found = conn->modes[m];
        }
      }
      drmModeFreeConnector(conn);
    }
    return found;
  }
};

TEST_F(VulkanDrmVkmsModeChange, ARefreshOnlyChangeIsAppliedOnTheNextPresent) {
  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";
  ASSERT_TRUE(PresentOneFrame()) << "and a steady-state flip after it";
  const drmModeModeInfo before = backend_->ScanoutModeForTest();
  const uint32_t before_ns = backend_->RefreshPeriodNs();
  const auto other = ARefreshVariant(before);
  if (!other.has_value()) {
    GTEST_SKIP() << "this connector lists one timing at " << before.hdisplay
                 << "x" << before.vdisplay << "; nothing to change to";
  }
  const uint32_t other_ns =
      ModeRefreshPeriodNs(other->clock, other->htotal, other->vtotal);
  ASSERT_NE(other_ns, before_ns);

  // Latched, not applied: the scene is the raster thread's. The reported
  // period moves at once, because the app re-reports the display right away.
  EXPECT_EQ(backend_->RequestModeChange(*other),
            VulkanDrmBackend::ModeDivergence::kRefresh);
  EXPECT_TRUE(backend_->ModeChangePendingForTest());
  EXPECT_EQ(backend_->RefreshPeriodNs(), other_ns);
  {
    const auto still = KernelMode();
    ASSERT_TRUE(still.has_value());
    EXPECT_EQ(still->clock, before.clock) << "applied off the raster thread";
  }

  const uint32_t w = backend_->width();
  const uint32_t h = backend_->height();
  ASSERT_TRUE(PresentOneFrame()) << "the present carrying the modeset failed";
  EXPECT_FALSE(backend_->ModeChangePendingForTest());
  EXPECT_EQ(backend_->RefreshPeriodNs(), other_ns)
      << "the engine would be paced to the old timing";
  EXPECT_EQ(backend_->width(), w);
  EXPECT_EQ(backend_->height(), h);

  // Not just our bookkeeping: the CRTC itself.
  const auto kernel = KernelMode();
  ASSERT_TRUE(kernel.has_value());
  EXPECT_EQ(kernel->clock, other->clock);
  EXPECT_EQ(kernel->htotal, other->htotal);
  EXPECT_EQ(kernel->vtotal, other->vtotal);
  EXPECT_EQ(kernel->hdisplay, before.hdisplay);
  EXPECT_EQ(kernel->vdisplay, before.vdisplay);

  // And frames keep coming: flips after the modeset complete, so the latch
  // the modeset commit must not raise is not standing.
  const uint64_t presented = backend_->PresentedFramesForTest();
  for (int i = 0; i < 6; ++i) {
    EXPECT_TRUE(PresentOneFrame()) << "frame " << i << " after the change";
  }
  EXPECT_GE(backend_->PresentedFramesForTest(), presented + 6);
}

// There and back again, several times: each change is a rebind of the same
// scene, so anything it leaks or leaves stale shows up on a later round.
TEST_F(VulkanDrmVkmsModeChange, TheTimingCanChangeBackAndForth) {
  ASSERT_TRUE(PresentOneFrame());
  const drmModeModeInfo first = backend_->ScanoutModeForTest();
  const auto other = ARefreshVariant(first);
  if (!other.has_value()) {
    GTEST_SKIP() << "this connector lists one timing at this extent";
  }
  for (int round = 0; round < 6; ++round) {
    const drmModeModeInfo& want = (round % 2 == 0) ? *other : first;
    ASSERT_EQ(backend_->RequestModeChange(want),
              VulkanDrmBackend::ModeDivergence::kRefresh)
        << "round " << round;
    ASSERT_TRUE(PresentOneFrame()) << "round " << round;
    ASSERT_TRUE(PresentOneFrame()) << "round " << round;
    const auto kernel = KernelMode();
    ASSERT_TRUE(kernel.has_value());
    EXPECT_EQ(kernel->clock, want.clock) << "round " << round;
    EXPECT_EQ(kernel->vtotal, want.vtotal) << "round " << round;
  }
}

// A uevent storm asks for the same mode over and over. Only the first is a
// change, whether or not the raster thread has got to it yet.
TEST_F(VulkanDrmVkmsModeChange, AskingAgainForTheSameModeIsNoChange) {
  ASSERT_TRUE(PresentOneFrame());
  const auto other = ARefreshVariant(backend_->ScanoutModeForTest());
  if (!other.has_value()) {
    GTEST_SKIP() << "this connector lists one timing at this extent";
  }
  ASSERT_EQ(backend_->RequestModeChange(*other),
            VulkanDrmBackend::ModeDivergence::kRefresh);
  EXPECT_EQ(backend_->RequestModeChange(*other),
            VulkanDrmBackend::ModeDivergence::kNone)
      << "still latched, and asked for again";
  ASSERT_TRUE(PresentOneFrame());
  EXPECT_EQ(backend_->RequestModeChange(*other),
            VulkanDrmBackend::ModeDivergence::kNone)
      << "applied, and asked for again";
  EXPECT_FALSE(backend_->ModeChangePendingForTest());
}

// Changed and changed back before a frame went out: the commit applies the
// last one asked for, and that is the mode already on the CRTC.
TEST_F(VulkanDrmVkmsModeChange, TheLastModeAskedForIsTheOneApplied) {
  ASSERT_TRUE(PresentOneFrame());
  const drmModeModeInfo first = backend_->ScanoutModeForTest();
  const auto other = ARefreshVariant(first);
  if (!other.has_value()) {
    GTEST_SKIP() << "this connector lists one timing at this extent";
  }
  ASSERT_EQ(backend_->RequestModeChange(*other),
            VulkanDrmBackend::ModeDivergence::kRefresh);
  ASSERT_EQ(backend_->RequestModeChange(first),
            VulkanDrmBackend::ModeDivergence::kRefresh);
  ASSERT_TRUE(PresentOneFrame());
  EXPECT_EQ(backend_->RefreshPeriodNs(),
            ModeRefreshPeriodNs(first.clock, first.htotal, first.vtotal));
  const auto kernel = KernelMode();
  ASSERT_TRUE(kernel.has_value());
  EXPECT_EQ(kernel->clock, first.clock);
  EXPECT_TRUE(PresentOneFrame());
}

// Another resolution: the view is resized at once, frames still drawn at the
// old size are dropped, and the first one at the new size brings the mode in.
TEST_F(VulkanDrmVkmsModeChange, ANewExtentIsAdoptedWithTheFirstFrameAtIt) {
  ASSERT_TRUE(PresentOneFrame());
  ASSERT_TRUE(PresentOneFrame());
  const drmModeModeInfo before = backend_->ScanoutModeForTest();
  const auto other = AModeOfADifferentExtent(before);
  if (!other.has_value()) {
    GTEST_SKIP() << "this connector offers one extent";
  }
  for (const drmModeModeInfo& want : {*other, before, *other}) {
    const drmModeModeInfo from = backend_->ScanoutModeForTest();
    ASSERT_EQ(backend_->RequestModeChange(want),
              VulkanDrmBackend::ModeDivergence::kExtent);
    EXPECT_EQ(backend_->width(), want.hdisplay);
    EXPECT_EQ(backend_->height(), want.vdisplay);
    const auto size = backend_->PhysicalSize();
    ASSERT_TRUE(size.has_value());
    EXPECT_EQ(size->width_px, want.hdisplay);
    EXPECT_EQ(size->height_px, want.vdisplay);

    const uint64_t presented = backend_->PresentedFramesForTest();
    EXPECT_TRUE(PresentOneFrameAt(from.hdisplay, from.vdisplay))
        << "a dropped frame is not an error";
    EXPECT_EQ(backend_->PresentedFramesForTest(), presented);
    EXPECT_TRUE(backend_->ModeChangePendingForTest());

    for (int i = 0; i < 4; ++i) {
      ASSERT_TRUE(PresentOneFrameAt(want.hdisplay, want.vdisplay)) << i;
    }
    EXPECT_EQ(backend_->PresentedFramesForTest(), presented + 4);
    const auto kernel = KernelMode();
    ASSERT_TRUE(kernel.has_value());
    EXPECT_EQ(kernel->hdisplay, want.hdisplay);
    EXPECT_EQ(kernel->vdisplay, want.vdisplay);
  }
}

// The same where the engine draws into the root surface.
TEST_F(VulkanDrmVkmsModeChange, ANewExtentIsAdoptedOnTheRootSurfacePath) {
  const auto present_root = [](const uint32_t w, const uint32_t h) {
    FlutterFrameInfo info{};
    info.struct_size = sizeof(FlutterFrameInfo);
    info.size = FlutterUIntSize{w, h};
    const FlutterVulkanImage image =
        VulkanDrmBackend::GetNextImageForTest(&info);
    return image.image != 0 && VulkanDrmBackend::PresentImageForTest(&image);
  };
  const drmModeModeInfo before = backend_->ScanoutModeForTest();
  ASSERT_TRUE(present_root(before.hdisplay, before.vdisplay));
  const auto other = AModeOfADifferentExtent(before);
  if (!other.has_value()) {
    GTEST_SKIP() << "this connector offers one extent";
  }
  ASSERT_EQ(backend_->RequestModeChange(*other),
            VulkanDrmBackend::ModeDivergence::kExtent);
  EXPECT_TRUE(present_root(before.hdisplay, before.vdisplay));
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(present_root(other->hdisplay, other->vdisplay)) << i;
  }
  const auto kernel = KernelMode();
  ASSERT_TRUE(kernel.has_value());
  EXPECT_EQ(kernel->hdisplay, other->hdisplay);
  EXPECT_EQ(kernel->vdisplay, other->vdisplay);
}

// One the display refuses: back to the resolution it had, and the view is told.
TEST_F(VulkanDrmVkmsModeChange, ARefusedExtentGoesBackToTheOldOne) {
  if (!card_.is_vkms) {
    GTEST_SKIP() << "no made-up timings on a real card";
  }
  ASSERT_TRUE(PresentOneFrame());
  const drmModeModeInfo before = backend_->ScanoutModeForTest();
  int told = 0;
  backend_->SetExtentRevertedHandler([&told] { ++told; });
  drmModeModeInfo bad = before;
  bad.hdisplay = static_cast<uint16_t>(before.hdisplay / 2);
  bad.vdisplay = static_cast<uint16_t>(before.vdisplay / 2);
  bad.htotal = 1;
  ASSERT_EQ(backend_->RequestModeChange(bad),
            VulkanDrmBackend::ModeDivergence::kExtent);
  EXPECT_FALSE(PresentOneFrameAt(bad.hdisplay, bad.vdisplay));
  EXPECT_EQ(told, 1);
  EXPECT_EQ(backend_->width(), before.hdisplay);
  EXPECT_EQ(backend_->height(), before.vdisplay);

  const uint64_t presented = backend_->PresentedFramesForTest();
  EXPECT_TRUE(PresentOneFrameAt(bad.hdisplay, bad.vdisplay)) << "dropped";
  EXPECT_EQ(backend_->PresentedFramesForTest(), presented);
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(PresentOneFrame()) << i;
  }
  EXPECT_EQ(backend_->PresentedFramesForTest(), presented + 3);
  EXPECT_EQ(told, 1);
  const auto kernel = KernelMode();
  ASSERT_TRUE(kernel.has_value());
  EXPECT_EQ(kernel->hdisplay, before.hdisplay);
}

// A timing the display refuses must not be the end of the picture: the
// modeset fails, the scene goes back to the mode still on the CRTC, and the
// next present is shown. The mode asked for is one the kernel's own validation
// rejects, so no panel is ever driven at it; a real card still only gets it
// when made-up timings were asked for.
TEST_F(VulkanDrmVkmsModeChange, ARefusedTimingGoesBackToTheOldOne) {
  const char* made_up = std::getenv("IHS_TEST_MADE_UP_TIMING");
  if (!card_.is_vkms && (made_up == nullptr || *made_up != '1')) {
    GTEST_SKIP() << "no made-up timings on a real card";
  }
  ASSERT_TRUE(PresentOneFrame());
  ASSERT_TRUE(PresentOneFrame());
  const drmModeModeInfo before = backend_->ScanoutModeForTest();
  // Same extent, different period, and not a mode at all: the sync pulse ends
  // after the line does, which the kernel's basic validation rejects.
  drmModeModeInfo bad = before;
  bad.clock = before.clock / 2;
  bad.hsync_end = static_cast<uint16_t>(before.htotal + 8);
  ASSERT_EQ(backend_->RequestModeChange(bad),
            VulkanDrmBackend::ModeDivergence::kRefresh);
  EXPECT_FALSE(PresentOneFrame()) << "the kernel took a mode it should refuse";
  EXPECT_FALSE(backend_->ModeChangePendingForTest());

  EXPECT_TRUE(PresentOneFrame()) << "nothing presented after the refusal";
  EXPECT_TRUE(PresentOneFrame());
  const drmModeModeInfo after = backend_->ScanoutModeForTest();
  EXPECT_EQ(after.clock, before.clock);
  EXPECT_EQ(backend_->RefreshPeriodNs(),
            ModeRefreshPeriodNs(before.clock, before.htotal, before.vtotal));
  const auto kernel = KernelMode();
  ASSERT_TRUE(kernel.has_value());
  EXPECT_EQ(kernel->clock, before.clock);
}

// The connector still lists the mode we picked, so the re-resolve the app
// runs on a hotplug finds nothing to do.
TEST_F(VulkanDrmVkmsModeChange, AnUnchangedConnectorAdoptsNothing) {
  ASSERT_TRUE(PresentOneFrame());
  const uint32_t before_ns = backend_->RefreshPeriodNs();
  EXPECT_FALSE(backend_->OnOutputReconfigured());
  EXPECT_FALSE(backend_->ModeChangePendingForTest());
  EXPECT_EQ(backend_->RefreshPeriodNs(), before_ns);
}

// A change latched across a VT switch is still applied: resume re-modesets
// anyway, and it must do so with the new mode rather than drop it.
TEST_F(VulkanDrmVkmsModeChange, AChangeLatchedAcrossAVtSwitchIsStillApplied) {
  ASSERT_TRUE(PresentOneFrame());
  const auto other = ARefreshVariant(backend_->ScanoutModeForTest());
  if (!other.has_value()) {
    GTEST_SKIP() << "this connector lists one timing at this extent";
  }
  backend_->OnSessionPaused();
  ASSERT_EQ(backend_->RequestModeChange(*other),
            VulkanDrmBackend::ModeDivergence::kRefresh);
  backend_->OnSessionResumed(backend_->DrmFdForTest());
  ASSERT_TRUE(PresentOneFrame());
  EXPECT_FALSE(backend_->ModeChangePendingForTest());
  const auto kernel = KernelMode();
  ASSERT_TRUE(kernel.has_value());
  EXPECT_EQ(kernel->clock, other->clock);
  EXPECT_TRUE(PresentOneFrame());
}

// Resume has to release the plane-layer path's slots too, not just the
// single-plane indexes.
//
// The plane path tracks its live stores in plane_scanning_slots and
// plane_pending_slots rather than scanning_slot/pending_slot, and
// AcquireScanoutSlot excludes all four when hunting for a reusable slot.
// Resume used to clear only the two indexes, so after a VT switch the plane
// lists still reserved slots nothing was scanning out -- with the ring full,
// every CreateBackingStoreImpl afterwards failed with "scanout ring
// exhausted" rather than reusing a released buffer.
//
// The lists are seeded directly: what is under test is the clearing, not the
// plane path that fills them, and the fixture's vkms has no second plane to
// commit a real plane frame onto.
TEST_F(VulkanDrmVkms, AVtSwitchReleasesThePlaneLayerSlots) {
  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";

  backend_->SetPlaneSlotsHeldForTest(3, 2);
  ASSERT_EQ(backend_->PlaneSlotsHeldForTest(), 5U)
      << "the fixture did not take the seeded slots";

  backend_->OnSessionPaused();
  backend_->OnSessionResumed(backend_->DrmFdForTest());

  EXPECT_EQ(backend_->PlaneSlotsHeldForTest(), 0U)
      << "master loss ended that scanout, so resume must hand the slots back; "
         "left populated they reserve buffers nothing is using";
  EXPECT_TRUE(PresentOneFrame()) << "nothing presented after the switch back";
}

// ─── Stall detector (#660) ─────────────────────────────────────────────────
//
// The EGL backend got this in #659; this one can stall the same way and was
// not covered. A parked baton means Flutter is waiting for the flip event of
// the commit in flight. If that event is lost the baton never comes back, no
// frame is built, and because no frame is built the present path -- and so its
// own 100 ms spin guard -- never runs again. The display stops until a VT
// switch. The detector watches from the task runner's io_context, which is
// alive exactly then.
//
// Two ticks with no progress is the signal, so one tick must not fire: a baton
// parked for less than the threshold is just a frame in flight.
TEST_F(VulkanDrmVkms, AStalledFlipIsRecoveredNotWaitedOnForever) {
  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";

  // Delivery needs a runner: PostOnVsync marshals onto it, and without one the
  // provider leaves the baton parked whatever the detector decides. Wired on
  // the provider directly rather than through SetPlatformTaskRunner, which
  // would also start the real timer on an io_context nothing here runs.
  FLUTTER_API_SYMBOL(FlutterEngine) no_engine{nullptr};
  TaskRunner runner("vk-stall-test", no_engine);
  backend_->VsyncForTest().SetEngine(nullptr, &runner);

  // The state the detector exists for: a commit in flight whose event will
  // never arrive, and Flutter waiting on it. Both latches, because that is
  // what a real commit raises.
  backend_->SetFlipPendingForTest(true);
  backend_->VsyncForTest().SetSourcePending(true);
  backend_->VsyncForTest().SubmitBaton(nullptr, 0x6060);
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
}

// A frame can take the GPU longer than the 100 ms a present waits for the flip
// before it. That flip is not due until the GPU is done, so a commit then would
// be refused with EBUSY and the new frame lost.
TEST_F(VulkanDrmVkms, APresentWaitsWhileTheGpuDrawsTheFrameBefore) {
  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";
  ASSERT_TRUE(PresentOneFrame());
  for (int i = 0; i < 100 && backend_->FlipPendingForTest(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_FALSE(backend_->FlipPendingForTest());

  // An empty pipe polls like a fence that has yet to signal.
  std::array<int, 2> fds{};
  ASSERT_EQ(::pipe(fds.data()), 0);
  backend_->SetFlipFenceForTest(fds[0]);
  backend_->SetFlipPendingForTest(true);
  constexpr auto kDraws = std::chrono::milliseconds(350);
  const auto start = std::chrono::steady_clock::now();
  std::thread flip([&] {
    std::this_thread::sleep_for(kDraws);
    backend_->SetFlipPendingForTest(false);
  });
  EXPECT_TRUE(PresentOneFrame());
  EXPECT_GE(std::chrono::steady_clock::now() - start, kDraws)
      << "the present went ahead of a flip that was still to come";
  flip.join();
  ::close(fds[0]);
  ::close(fds[1]);
}

// Nor does the next frame's start wait for that flip: the two would never
// overlap, and a frame a little over a refresh long would cost two. With the
// GPU done the flip is near, and answers the request.
TEST_F(VulkanDrmVkms, AFrameStartsWhileTheGpuDrawsTheOneBefore) {
  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";
  FLUTTER_API_SYMBOL(FlutterEngine) no_engine{nullptr};
  TaskRunner runner("vk-start-drawing-test", no_engine);
  backend_->VsyncForTest().SetEngine(nullptr, &runner);

  std::array<int, 2> fds{};
  ASSERT_EQ(::pipe(fds.data()), 0);
  backend_->SetFlipFenceForTest(fds[0]);
  backend_->SetFlipPendingForTest(true);
  backend_->VsyncForTest().SetSourcePending(true);
  backend_->VsyncForTest().SubmitBaton(nullptr, 0x6363);
  EXPECT_FALSE(backend_->VsyncForTest().HasParkedBaton());

  ASSERT_EQ(::write(fds[1], "x", 1), 1);
  backend_->VsyncForTest().SubmitBaton(nullptr, 0x6364);
  EXPECT_TRUE(backend_->VsyncForTest().HasParkedBaton());

  backend_->SetFlipPendingForTest(false);
  backend_->VsyncForTest().SetSourcePending(false);
  backend_->VsyncForTest().Stop();
  ::close(fds[0]);
  ::close(fds[1]);
}

// Nor is it a stall, however many ticks the GPU needs. Once it is done the flip
// gets a whole tick, and only then counts as lost.
TEST_F(VulkanDrmVkms, AFrameTheGpuStillDrawsIsNotAStall) {
  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";
  FLUTTER_API_SYMBOL(FlutterEngine) no_engine{nullptr};
  TaskRunner runner("vk-stall-drawing-test", no_engine);
  backend_->VsyncForTest().SetEngine(nullptr, &runner);

  // A request made while the GPU draws is not parked for the flip, so this one
  // comes before.
  backend_->SetFlipPendingForTest(true);
  backend_->VsyncForTest().SetSourcePending(true);
  backend_->VsyncForTest().SubmitBaton(nullptr, 0x6363);
  ASSERT_TRUE(backend_->VsyncForTest().HasParkedBaton());
  std::array<int, 2> fds{};
  ASSERT_EQ(::pipe(fds.data()), 0);
  backend_->SetFlipFenceForTest(fds[0]);

  const uint64_t before = backend_->StallRecoveriesForTest();
  for (int i = 0; i < 4; ++i) {
    backend_->CheckForStallForTest();
  }
  EXPECT_TRUE(backend_->FlipPendingForTest());
  EXPECT_EQ(backend_->StallRecoveriesForTest(), before);

  // Readable, as a fence that has signaled is.
  ASSERT_EQ(::write(fds[1], "x", 1), 1);
  backend_->CheckForStallForTest();
  EXPECT_EQ(backend_->StallRecoveriesForTest(), before);
  backend_->CheckForStallForTest();
  EXPECT_FALSE(backend_->FlipPendingForTest());
  EXPECT_EQ(backend_->StallRecoveriesForTest(), before + 1);
  ::close(fds[0]);
  ::close(fds[1]);
}

// With the frame drawn and still no event, the event is lost: go on.
TEST_F(VulkanDrmVkms, APresentDoesNotWaitForAnEventThatIsLost) {
  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";
  backend_->SetFlipFenceForTest(-1);
  backend_->SetFlipPendingForTest(true);
  const auto start = std::chrono::steady_clock::now();
  EXPECT_TRUE(PresentOneFrame());
  const auto took = std::chrono::steady_clock::now() - start;
  EXPECT_GE(took, std::chrono::milliseconds(100));
  EXPECT_LT(took, std::chrono::seconds(2));
}

// The trap this backend adds over the EGL one: it mirrors its latch into the
// provider, and SubmitBaton gates on the provider's copy. Clearing only
// flip_pending hands *this* baton back and parks the next one forever -- a
// recovery that looks right in the log and leaves the display just as stuck.
// So the assertion is about the frame after the recovery, not the recovery.
TEST_F(VulkanDrmVkms, RecoveryClearsTheProviderLatchNotJustTheBackendOne) {
  ASSERT_TRUE(PresentOneFrame());

  FLUTTER_API_SYMBOL(FlutterEngine) no_engine{nullptr};
  TaskRunner runner("vk-stall-mirror-test", no_engine);
  backend_->VsyncForTest().SetEngine(nullptr, &runner);

  backend_->SetFlipPendingForTest(true);
  backend_->VsyncForTest().SetSourcePending(true);
  backend_->VsyncForTest().SubmitBaton(nullptr, 0x6161);
  ASSERT_TRUE(backend_->VsyncForTest().HasParkedBaton());

  backend_->CheckForStallForTest();
  backend_->CheckForStallForTest();
  ASSERT_EQ(backend_->StallRecoveriesForTest(), 1u)
      << "no recovery happened, so there is nothing to check here";

  // Flutter asks for the next frame. If the provider latch survived the
  // recovery this parks and the display is stalled again, one baton later.
  // Paced, a request in the refresh the recovery handed a baton out in waits
  // for the next vblank, so give it a few refreshes.
  backend_->VsyncForTest().SubmitBaton(nullptr, 0x6262);
  for (int i = 0; i < 100 && backend_->VsyncForTest().HasParkedBaton(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_FALSE(backend_->VsyncForTest().HasParkedBaton())
      << "the next baton parked, so the recovery cleared the backend latch and "
         "left the provider one up -- the display is still stalled";
}

// The other half: a display that is merely busy must never be recovered. Flip
// events advancing between ticks is progress, however long a baton has been
// parked. This is also what rules out keying on the commit counter, which
// advances during the stall itself.
TEST_F(VulkanDrmVkms, AFlipInFlightIsNotMistakenForAStall) {
  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";

  const uint64_t before = backend_->StallRecoveriesForTest();
  const uint64_t flips_before = backend_->FlipsHandledForTest();
  for (int i = 0; i < 4; ++i) {
    backend_->CheckForStallForTest();
    ASSERT_TRUE(PresentOneFrame()) << "frame " << i;
  }
  EXPECT_EQ(backend_->StallRecoveriesForTest(), before)
      << "flips were advancing the whole time; nothing was stalled";
  EXPECT_GT(backend_->FlipsHandledForTest(), flips_before)
      << "no flip event was counted, so the progress signal the detector reads "
         "is dead and the case above passed for the wrong reason";
}

// A revoked session looks exactly like a lost flip event -- a baton parked, the
// latch up, no events coming -- and must not be reported as one.
TEST_F(VulkanDrmVkms, APausedSessionIsNotReportedAsAStall) {
  ASSERT_TRUE(PresentOneFrame());

  FLUTTER_API_SYMBOL(FlutterEngine) no_engine{nullptr};
  TaskRunner runner("vk-stall-pause-test", no_engine);
  backend_->VsyncForTest().SetEngine(nullptr, &runner);

  const uint64_t before = backend_->StallRecoveriesForTest();
  backend_->OnSessionPaused();
  // Put the latch back: OnSessionPaused drops it, and the case being guarded
  // is a commit whose event the revoke ate.
  backend_->SetFlipPendingForTest(true);
  backend_->VsyncForTest().SetSourcePending(true);
  backend_->VsyncForTest().SubmitBaton(nullptr, 0x6363);
  ASSERT_TRUE(backend_->VsyncForTest().HasParkedBaton())
      << "no baton parked, so there is no stall to mistake this for";

  for (int i = 0; i < 4; ++i) {
    backend_->CheckForStallForTest();
  }
  EXPECT_EQ(backend_->StallRecoveriesForTest(), before)
      << "a VT switch-out was reported as a lost flip event";
  EXPECT_TRUE(backend_->FlipPendingForTest())
      << "the latch is the resume's to clear while the session is revoked";

  backend_->OnSessionResumed(backend_->DrmFdForTest());
  EXPECT_FALSE(backend_->SessionPaused());
}

// What a plugin on the shared device gates its entry points on: the version
// usable on the device, which is not the physical device's own when the
// instance asked for less, and the instance extensions it may rely on.
TEST_F(VulkanDrmVkms, TheVulkanContextReportsTheUsableVersion) {
  BackendVulkanContext vk{};
  ASSERT_TRUE(backend_->GetVulkanContext(&vk));
  ASSERT_NE(vk.get_instance_proc_addr, nullptr);
  auto gipa =
      reinterpret_cast<PFN_vkGetInstanceProcAddr>(vk.get_instance_proc_addr);
  auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(
      static_cast<VkInstance>(vk.instance), "vkGetPhysicalDeviceProperties"));
  ASSERT_NE(props, nullptr);
  VkPhysicalDeviceProperties p{};
  props(static_cast<VkPhysicalDevice>(vk.physical_device), &p);

  EXPECT_NE(vk.api_version, 0u) << "the version went unreported";
  EXPECT_EQ(vk.api_version, std::min(p.apiVersion, VK_API_VERSION_1_1))
      << "the reported version is not the lower of the instance's and the "
         "physical device's";
  // This backend enables instance extensions only for validation or a
  // surface, so the list may be empty; what is listed must be there.
  if (vk.instance_extension_count > 0) {
    ASSERT_NE(vk.instance_extensions, nullptr);
  }
  for (size_t i = 0; i < vk.instance_extension_count; ++i) {
    EXPECT_NE(vk.instance_extensions[i], nullptr) << "entry " << i;
  }
}

#if BUILD_COMPOSITOR
// How long a deferred free may take to be reaped by presents. Generous: vkms
// here is rendered on the CPU, so a loaded machine slows every present, and a
// count of presents is not a bound on time. The free's counter is shared with
// it rather than borrowed from the test's stack, because a free the test gave
// up on still runs, at teardown -- and wrote through a dangling reference.
constexpr auto kReapWait = std::chrono::seconds(2);

// A platform view's imports are freed on the raster thread between frames,
// never on the thread that asks: the raster thread may be recording a frame
// that binds them (it crashed in vkCreateImageView when the free ran at once).
TEST_F(VulkanDrmVkms, ADeferredFreeWaitsForLaterPresents) {
  ASSERT_TRUE(PresentOneFrame()) << "the first present is the blocking modeset";
  const auto runs = std::make_shared<std::atomic<int>>(0);
  backend_->ScheduleDeferredDestroy([runs] { runs->fetch_add(1); });
  EXPECT_EQ(runs->load(), 0) << "the free ran on the caller's thread at once";
  int presents = 0;
  const auto deadline = std::chrono::steady_clock::now() + kReapWait;
  while (runs->load() == 0 && std::chrono::steady_clock::now() < deadline) {
    ASSERT_TRUE(PresentOneFrame());
    ++presents;
  }
  EXPECT_EQ(runs->load(), 1);
  EXPECT_GE(presents, 2) << "freed at the very next present: no margin for a "
                            "frame still in flight";
}

// The same margin on the root-surface path, which presents through
// present_image instead of present_layers: --drm-compositor gl, or Impeller
// without planes.
TEST_F(VulkanDrmVkms, ADeferredFreeIsReapedOnTheRootSurfacePath) {
  FlutterFrameInfo info{};
  info.struct_size = sizeof(FlutterFrameInfo);
  info.size = FlutterUIntSize{card_.mode_w, card_.mode_h};
  auto present_root = [&] {
    const FlutterVulkanImage image =
        VulkanDrmBackend::GetNextImageForTest(&info);
    return image.image != 0 && VulkanDrmBackend::PresentImageForTest(&image);
  };
  ASSERT_TRUE(present_root()) << "the first present is the blocking modeset";
  const auto runs = std::make_shared<std::atomic<int>>(0);
  backend_->ScheduleDeferredDestroy([runs] { runs->fetch_add(1); });
  int presents = 0;
  const auto deadline = std::chrono::steady_clock::now() + kReapWait;
  while (runs->load() == 0 && std::chrono::steady_clock::now() < deadline) {
    ASSERT_TRUE(present_root());
    ++presents;
  }
  EXPECT_EQ(runs->load(), 1) << presents
                             << " root-surface presents and the "
                                "free never ran: only teardown would have "
                                "freed it";
  EXPECT_GE(presents, 2);
}

// One a present never reaped still runs, once the device is idle.
TEST_F(VulkanDrmVkms, AnUnreapedDeferredFreeRunsAtTeardown) {
  const auto runs = std::make_shared<std::atomic<int>>(0);
  backend_->ScheduleDeferredDestroy([runs] { runs->fetch_add(1); });
  EXPECT_EQ(runs->load(), 0);
  backend_.reset();
  EXPECT_EQ(runs->load(), 1);
}
#endif

#if BUILD_COMPOSITOR
namespace {

// Fds this process has open on the dma-buf @ino.
int FdsOn(const ino_t ino) {
  int n = 0;
  DIR* d = opendir("/proc/self/fd");
  while (dirent* e = d != nullptr ? readdir(d) : nullptr) {
    struct stat st{};
    const std::string path = std::string("/proc/self/fd/") + e->d_name;
    if (stat(path.c_str(), &st) == 0 && st.st_ino == ino) {
      ++n;
    }
  }
  if (d != nullptr) {
    closedir(d);
  }
  return n;
}

// A LINEAR XRGB8888 buffer on the card, submitted the way a producer that pools
// its buffers submits it to each view: a fresh fd every time.
class PooledBuffer {
 public:
  bool Create(const int drm_fd, const uint32_t w, const uint32_t h) {
    gbm_ = gbm_create_device(drm_fd);
    if (gbm_ == nullptr) {
      return false;
    }
    bo_ = gbm_bo_create(gbm_, w, h, GBM_FORMAT_XRGB8888,
                        GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING);
    if (bo_ == nullptr) {
      return false;
    }
    // Read-write: every later fd is the same file with the first one's mode.
    // Mesa 25's gbm exports read-only, and lavapipe maps an import to write.
    int fd = -1;
    drmPrimeHandleToFD(drm_fd, gbm_bo_get_handle(bo_).u32,
                       DRM_CLOEXEC | DRM_RDWR, &fd);
    struct stat st{};
    if (fd < 0 || fstat(fd, &st) != 0) {
      return false;
    }
    ino_ = st.st_ino;
    close(fd);
    return true;
  }
  ~PooledBuffer() {
    if (bo_ != nullptr) {
      gbm_bo_destroy(bo_);
    }
    if (gbm_ != nullptr) {
      gbm_device_destroy(gbm_);
    }
  }
  [[nodiscard]] IhsFrame Frame() const {
    IhsFrame f{};
    f.struct_size = sizeof(f);
    f.format.fourcc = DRM_FORMAT_XRGB8888;
    f.format.modifier = DRM_FORMAT_MOD_LINEAR;
    f.width = gbm_bo_get_width(bo_);
    f.height = gbm_bo_get_height(bo_);
    f.plane_count = 1;
    f.plane_fd[0] = gbm_bo_get_fd(bo_);
    f.plane_stride[0] = gbm_bo_get_stride(bo_);
    return f;
  }
  [[nodiscard]] ino_t ino() const { return ino_; }

 private:
  gbm_device* gbm_{nullptr};
  gbm_bo* bo_{nullptr};
  ino_t ino_{0};
};

}  // namespace

// A producer that pools its buffers submits the same dma-bufs to its next
// view. The import a closed view freed comes back rather than being made
// again, and draining the pool frees it.
TEST_F(VulkanDrmVkms, AFreedImportIsReusedForTheSameDmabuf) {
  BackendVulkanContext vk{};
  ASSERT_TRUE(backend_->GetVulkanContext(&vk));
  DmabufVulkanImporter importer;
  ASSERT_TRUE(importer.Init(static_cast<VkInstance>(vk.instance),
                            static_cast<VkPhysicalDevice>(vk.physical_device),
                            static_cast<VkDevice>(vk.device),
                            vk.get_instance_proc_addr));
  PooledBuffer buffer;
  ASSERT_TRUE(buffer.Create(backend_->DrmFdForTest(), 64, 64));
  const int base = FdsOn(buffer.ino());

  DmabufVulkanImporter::ImportedImage first;
  IhsFrame frame = buffer.Frame();
  if (!importer.Import(frame, &first)) {
    close(frame.plane_fd[0]);
    GTEST_SKIP() << "this device does not import a LINEAR dma-buf";
  }
  const VkImage image = first.image;
  // What an import holds is the driver's business: one fd, or two on lavapipe.
  const int imported = FdsOn(buffer.ino());
  importer.Destroy(&first);
  EXPECT_EQ(importer.Pooled(), 1u);

  DmabufVulkanImporter::ImportedImage second;
  ASSERT_TRUE(importer.Import(buffer.Frame(), &second));
  EXPECT_EQ(second.image, image) << "imported again rather than reused";
  EXPECT_EQ(importer.Pooled(), 0u);
  EXPECT_EQ(FdsOn(buffer.ino()), imported)
      << "the submitted fd was kept beside the pooled import";

  importer.Destroy(&second);
  importer.DrainPool();
  EXPECT_EQ(importer.Pooled(), 0u);
  EXPECT_EQ(FdsOn(buffer.ino()), base) << "the drained import kept its fd";

  // Drained: a free is a free until the next Init.
  DmabufVulkanImporter::ImportedImage third;
  ASSERT_TRUE(importer.Import(buffer.Frame(), &third));
  importer.Destroy(&third);
  EXPECT_EQ(importer.Pooled(), 0u);
  EXPECT_EQ(FdsOn(buffer.ino()), base);
}

// Another layout of the same dma-buf is another image, and the pool is bounded.
TEST_F(VulkanDrmVkms, ThePoolMatchesTheLayoutAndStaysBounded) {
  BackendVulkanContext vk{};
  ASSERT_TRUE(backend_->GetVulkanContext(&vk));
  DmabufVulkanImporter importer;
  ASSERT_TRUE(importer.Init(static_cast<VkInstance>(vk.instance),
                            static_cast<VkPhysicalDevice>(vk.physical_device),
                            static_cast<VkDevice>(vk.device),
                            vk.get_instance_proc_addr));
  PooledBuffer buffer;
  ASSERT_TRUE(buffer.Create(backend_->DrmFdForTest(), 64, 64));

  DmabufVulkanImporter::ImportedImage full;
  IhsFrame frame = buffer.Frame();
  if (!importer.Import(frame, &full)) {
    close(frame.plane_fd[0]);
    GTEST_SKIP() << "this device does not import a LINEAR dma-buf";
  }
  importer.Destroy(&full);
  IhsFrame cropped = buffer.Frame();
  cropped.width = 32;
  DmabufVulkanImporter::ImportedImage part;
  ASSERT_TRUE(importer.Import(cropped, &part));
  EXPECT_EQ(part.width, 32u) << "handed back the 64-wide import";
  EXPECT_EQ(importer.Pooled(), 1u);
  importer.Destroy(&part);

  std::vector<std::unique_ptr<PooledBuffer>> more;
  for (size_t i = 0; i < DmabufVulkanImporter::kPooledImports + 4; ++i) {
    more.push_back(std::make_unique<PooledBuffer>());
    ASSERT_TRUE(more.back()->Create(backend_->DrmFdForTest(), 16, 16));
    DmabufVulkanImporter::ImportedImage img;
    ASSERT_TRUE(importer.Import(more.back()->Frame(), &img));
    importer.Destroy(&img);
  }
  EXPECT_EQ(importer.Pooled(), DmabufVulkanImporter::kPooledImports);
  EXPECT_EQ(FdsOn(buffer.ino()), 0) << "the oldest import was never freed";
  importer.DrainPool();
}

// A buffer its owner is letting go of is not pooled: what the pool holds of it
// is freed at once, and an import still in use is freed, not pooled, when it
// is destroyed.
TEST_F(VulkanDrmVkms, AForgottenDmabufIsNotPooled) {
  BackendVulkanContext vk{};
  ASSERT_TRUE(backend_->GetVulkanContext(&vk));
  DmabufVulkanImporter importer;
  ASSERT_TRUE(importer.Init(static_cast<VkInstance>(vk.instance),
                            static_cast<VkPhysicalDevice>(vk.physical_device),
                            static_cast<VkDevice>(vk.device),
                            vk.get_instance_proc_addr));
  PooledBuffer pooled;
  PooledBuffer live;
  PooledBuffer other;
  ASSERT_TRUE(pooled.Create(backend_->DrmFdForTest(), 64, 64));
  ASSERT_TRUE(live.Create(backend_->DrmFdForTest(), 64, 64));
  ASSERT_TRUE(other.Create(backend_->DrmFdForTest(), 64, 64));
  const int pooled_base = FdsOn(pooled.ino());
  const int live_base = FdsOn(live.ino());

  DmabufVulkanImporter::ImportedImage a;
  IhsFrame frame = pooled.Frame();
  if (!importer.Import(frame, &a)) {
    close(frame.plane_fd[0]);
    GTEST_SKIP() << "this device does not import a LINEAR dma-buf";
  }
  importer.Destroy(&a);
  DmabufVulkanImporter::ImportedImage b;
  ASSERT_TRUE(importer.Import(live.Frame(), &b));
  DmabufVulkanImporter::ImportedImage c;
  ASSERT_TRUE(importer.Import(other.Frame(), &c));
  importer.Destroy(&c);
  ASSERT_EQ(importer.Pooled(), 2u);

  struct stat st{};
  const int probe = pooled.Frame().plane_fd[0];
  ASSERT_EQ(::fstat(probe, &st), 0);
  ::close(probe);
  importer.Forget(st.st_dev, pooled.ino());
  EXPECT_EQ(importer.Pooled(), 1u) << "the forgotten import is pooled";
  EXPECT_EQ(FdsOn(pooled.ino()), pooled_base)
      << "the forgotten import still holds its dma-buf";

  importer.Forget(st.st_dev, live.ino());
  importer.Destroy(&b);
  EXPECT_EQ(importer.Pooled(), 1u)
      << "an import in use when it was forgotten was pooled once destroyed";
  EXPECT_EQ(FdsOn(live.ino()), live_base);

  // The rest of the pool is untouched.
  DmabufVulkanImporter::ImportedImage d;
  ASSERT_TRUE(importer.Import(other.Frame(), &d));
  EXPECT_EQ(importer.Pooled(), 0u) << "the other buffer was not reused";
  importer.Destroy(&d);
  importer.DrainPool();
}

namespace {

// A producer's own image on the shell's device, made and filled through the
// context ihs_pv_vulkan_context hands a plugin, and left in
// SHADER_READ_ONLY_OPTIMAL as a vk_image layer hands it over.
class ProducerImage {
 public:
  ~ProducerImage() { Destroy(); }

  bool Create(const IhsVulkanContext& vk, uint32_t width, uint32_t height) {
    vk_ = vk;
    const auto gipa =
        reinterpret_cast<PFN_vkGetInstanceProcAddr>(vk.get_instance_proc_addr);
    const auto instance = static_cast<VkInstance>(vk.instance);
    device_ = static_cast<VkDevice>(vk.device);
    const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        gipa(instance, "vkGetDeviceProcAddr"));
    const auto dfn = [&](const char* name) { return gdpa(device_, name); };
    create_image_ = reinterpret_cast<PFN_vkCreateImage>(dfn("vkCreateImage"));
    destroy_image_ =
        reinterpret_cast<PFN_vkDestroyImage>(dfn("vkDestroyImage"));
    free_memory_ = reinterpret_cast<PFN_vkFreeMemory>(dfn("vkFreeMemory"));
    const auto mem_props =
        reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            gipa(instance, "vkGetPhysicalDeviceMemoryProperties"));
    const auto requirements =
        reinterpret_cast<PFN_vkGetImageMemoryRequirements>(
            dfn("vkGetImageMemoryRequirements"));
    const auto allocate =
        reinterpret_cast<PFN_vkAllocateMemory>(dfn("vkAllocateMemory"));
    const auto bind =
        reinterpret_cast<PFN_vkBindImageMemory>(dfn("vkBindImageMemory"));

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent = {width, height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (create_image_(device_, &ici, nullptr, &image_) != VK_SUCCESS) {
      return false;
    }
    VkMemoryRequirements req{};
    requirements(device_, image_, &req);
    VkPhysicalDeviceMemoryProperties props{};
    mem_props(static_cast<VkPhysicalDevice>(vk.physical_device), &props);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
      if ((req.memoryTypeBits & (1U << i)) != 0U &&
          (props.memoryTypes[i].propertyFlags &
           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0U) {
        type = i;
        break;
      }
    }
    if (type == UINT32_MAX) {
      return false;
    }
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    return allocate(device_, &mai, nullptr, &memory_) == VK_SUCCESS &&
           bind(device_, image_, memory_, 0) == VK_SUCCESS && Fill(gdpa);
  }

  void Destroy() {
    if (image_ != VK_NULL_HANDLE) {
      destroy_image_(device_, image_, nullptr);
      image_ = VK_NULL_HANDLE;
    }
    if (memory_ != VK_NULL_HANDLE) {
      free_memory_(device_, memory_, nullptr);
      memory_ = VK_NULL_HANDLE;
    }
  }

  [[nodiscard]] VkImage image() const { return image_; }

 private:
  // Clear the image on the shell's queue and leave it in
  // SHADER_READ_ONLY_OPTIMAL, waiting for the queue to drain so the test owns
  // no work in flight.
  bool Fill(PFN_vkGetDeviceProcAddr gdpa) {
    const auto dfn = [&](const char* name) { return gdpa(device_, name); };
    const auto create_pool =
        reinterpret_cast<PFN_vkCreateCommandPool>(dfn("vkCreateCommandPool"));
    const auto destroy_pool =
        reinterpret_cast<PFN_vkDestroyCommandPool>(dfn("vkDestroyCommandPool"));
    const auto alloc_cb = reinterpret_cast<PFN_vkAllocateCommandBuffers>(
        dfn("vkAllocateCommandBuffers"));
    const auto begin =
        reinterpret_cast<PFN_vkBeginCommandBuffer>(dfn("vkBeginCommandBuffer"));
    const auto end =
        reinterpret_cast<PFN_vkEndCommandBuffer>(dfn("vkEndCommandBuffer"));
    const auto barrier =
        reinterpret_cast<PFN_vkCmdPipelineBarrier>(dfn("vkCmdPipelineBarrier"));
    const auto clear =
        reinterpret_cast<PFN_vkCmdClearColorImage>(dfn("vkCmdClearColorImage"));
    const auto submit =
        reinterpret_cast<PFN_vkQueueSubmit>(dfn("vkQueueSubmit"));
    const auto wait_idle =
        reinterpret_cast<PFN_vkQueueWaitIdle>(dfn("vkQueueWaitIdle"));

    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.queueFamilyIndex = vk_.queue_family_index;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (create_pool(device_, &pci, nullptr, &pool) != VK_SUCCESS) {
      return false;
    }
    VkCommandBufferAllocateInfo cai{};
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    bool ok = alloc_cb(device_, &cai, &cmd) == VK_SUCCESS;
    if (ok) {
      VkCommandBufferBeginInfo bi{};
      bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      begin(cmd, &bi);
      VkImageMemoryBarrier b{};
      b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      b.image = image_;
      b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      barrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
              VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
      const VkClearColorValue color{{0.2F, 0.5F, 0.3F, 1.0F}};
      clear(cmd, image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1,
            &b.subresourceRange);
      b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      b.dstAccessMask = 0;
      barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr,
              1, &b);
      end(cmd);
      VkSubmitInfo si{};
      si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
      si.commandBufferCount = 1;
      si.pCommandBuffers = &cmd;
      const auto queue = static_cast<VkQueue>(vk_.queue);
      ok = submit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS &&
           wait_idle(queue) == VK_SUCCESS;
    }
    destroy_pool(device_, pool, nullptr);
    return ok;
  }

  IhsVulkanContext vk_{};
  VkDevice device_{VK_NULL_HANDLE};
  VkImage image_{VK_NULL_HANDLE};
  VkDeviceMemory memory_{VK_NULL_HANDLE};
  PFN_vkCreateImage create_image_{nullptr};
  PFN_vkDestroyImage destroy_image_{nullptr};
  PFN_vkFreeMemory free_memory_{nullptr};
};

// What IhsVkImage::release reported.
struct Released {
  std::atomic<int> calls{0};
  void* image{nullptr};
  uint32_t buffer_id{0};
};

void RecordRelease(void* user_data, void* image, const uint32_t buffer_id) {
  auto* r = static_cast<Released*>(user_data);
  r->image = image;
  r->buffer_id = buffer_id;
  r->calls.fetch_add(1);
}

// Where the view's presented reports go, when a case wants them: the frame's
// seq, the time it started to be shown and the refresh period.
std::function<void(uint64_t seq, uint64_t ust_ns, uint32_t refresh_ns)>
    g_on_presented;

int NoopFactory(const IhsPvCreateInfo* /*info*/,
                void* factory_user_data,
                IhsPlatformView* view,
                IhsPvCallbacks* out_callbacks,
                void** out_user_data) {
  *static_cast<IhsPlatformView**>(factory_user_data) = view;
  out_callbacks->struct_size = sizeof(*out_callbacks);
  out_callbacks->dispose = [](void* /*u*/) {};
  out_callbacks->presented = [](void* /*u*/, const uint64_t seq,
                                const uint64_t ust_ns, const uint32_t refresh,
                                uint64_t /*msc*/, uint32_t /*flags*/) {
    if (g_on_presented) {
      g_on_presented(seq, ust_ns, refresh);
    }
  };
  *out_user_data = nullptr;
  return IHS_PV_OK;
}

bool Readable(const int fd, const int timeout_ms) {
  pollfd pfd{fd, POLLIN, 0};
  return ::poll(&pfd, 1, timeout_ms) == 1 && (pfd.revents & POLLIN) != 0;
}

// A platform view on drm-kms-vulkan, through the host a plugin reaches: a
// FlutterView on vkms, its registry, and one view of a factory's type.
class PvHostVkmsVk : public ::testing::Test {
 protected:
  void SetUp() override {
    card_ = FindVkms();
    if (!card_.ok()) {
      GTEST_SKIP() << "no connected vkms card (sudo modprobe vkms)";
    }
    if (const char* prev = std::getenv(kAllowSoftware); prev != nullptr) {
      saved_allow_ = prev;
    }
    ::setenv(kAllowSoftware, "1", 1);
    display_ = std::make_shared<DrmDisplay>(0, 0, 0.0, card_.path,
                                            /*no_seat=*/true);
    if (display_->SharedDevice() == nullptr) {
      GTEST_SKIP() << "no DRM master on " << card_.path;
    }
    RegisterCompiledBackends(backend::BackendRegistry::Instance());
    Configuration::Config cfg{};
    cfg.view.backend = "drm-kms-vulkan";
    cfg.view.drm_device = card_.path;
    cfg.view.width = card_.mode_w;
    cfg.view.height = card_.mode_h;
    cfg.view.drm_no_seat = true;
    view_ = std::make_unique<FlutterView>(cfg, 0, "pv-vk-test", display_);
    backend_ = dynamic_cast<VulkanDrmBackend*>(view_->GetBackend());
    if (backend_ == nullptr) {
      GTEST_SKIP() << "no drm-kms-vulkan backend on " << card_.path;
    }
    controller_.view = view_.get();
    state_.view_controller = &controller_;
    state_.platform_view_registry =
        std::make_unique<PlatformViewRegistry>(&state_);
    InstallPlatformViewHost(&state_);
    installed_ = true;
    ASSERT_EQ(ihs_pv_register_factory(kViewType, &NoopFactory, &pv_),
              IHS_PV_OK);
    PlatformViewRegistry::CreateRequest req{};
    req.id = 1;
    req.view_type = kViewType;
    req.width = kViewW;
    req.height = kViewH;
    ASSERT_TRUE(state_.platform_view_registry->CreateViaFactory(req));
    ASSERT_NE(pv_, nullptr) << "the factory was never invoked";
  }

  void TearDown() override {
    DisposeView();
    if (installed_) {
      ihs_pv_unregister_factory(kViewType);
      ihs_pv_set_host(nullptr);
      installed_ = false;
    }
    state_.platform_view_registry.reset();
    view_.reset();
    display_.reset();
    if (saved_allow_) {
      ::setenv(kAllowSoftware, saved_allow_->c_str(), 1);
    } else {
      ::unsetenv(kAllowSoftware);
    }
  }

  void DisposeView() {
    if (pv_ != nullptr) {
      state_.platform_view_registry->Dispose(1, false);
      pv_ = nullptr;
    }
  }

  // One frame of the UI with the view composited over it; the view alone
  // once it is disposed. The UI alone with @with_view false.
  bool Present(const bool with_view = true) {
    FlutterBackingStoreConfig cfg{};
    cfg.struct_size = sizeof(FlutterBackingStoreConfig);
    cfg.size = FlutterSize{static_cast<double>(card_.mode_w),
                           static_cast<double>(card_.mode_h)};
    FlutterBackingStore bs{};
    if (!backend_->CreateBackingStoreForTest(&cfg, &bs)) {
      return false;
    }
    FlutterLayer ui{};
    ui.struct_size = sizeof(FlutterLayer);
    ui.type = kFlutterLayerContentTypeBackingStore;
    ui.backing_store = &bs;
    ui.size = cfg.size;
    FlutterPlatformView pv{};
    pv.struct_size = sizeof(FlutterPlatformView);
    pv.identifier = 1;
    FlutterLayer view{};
    view.struct_size = sizeof(FlutterLayer);
    view.type = kFlutterLayerContentTypePlatformView;
    view.platform_view = &pv;
    view.size =
        FlutterSize{static_cast<double>(kViewW), static_cast<double>(kViewH)};
    const FlutterLayer* layers[] = {&ui, &view};
    const bool ok = backend_->PresentLayersForTest(layers, with_view ? 2 : 1);
    backend_->CollectBackingStoreForTest(&bs);
    return ok;
  }

  static constexpr const char* kViewType = "views/vk-image";
  static constexpr uint32_t kViewW = 128;
  static constexpr uint32_t kViewH = 128;
  VkmsCard card_;
  std::shared_ptr<DrmDisplay> display_;
  std::unique_ptr<FlutterView> view_;
  VulkanDrmBackend* backend_{nullptr};
  FlutterDesktopViewControllerState controller_{};
  FlutterDesktopEngineState state_{};
  IhsPlatformView* pv_{nullptr};
  bool installed_{false};

 private:
  std::optional<std::string> saved_allow_;
};

}  // namespace

// A producer that renders on the shell's device hands the image over as it
// is: no export, no import. It is sampled, the layer gets a release fence
// without an acquire fence, and the image comes back through release only
// once the shell is done with it.
TEST_F(PvHostVkmsVk, AVkImageLayerIsSampledAndHandedBackWhenDone) {
  IhsPvCapabilities caps{};
  caps.struct_size = sizeof(caps);
  ASSERT_EQ(ihs_pv_query_capabilities(&caps), IHS_PV_OK);
  ASSERT_NE(caps.kinds & IHS_PV_KIND_TEXTURE_VK_IMAGE, 0U)
      << "a Vulkan backend does not offer vk_image layers";
  IhsVulkanContext vk{};
  vk.struct_size = sizeof(vk);
  ASSERT_EQ(ihs_pv_vulkan_context(&vk), IHS_PV_OK);
  ProducerImage image;
  ASSERT_TRUE(image.Create(vk, kViewW, kViewH));

  Released released;
  IhsVkImage vi{};
  vi.struct_size = sizeof(vi);
  vi.image = reinterpret_cast<void*>(image.image());
  vi.width = kViewW;
  vi.height = kViewH;
  vi.buffer_id = 7;
  vi.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  vi.release = RecordRelease;
  vi.release_user_data = &released;
  IhsLayer layer{};
  layer.struct_size = sizeof(layer);
  layer.acquire_fence_fd = -1;
  layer.layer_id = 1;
  layer.vk_image = &vi;

  int release_fd = -1;
  ASSERT_EQ(ihs_pv_submit_layers(pv_, &layer, 1, 1, &release_fd), IHS_PV_OK);
  if (release_fd >= 0) {
    ::close(release_fd);  // nothing composited yet; may be none
  }
  ASSERT_TRUE(Present());
  release_fd = -1;
  ASSERT_EQ(ihs_pv_submit_layers(pv_, &layer, 1, 2, &release_fd), IHS_PV_OK);
  ASSERT_GE(release_fd, 0) << "no release fence without an acquire fence";
  EXPECT_TRUE(Readable(release_fd, 2000)) << "the composite never finished";
  ::close(release_fd);
  ASSERT_TRUE(Present());
  EXPECT_EQ(released.calls.load(), 0) << "handed back while still shown";

  DisposeView();
  for (int i = 0; i < 12 && released.calls.load() == 0; ++i) {
    ASSERT_TRUE(Present()) << "present " << i;
  }
  EXPECT_EQ(released.calls.load(), 1) << "never handed back after dispose";
  EXPECT_EQ(released.image, vi.image);
  EXPECT_EQ(released.buffer_id, 7U);
}

namespace {

// The view's SOFTWARE_SHM slots: dups of the grant's borrowed fds, which
// outlive it, and their inodes.
struct ShmGrantSlots {
  size_t count{0};
  size_t stride{0};
  int fd[2]{-1, -1};
  ino_t ino[2]{0, 0};
  ~ShmGrantSlots() {
    for (int f : fd) {
      if (f >= 0) {
        ::close(f);
      }
    }
  }
};

bool GrantShm(IhsPlatformView* view, IhsPvGrant* grant, ShmGrantSlots* out) {
  IhsPvRequirements reqs{};
  reqs.struct_size = sizeof(reqs);
  reqs.kinds = IHS_PV_KIND_SOFTWARE_SHM;
  reqs.sync = IHS_PV_SYNC_IMPLICIT;
  grant->struct_size = sizeof(*grant);
  if (ihs_pv_negotiate(view, &reqs, grant) != IHS_PV_OK ||
      grant->granted_kind != IHS_PV_KIND_SOFTWARE_SHM) {
    return false;
  }
  int borrowed[2] = {-1, -1};
  out->count = ihs_pv_grant_shm_slots(view, borrowed, 2, &out->stride);
  for (size_t i = 0; i < out->count && i < 2; ++i) {
    out->fd[i] = ::dup(borrowed[i]);
    struct stat st{};
    if (out->fd[i] < 0 || ::fstat(out->fd[i], &st) != 0) {
      return false;
    }
    out->ino[i] = st.st_ino;
  }
  return out->count == 2;
}

// Submits slot @id of @slots, untouched: what it shows does not matter here.
bool SubmitSlot(IhsPlatformView* view,
                const IhsPvGrant& grant,
                const ShmGrantSlots& slots,
                const uint32_t id,
                const uint32_t w,
                const uint32_t h) {
  IhsFrame f{};
  f.struct_size = sizeof(f);
  f.format = grant.format;
  f.format.modifier = 0;
  f.width = w;
  f.height = h;
  f.plane_count = 1;
  f.plane_fd[0] = ::dup(slots.fd[id]);
  f.plane_stride[0] = static_cast<uint32_t>(slots.stride);
  f.buffer_id = id;
  int release = -1;
  const int rc = ihs_pv_submit(view, &f, -1, &release);
  if (release >= 0) {
    ::close(release);
  }
  return rc == IHS_PV_OK;
}

}  // namespace

// A SOFTWARE_SHM grant's buffers are new on every grant, so the imports of an
// ended grant can never be reused. Once the grant ends, and the frames that
// sampled them are done, nothing in the shell keeps them open.
TEST_F(PvHostVkmsVk, AnEndedShmGrantKeepsNoneOfItsBuffers) {
  const size_t pooled = PooledPlatformViewImports();
  IhsPvGrant grant{};
  ShmGrantSlots first;
  if (!GrantShm(pv_, &grant, &first)) {
    GTEST_SKIP() << "no SOFTWARE_SHM slots on this device";
  }
  for (uint32_t id = 0; id < 2; ++id) {
    ASSERT_TRUE(SubmitSlot(pv_, grant, first, id, kViewW, kViewH));
    ASSERT_TRUE(Present());
  }

  // A new grant ends the first.
  ShmGrantSlots second;
  ASSERT_TRUE(GrantShm(pv_, &grant, &second));
  // The host frees an ended grant's imports some submits later, once no
  // frame in flight can bind them.
  for (uint32_t i = 0; i < 20; ++i) {
    ASSERT_TRUE(SubmitSlot(pv_, grant, second, i % 2, kViewW, kViewH));
    ASSERT_TRUE(Present()) << "present " << i;
  }
  // A driver may keep an imported dma-buf's fd for as long as the import
  // lives, and another holds no fd for it at all; the pool says either way.
  for (uint32_t id = 0; id < 2; ++id) {
    EXPECT_EQ(FdsOn(first.ino[id]), 1)
        << "slot " << id << " of the ended grant is still held";
  }
  EXPECT_EQ(PooledPlatformViewImports(), pooled)
      << "the ended grant's imports were kept for reuse";

  // So does the view going away.
  DisposeView();
  for (int i = 0; i < 12; ++i) {
    ASSERT_TRUE(Present()) << "present " << i;
  }
  EXPECT_EQ(FdsOn(second.ino[0]), 1)
      << "the disposed view's slot is still held";
  EXPECT_EQ(PooledPlatformViewImports(), pooled)
      << "the disposed view's imports were kept for reuse";
}

namespace {

// Whether a plane on @p path is showing a @p w x @p h rect, read back from KMS
// rather than from what the backend believes it committed.
bool APlaneShows(const std::string& path, const uint64_t w, const uint64_t h) {
  const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  // FB_ID and CRTC_* are atomic properties, listed only to a client that has
  // asked for atomic.
  drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
  drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1);
  bool found = false;
  if (drmModePlaneRes* pres = drmModeGetPlaneResources(fd); pres != nullptr) {
    for (uint32_t i = 0; i < pres->count_planes && !found; ++i) {
      drmModeObjectProperties* props = drmModeObjectGetProperties(
          fd, pres->planes[i], DRM_MODE_OBJECT_PLANE);
      if (props == nullptr) {
        continue;
      }
      uint64_t fb = 0;
      uint64_t cw = 0;
      uint64_t ch = 0;
      for (uint32_t p = 0; p < props->count_props; ++p) {
        drmModePropertyRes* prop = drmModeGetProperty(fd, props->props[p]);
        if (prop == nullptr) {
          continue;
        }
        const std::string name = prop->name;
        if (name == "FB_ID") {
          fb = props->prop_values[p];
        } else if (name == "CRTC_W") {
          cw = props->prop_values[p];
        } else if (name == "CRTC_H") {
          ch = props->prop_values[p];
        }
        drmModeFreeProperty(prop);
      }
      drmModeFreeObjectProperties(props);
      found = fb != 0 && cw == w && ch == h;
    }
    drmModeFreePlaneResources(pres);
  }
  ::close(fd);
  return found;
}

constexpr const char* kPlaneLayers = "IVI_DRMVK_PLANE_LAYERS";

// PvHostVkmsVk with each layer on a plane of its own.
class PvHostVkmsVkPlanes : public PvHostVkmsVk {
 protected:
  void SetUp() override {
    if (const char* prev = std::getenv(kPlaneLayers); prev != nullptr) {
      saved_planes_ = prev;
    }
    ::setenv(kPlaneLayers, "1", 1);
    PvHostVkmsVk::SetUp();
  }

  void TearDown() override {
    PvHostVkmsVk::TearDown();
    if (saved_planes_) {
      ::setenv(kPlaneLayers, saved_planes_->c_str(), 1);
    } else {
      ::unsetenv(kPlaneLayers);
    }
  }

  // Submit @p buffer whole as one layer, with @p flags, under @p seq.
  [[nodiscard]] int Submit(const PooledBuffer& buffer,
                           const uint32_t buffer_id,
                           const uint8_t flags,
                           const uint64_t seq) const {
    IhsFrame f = buffer.Frame();
    f.buffer_id = buffer_id;
    f.flags = flags;
    IhsLayer layer{};
    layer.struct_size = sizeof(layer);
    layer.frame = &f;
    layer.acquire_fence_fd = -1;
    layer.layer_id = 1;
    int release = -1;
    const int rc = ihs_pv_submit_layers(pv_, &layer, 1, seq, &release);
    if (release >= 0) {
      ::close(release);
    }
    return rc;
  }

 private:
  std::optional<std::string> saved_planes_;
};

}  // namespace

// A bottom-up frame is never scanned out, even one that fits a plane: a plane
// would show it upside down, so the blend samples it flipped instead. The
// same buffer top-first goes to a plane, which is what makes the first half
// mean anything.
TEST_F(PvHostVkmsVkPlanes, ABottomUpFrameIsBlendedNotScannedOut) {
  PooledBuffer a;
  PooledBuffer b;
  ASSERT_TRUE(a.Create(display_->SharedDevice()->fd(), kViewW, kViewH));
  ASSERT_TRUE(b.Create(display_->SharedDevice()->fd(), kViewW, kViewH));

  ASSERT_EQ(Submit(a, 0, 0, 1), IHS_PV_OK);
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(Present()) << "present " << i;
  }
  if (!APlaneShows(card_.path, kViewW, kViewH)) {
    GTEST_SKIP() << "the plane path put no top-first frame on a plane here, "
                    "so there is nothing for a bottom-up one to be kept off";
  }

  ASSERT_EQ(Submit(b, 1, IHS_PV_FRAME_BOTTOM_UP, 2), IHS_PV_OK);
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(Present()) << "present " << i;
  }
  EXPECT_FALSE(APlaneShows(card_.path, kViewW, kViewH))
      << "a bottom-up frame is on a plane";
}
#endif

// EglDmabufImporter is built with the compositor, as the platform views are.
#if IVI_HAVE_EGL && BUILD_COMPOSITOR
namespace {

// A dma-buf of device-local memory on the backend's Vulkan device, which the
// CPU may not be able to map. -1 when the device has no such memory or will
// not export it.
int ExportDeviceLocal(const BackendVulkanContext& vk, const VkDeviceSize size) {
  const auto gipa =
      reinterpret_cast<PFN_vkGetInstanceProcAddr>(vk.get_instance_proc_addr);
  const auto instance = static_cast<VkInstance>(vk.instance);
  const auto device = static_cast<VkDevice>(vk.device);
  const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      gipa(instance, "vkGetDeviceProcAddr"));
  const auto mem_props =
      reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
          gipa(instance, "vkGetPhysicalDeviceMemoryProperties"));
  const auto allocate =
      reinterpret_cast<PFN_vkAllocateMemory>(gdpa(device, "vkAllocateMemory"));
  const auto free_memory =
      reinterpret_cast<PFN_vkFreeMemory>(gdpa(device, "vkFreeMemory"));
  const auto get_fd =
      reinterpret_cast<PFN_vkGetMemoryFdKHR>(gdpa(device, "vkGetMemoryFdKHR"));
  if (get_fd == nullptr) {
    return -1;
  }
  VkPhysicalDeviceMemoryProperties props{};
  mem_props(static_cast<VkPhysicalDevice>(vk.physical_device), &props);
  uint32_t type = UINT32_MAX;
  for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
    const VkMemoryPropertyFlags f = props.memoryTypes[i].propertyFlags;
    if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0U &&
        (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0U) {
      type = i;
      break;
    }
  }
  if (type == UINT32_MAX) {
    return -1;
  }
  VkExportMemoryAllocateInfo export_info{};
  export_info.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
  export_info.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  VkMemoryAllocateInfo mai{};
  mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  mai.pNext = &export_info;
  mai.allocationSize = size;
  mai.memoryTypeIndex = type;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  if (allocate(device, &mai, nullptr, &memory) != VK_SUCCESS) {
    return -1;
  }
  VkMemoryGetFdInfoKHR gfi{};
  gfi.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
  gfi.memory = memory;
  gfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  int fd = -1;
  if (get_fd(device, &gfi, &fd) != VK_SUCCESS) {
    fd = -1;
  }
  free_memory(device, memory, nullptr);  // the dma-buf keeps it alive
  return fd;
}

// A GLES context on the card's GBM device, current, with no surface. On vkms
// that is the CPU renderer.
class CardGlContext {
 public:
  ~CardGlContext() {
    if (display_ != EGL_NO_DISPLAY) {
      eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      if (context_ != EGL_NO_CONTEXT) {
        eglDestroyContext(display_, context_);
      }
      eglTerminate(display_);
    }
    if (gbm_ != nullptr) {
      gbm_device_destroy(gbm_);
    }
  }

  bool Create(const int card_fd) {
    gbm_ = gbm_create_device(card_fd);
    const auto get_display = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
        eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (gbm_ == nullptr || get_display == nullptr) {
      return false;
    }
    display_ = get_display(EGL_PLATFORM_GBM_KHR, gbm_, nullptr);
    if (display_ == EGL_NO_DISPLAY ||
        eglInitialize(display_, nullptr, nullptr) != EGL_TRUE ||
        eglBindAPI(EGL_OPENGL_ES_API) != EGL_TRUE) {
      return false;
    }
    const EGLint config_attribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                     EGL_NONE};
    EGLConfig config = nullptr;
    EGLint n = 0;
    const EGLint context_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    if (eglChooseConfig(display_, config_attribs, &config, 1, &n) != EGL_TRUE ||
        n != 1) {
      return false;
    }
    context_ =
        eglCreateContext(display_, config, EGL_NO_CONTEXT, context_attribs);
    return context_ != EGL_NO_CONTEXT &&
           eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_) ==
               EGL_TRUE;
  }

  [[nodiscard]] EGLDisplay display() const { return display_; }

 private:
  gbm_device* gbm_{nullptr};
  EGLDisplay display_{EGL_NO_DISPLAY};
  EGLContext context_{EGL_NO_CONTEXT};
};

}  // namespace

// A CPU renderer reads a dma-buf through a CPU mapping. Given one in memory
// the CPU cannot reach, it used to create the image and the texture without
// complaint and crash in the first draw that sampled it. The import is refused
// instead, and leaves the fd with the caller as any failed import does.
TEST_F(VulkanDrmVkms, ACpuRendererRefusesADmabufItCannotMap) {
  constexpr uint32_t kW = 64;
  constexpr uint32_t kH = 64;
  BackendVulkanContext vk{};
  ASSERT_TRUE(backend_->GetVulkanContext(&vk));
  const int fd = ExportDeviceLocal(vk, VkDeviceSize{kW} * kH * 4);
  if (fd < 0) {
    GTEST_SKIP() << "this device exports no device-local memory";
  }
  if (void* map = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, fd, 0);
      map != MAP_FAILED) {
    munmap(map, 4096);
    close(fd);
    GTEST_SKIP() << "this device's device-local memory is CPU-mappable";
  }
  CardGlContext gl;
  ASSERT_TRUE(gl.Create(backend_->DrmFdForTest()));
  const std::string renderer =
      reinterpret_cast<const char*>(glGetString(GL_RENDERER));
  if (renderer.find("llvmpipe") == std::string::npos) {
    close(fd);
    GTEST_SKIP() << "the card's GL renderer is " << renderer;
  }
  EglDmabufImporter importer;
  ASSERT_TRUE(importer.Init(gl.display()));

  IhsFrame frame{};
  frame.struct_size = sizeof(frame);
  frame.format.fourcc = DRM_FORMAT_XRGB8888;
  frame.format.modifier = DRM_FORMAT_MOD_LINEAR;
  frame.width = kW;
  frame.height = kH;
  frame.plane_count = 1;
  frame.plane_fd[0] = fd;
  frame.plane_stride[0] = kW * 4;
  EglDmabufImporter::ImportedTexture texture;
  EXPECT_FALSE(importer.Import(frame, &texture))
      << "imported a dma-buf the renderer cannot read";
  EXPECT_NE(fcntl(fd, F_GETFD), -1) << "a failed import closed the fd";
  if (texture.texture != 0) {
    importer.Destroy(&texture);
  }
  close(fd);
}
#endif

// Both cases below run on PvHostVkmsVk, which exists only with the
// compositor.
#if BUILD_COMPOSITOR
// A producer that paces its own frames reads when the shell takes them: the
// repaint window before each vblank, and 0 once presents no longer wait for
// one. A caller built against the 1.22 header, whose struct stops short of the
// field, has nothing written past its end.
TEST_F(PvHostVkmsVk, CapabilitiesReportWhenTheShellTakesAFrame) {
  IhsPvCapabilities caps{};
  caps.struct_size = sizeof(caps);
  ASSERT_EQ(ihs_pv_query_capabilities(&caps), IHS_PV_OK);
  EXPECT_EQ(caps.latch_lead_ns, 5'000'000U) << "the default repaint window";

  backend_->SetRepaintWindowForTest(0);
  caps = {};
  caps.struct_size = sizeof(caps);
  ASSERT_EQ(ihs_pv_query_capabilities(&caps), IHS_PV_OK);
  EXPECT_EQ(caps.latch_lead_ns, 0U) << "compositing at once: nothing to aim at";
  backend_->SetRepaintWindowForTest(5'000'000);

  IhsPvCapabilities old{};
  std::memset(&old, 0xab, sizeof(old));
  old.struct_size = offsetof(IhsPvCapabilities, latch_lead_ns);
  ASSERT_EQ(ihs_pv_query_capabilities(&old), IHS_PV_OK);
  EXPECT_EQ(old.latch_lead_ns, 0xababababU)
      << "written past the end of an older caller's struct";
}

// The repaint window holds a present only for a frame with a platform view
// in it (#983): nothing else is latched late, and the hold is Flutter's
// raster thread's.
TEST(VulkanDrmRepaintWindow, OnlyAFrameWithAPlatformViewIsHeld) {
  FlutterLayer store{};
  store.type = kFlutterLayerContentTypeBackingStore;
  FlutterLayer pv{};
  pv.type = kFlutterLayerContentTypePlatformView;
  const FlutterLayer* none[] = {&store, &store};
  const FlutterLayer* some[] = {&store, &pv, &store};
  EXPECT_FALSE(VulkanDrmBackend::LatchesPlatformViews(nullptr, 0));
  EXPECT_FALSE(VulkanDrmBackend::LatchesPlatformViews(none, 2));
  EXPECT_TRUE(VulkanDrmBackend::LatchesPlatformViews(some, 3));
}

namespace {

// A fixed 2 ms window, so a miss cannot widen it while a case times it.
class PvHostVkmsVkFixedWindow : public PvHostVkmsVk {
 protected:
  void SetUp() override {
    for (const char* name : {kWindowUs, kAdapt}) {
      if (const char* prev = std::getenv(name); prev != nullptr) {
        saved_[name] = prev;
      }
    }
    ::setenv(kWindowUs, "2000", 1);
    ::setenv(kAdapt, "0", 1);
    PvHostVkmsVk::SetUp();
  }

  void TearDown() override {
    PvHostVkmsVk::TearDown();
    for (const char* name : {kWindowUs, kAdapt}) {
      if (const auto it = saved_.find(name); it != saved_.end()) {
        ::setenv(name, it->second.c_str(), 1);
      } else {
        ::unsetenv(name);
      }
    }
  }

  // Presents with the view and waits for its flip.
  void Settle() {
    ASSERT_TRUE(Present());
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    while (backend_->FlipPendingForTest() &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    ASSERT_FALSE(backend_->FlipPendingForTest()) << "no flip completed";
  }

 private:
  static constexpr const char* kWindowUs = "IVI_DRM_REPAINT_WINDOW_US";
  static constexpr const char* kAdapt = "IVI_DRM_REPAINT_WINDOW_ADAPT";
  std::map<std::string, std::string> saved_;
};

}  // namespace

// A present just after a flip waits most of a refresh for the window -- but
// not one with no platform view, which composites and commits at once.
//
// Judged by the hold the present worked out, not by timing the call (#1072).
// The window is widened to fit the composite and dropped when none can, and
// a software renderer's composite can take most of a refresh; and a call
// with no hold in it still takes as long as the machine makes it.
TEST_F(PvHostVkmsVkFixedWindow, AFrameWithNoPlatformViewIsNotHeld) {
  const uint64_t period = backend_->RefreshPeriodNs();
  ASSERT_GT(period, 0U);

  // The first flip is the modeset's, which leaves no vblank to time the
  // window from.
  Settle();
  // A present that starts late in the refresh has less of it to wait, down
  // to none, and on a loaded machine the test's thread can be that late.
  // Try until one starts early.
  constexpr int kTries = 10;
  uint64_t hold = 0;
  std::chrono::steady_clock::duration took{};
  for (int i = 0; i < kTries && hold <= period / 4; ++i) {
    Settle();
    backend_->ForgetCompositeTimeForTest();
    const auto t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(Present());
    took = std::chrono::steady_clock::now() - t0;
    hold = backend_->LastHoldNsForTest();
  }
  EXPECT_GT(hold, period / 4)
      << "no platform view's frame was held for the window in " << kTries
      << " tries";
  EXPECT_GE(std::chrono::nanoseconds(took).count(), static_cast<int64_t>(hold))
      << "the present returned before its hold was over";

  Settle();
  ASSERT_TRUE(Present(/*with_view=*/false));
  EXPECT_EQ(backend_->LastHoldNsForTest(), 0U)
      << "a frame with no platform view waited for the window";
}

int main(int argc, char** argv) {
  IHS_LOGGING_START("TEST", "drm_kms_vulkan vkms test");
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

namespace {

uint64_t NowNs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
         static_cast<uint64_t>(ts.tv_nsec);
}

void SleepUntil(const uint64_t t_ns) {
  timespec ts{};
  ts.tv_sec = static_cast<time_t>(t_ns / 1'000'000'000ULL);
  ts.tv_nsec = static_cast<long>(t_ns % 1'000'000'000ULL);
  while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) ==
         EINTR) {
  }
}

// The next flip after @seen, or 0 if none comes within @timeout_ms.
uint64_t AwaitFlipAfter(const VulkanDrmBackend& backend,
                        const uint64_t seen,
                        const int timeout_ms = 200) {
  const uint64_t end = NowNs() + static_cast<uint64_t>(timeout_ms) * 1'000'000;
  while (NowNs() < end) {
    if (const uint64_t f = backend.LastFlipNsForTest(); f != seen) {
      return f;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  return 0;
}

// Submits @buffer whole as frame @seq.
bool SubmitSeq(IhsPlatformView* view,
               const PooledBuffer& buffer,
               const uint32_t buffer_id,
               const uint64_t seq) {
  IhsFrame f = buffer.Frame();
  f.buffer_id = buffer_id;
  IhsLayer layer{};
  layer.struct_size = sizeof(layer);
  layer.frame = &f;
  layer.acquire_fence_fd = -1;
  int release = -1;
  const int rc = ihs_pv_submit_layers(view, &layer, 1, seq, &release);
  if (release >= 0) {
    ::close(release);
  }
  return rc == IHS_PV_OK;
}

}  // namespace

// The latency a producer that renders just after each flip sees -- a map
// whose frames follow the display -- with Flutter presenting just after the
// flip too: Flutter at +1 ms, the producer at +2 ms, every refresh. Measured
// from each submit to the vblank that first shows it, in refreshes.
//
// Compositing as soon as Flutter presents takes the producer's frame a
// refresh late every time: the present it lands after has already gone out,
// and the next one shows it a refresh later. Compositing at the repaint
// window takes it into the present already waiting, onto the next vblank.
TEST_F(PvHostVkmsVk, AFrameSubmittedJustAfterTheFlipMakesTheNextVblank) {
  PooledBuffer buffers[2];
  for (auto& b : buffers) {
    ASSERT_TRUE(b.Create(display_->SharedDevice()->fd(), kViewW, kViewH));
  }

  constexpr int kFrames = 60;
  constexpr uint64_t kWindowNs = 5'000'000;
  constexpr uint64_t kFlutterAt = 1'000'000;
  constexpr uint64_t kProducerAt = 2'000'000;
  uint64_t seq = 0;

  // Refreshes from submit to shown, for each frame that was shown.
  const auto run = [&](const uint64_t window_ns) {
    backend_->SetRepaintWindowForTest(window_ns);
    std::mutex mu;
    std::map<uint64_t, uint64_t> submitted;
    std::map<uint64_t, uint64_t> shown;
    uint32_t period = 0;
    g_on_presented = [&](const uint64_t s, const uint64_t ust,
                         const uint32_t refresh) {
      const std::lock_guard<std::mutex> lock(mu);
      shown[s] = ust;
      period = refresh;
    };
    // Get flips going.
    for (int i = 0; i < 3; ++i) {
      EXPECT_TRUE(
          SubmitSeq(pv_, buffers[i % 2], static_cast<uint32_t>(i % 2), ++seq));
      EXPECT_TRUE(Present());
    }
    const uint64_t first = seq + 1;
    std::atomic<bool> producer_ok{true};
    // At once, the producer goes only once Flutter's present for that flip
    // has returned, as the case means it to. Timing alone does not hold it:
    // under load, a present starting at +1 ms can still be compositing at
    // +2 ms and take the producer's frame with it (#1010). With the window,
    // the present waits for the window, so there is nothing to order.
    const bool after_present = window_ns == 0;
    std::atomic<uint64_t> presented_flip{0};
    std::thread producer([&] {
      uint64_t flip = backend_->LastFlipNsForTest();
      for (int i = 0; i < kFrames; ++i) {
        flip = AwaitFlipAfter(*backend_, flip);
        if (flip == 0) {
          producer_ok = false;
          return;
        }
        if (after_present) {
          const uint64_t give_up = NowNs() + 1'000'000'000ULL;
          while (presented_flip.load(std::memory_order_acquire) < flip &&
                 NowNs() < give_up) {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
          }
        }
        SleepUntil(flip + kProducerAt);
        const uint64_t s = first + static_cast<uint64_t>(i);
        const uint64_t at = NowNs();
        if (!SubmitSeq(pv_, buffers[s % 2], static_cast<uint32_t>(s % 2), s)) {
          producer_ok = false;
          return;
        }
        const std::lock_guard<std::mutex> lock(mu);
        submitted[s] = at;
      }
    });
    uint64_t flip = backend_->LastFlipNsForTest();
    for (int i = 0; i < kFrames + 2; ++i) {
      flip = AwaitFlipAfter(*backend_, flip);
      if (flip == 0) {
        break;
      }
      SleepUntil(flip + kFlutterAt);
      EXPECT_TRUE(Present()) << "present " << i;
      presented_flip.store(flip, std::memory_order_release);
    }
    // A producer still waiting on a present that will not come.
    presented_flip.store(UINT64_MAX, std::memory_order_release);
    producer.join();
    seq = first + kFrames;
    // The last presents' flips report the last frames.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    g_on_presented = nullptr;
    EXPECT_TRUE(producer_ok.load()) << "the producer lost the flips";

    const std::lock_guard<std::mutex> lock(mu);
    std::vector<double> refreshes;
    if (period == 0) {
      ADD_FAILURE() << "no refresh period reported";
      return refreshes;
    }
    for (const auto& [s, at] : submitted) {
      if (const auto it = shown.find(s); it != shown.end() && it->second > at) {
        refreshes.push_back(static_cast<double>(it->second - at) /
                            static_cast<double>(period));
      }
    }
    std::sort(refreshes.begin(), refreshes.end());
    return refreshes;
  };
  const auto p95 = [](const std::vector<double>& v) {
    return v.empty() ? 0.0
                     : v[static_cast<size_t>(static_cast<double>(v.size() - 1) *
                                             0.95)];
  };

  const std::vector<double> windowed = run(kWindowNs);
  const std::vector<double> at_once = run(0);
  ASSERT_GE(windowed.size(), static_cast<size_t>(kFrames / 2))
      << "too few frames shown to judge";
  ASSERT_GE(at_once.size(), static_cast<size_t>(kFrames / 2));
  std::printf(
      "[ latency ] submit to shown, refreshes: window p50 %.2f p95 "
      "%.2f (%zu shown); at once p50 %.2f p95 %.2f (%zu shown)\n",
      windowed[windowed.size() / 2], p95(windowed), windowed.size(),
      at_once[at_once.size() / 2], p95(at_once), at_once.size());
  EXPECT_LT(p95(windowed), 1.0) << "the window should take it onto the next "
                                   "vblank";
  EXPECT_GT(at_once[at_once.size() / 2], 1.0)
      << "compositing at once shows it a refresh later; if it no longer does, "
         "this case no longer measures the window";
}
// #968: one engine across two outputs of one card. Needs a vkms instance with
// two connected pipes (third_party/drm-cxx/scripts/vkms_dual.sh up).
namespace {
struct VkmsDual {
  std::string path;
  std::array<std::string, 2> connectors;
  std::array<uint32_t, 2> mode_w{};
  std::array<uint32_t, 2> mode_h{};
};

// A connector's name as the kernel prints it, for the types a dual test
// meets: vkms's, and a board's.
std::string ConnectorName(const drmModeConnector& conn) {
  const char* type = "Unknown";
  switch (conn.connector_type) {
    case DRM_MODE_CONNECTOR_VIRTUAL:
      type = "Virtual";
      break;
    case DRM_MODE_CONNECTOR_HDMIA:
      type = "HDMI-A";
      break;
    case DRM_MODE_CONNECTOR_DisplayPort:
      type = "DP";
      break;
    case DRM_MODE_CONNECTOR_eDP:
      type = "eDP";
      break;
    case DRM_MODE_CONNECTOR_DSI:
      type = "DSI";
      break;
    default:
      break;
  }
  return std::string(type) + "-" + std::to_string(conn.connector_type_id);
}

// A card with two connected outputs: a vkms card with two Virtual ones, or
// the card IHS_TEST_DRM_DUAL_CARD names, with its first two connected ones
// (a Raspberry Pi 5's vc4 with both HDMI ports, whose overlay planes either
// CRTC can take).
VkmsDual FindVkmsDual() {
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
    VkmsDual out;
    int found = 0;
    if (is_vkms || forced != nullptr) {
      if (drmModeRes* res = drmModeGetResources(fd); res != nullptr) {
        for (int c = 0; c < res->count_connectors && found < 2; ++c) {
          drmModeConnector* conn = drmModeGetConnector(fd, res->connectors[c]);
          if (conn == nullptr) {
            continue;
          }
          if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0 &&
              (forced != nullptr ||
               conn->connector_type == DRM_MODE_CONNECTOR_VIRTUAL)) {
            out.connectors[found] = ConnectorName(*conn);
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

class VulkanDrmVkmsDual : public ::testing::Test {
 protected:
  void SetUp() override {
    card_ = FindVkmsDual();
    if (card_.path.empty()) {
      GTEST_SKIP() << "no vkms card with two connected outputs "
                      "(sudo third_party/drm-cxx/scripts/vkms_dual.sh up)";
    }
    if (const char* prev = std::getenv(kAllowSoftware); prev != nullptr) {
      saved_allow_ = prev;
    }
    ::setenv(kAllowSoftware, "1", 1);
    backend_ = VulkanDrmBackend::Create(
        card_.path, /*enable_validation=*/false, /*session=*/nullptr,
        /*shared_device=*/nullptr, "", card_.connectors[0], /*rotation=*/0);
    if (backend_ == nullptr) {
      GTEST_SKIP() << "VulkanDrmBackend::Create refused on " << card_.path;
    }
    compositor_ = backend_->GetCompositorConfig();
    if (compositor_.present_view_callback == nullptr) {
      GTEST_SKIP() << "the backend presents through the root surface here";
    }
  }

  void TearDown() override {
    backend_.reset();
    if (saved_allow_) {
      ::setenv(kAllowSoftware, saved_allow_->c_str(), 1);
    } else {
      ::unsetenv(kAllowSoftware);
    }
  }

  // One frame of view @p view_id, through the callbacks the engine calls.
  // With @p stores > 1, that many full-size backing-store layers: each is a
  // plane on the plane path, so a view takes overlays as well as its primary.
  [[nodiscard]] bool PresentView(const int64_t view_id,
                                 const uint32_t w,
                                 const uint32_t h,
                                 const size_t stores = 1) const {
    FlutterBackingStoreConfig cfg{};
    cfg.struct_size = sizeof(FlutterBackingStoreConfig);
    cfg.size = FlutterSize{static_cast<double>(w), static_cast<double>(h)};
    cfg.view_id = view_id;
    std::vector<FlutterBackingStore> bs(stores);
    std::vector<FlutterLayer> layer(stores);
    std::vector<const FlutterLayer*> layers;
    size_t made = 0;
    for (; made < stores; ++made) {
      if (!compositor_.create_backing_store_callback(&cfg, &bs[made],
                                                     compositor_.user_data)) {
        break;
      }
      layer[made].struct_size = sizeof(FlutterLayer);
      layer[made].type = kFlutterLayerContentTypeBackingStore;
      layer[made].backing_store = &bs[made];
      layer[made].size = cfg.size;
      layers.push_back(&layer[made]);
    }
    bool ok = made == stores;
    if (ok) {
      FlutterPresentViewInfo info{};
      info.struct_size = sizeof(FlutterPresentViewInfo);
      info.view_id = view_id;
      info.layers = layers.data();
      info.layers_count = layers.size();
      info.user_data = compositor_.user_data;
      ok = compositor_.present_view_callback(&info);
    }
    for (size_t i = 0; i < made; ++i) {
      compositor_.collect_backing_store_callback(&bs[i], compositor_.user_data);
    }
    return ok;
  }

  VkmsDual card_;
  std::shared_ptr<VulkanDrmBackend> backend_;
  FlutterCompositor compositor_{};

 private:
  std::optional<std::string> saved_allow_;
};
}  // namespace

TEST_F(VulkanDrmVkmsDual, TheSecondOutputIsViewOneOnItsOwnCrtc) {
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1));
  const auto views = backend_->AdditionalViews();
  ASSERT_EQ(views.size(), 1u);
  EXPECT_EQ(views[0].view_id, 1);
  EXPECT_EQ(views[0].width, card_.mode_w[1]);
  EXPECT_EQ(views[0].height, card_.mode_h[1]);
  EXPECT_EQ(views[0].output_name, card_.connectors[1]);
  EXPECT_GT(views[0].refresh_hz, 0.0);
  VulkanDrmBackend* second = backend_->OutputForViewForTest(1);
  ASSERT_NE(second, nullptr);
  EXPECT_NE(second, backend_.get());
  EXPECT_NE(second->ScanoutCrtcForTest(), backend_->ScanoutCrtcForTest());
  EXPECT_EQ(backend_->OutputForViewForTest(2), nullptr);
}

TEST_F(VulkanDrmVkmsDual, TheSecondOutputIsDrivenAtTheModeAskedFor) {
  // 640x480 is in the list every virtual connector has.
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1, 0, {}, "640x480@60"));
  const auto views = backend_->AdditionalViews();
  ASSERT_EQ(views.size(), 1u);
  EXPECT_EQ(views[0].width, 640u);
  EXPECT_EQ(views[0].height, 480u);
  EXPECT_TRUE(PresentView(1, 640, 480));
  EXPECT_FALSE(
      backend_->OnAdditionalOutputReconfigured(card_.connectors[1], {}));
}

TEST_F(VulkanDrmVkmsDual, AModeTheSecondOutputLacksIsThePreferredOne) {
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1, 0, {}, "17x17@17"));
  const auto views = backend_->AdditionalViews();
  ASSERT_EQ(views.size(), 1u);
  EXPECT_EQ(views[0].width, card_.mode_w[1]);
  EXPECT_EQ(views[0].height, card_.mode_h[1]);
}

// Both CRTCs are taken, and a connector the card does not have is not there.
TEST_F(VulkanDrmVkmsDual, AnOutputWithNoFreeCrtcIsRefused) {
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1));
  EXPECT_FALSE(backend_->AddOutput(card_.connectors[1], 2));
  EXPECT_FALSE(backend_->AddOutput("Virtual-99", 2));
  EXPECT_EQ(backend_->AdditionalViews().size(), 1u);
}

TEST_F(VulkanDrmVkmsDual, EachViewPresentsOnItsOwnOutput) {
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1));
  VulkanDrmBackend* second = backend_->OutputForViewForTest(1);
  ASSERT_NE(second, nullptr);
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(PresentView(0, card_.mode_w[0], card_.mode_h[0])) << i;
    ASSERT_TRUE(PresentView(1, card_.mode_w[1], card_.mode_h[1])) << i;
  }
  EXPECT_GE(backend_->PresentedFramesForTest(), 5u);
  EXPECT_GE(second->PresentedFramesForTest(), 5u);
  // The second output's flips reach it through the primary's reader.
  for (int i = 0; i < 100 && second->LastFlipNsForTest() == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_NE(second->LastFlipNsForTest(), 0u)
      << "no flip event reached the second output";
  EXPECT_FALSE(PresentView(7, 64, 64)) << "a view no output shows";
}

#if IHS_TEST_HAVE_CAPTURE
// #1006: the second output's cursor, drawn into its frame, is at the pointer's
// place there and gone once the pointer leaves.
class VulkanDrmVkmsDualCursor : public VulkanDrmVkmsDual {
 protected:
  void SetUp() override {
    if (const char* prev = std::getenv(kCursor); prev != nullptr) {
      saved_ = prev;
    }
    ::setenv(kCursor, "0", 1);
    VulkanDrmVkmsDual::SetUp();
  }
  void TearDown() override {
    VulkanDrmVkmsDual::TearDown();
    if (saved_) {
      ::setenv(kCursor, saved_->c_str(), 1);
    } else {
      ::unsetenv(kCursor);
    }
  }

  // A frame on view 1, as its CRTC then shows it. Empty when it cannot be
  // read back.
  std::vector<uint32_t> Frame() const {
    EXPECT_TRUE(PresentView(1, card_.mode_w[1], card_.mode_h[1]));
    const drm::Device dev = drm::Device::from_fd(backend_->DrmFdForTest());
    const auto shot = drm::capture::snapshot(
        dev, backend_->OutputForViewForTest(1)->ScanoutCrtcForTest());
    if (!shot) {
      return {};
    }
    const auto px = shot.value().pixels();
    return {px.begin(), px.end()};
  }

 private:
  static constexpr const char* kCursor = "IVI_DRM_CURSOR";
  std::optional<std::string> saved_;
};

TEST_F(VulkanDrmVkmsDualCursor, ItIsDrawnWhereThePointerIsAndGoesWithIt) {
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1));
  const homescreen::ViewInput input = backend_->InputForView(1);
  EXPECT_EQ(input.width, static_cast<int32_t>(card_.mode_w[1]));
  EXPECT_EQ(input.height, static_cast<int32_t>(card_.mode_h[1]));
  EXPECT_EQ(input.cursor, nullptr);
  ASSERT_NE(input.gl_cursor, nullptr);
  const std::vector<uint32_t> without = Frame();
  if (without.empty()) {
    GTEST_SKIP() << "the CRTC cannot be read back from this Vulkan device; "
                    "VK_DRIVER_FILES=<lavapipe ICD> runs this case";
  }
  if (Frame() != without) {
    GTEST_SKIP() << "an unpainted store does not read back the same twice";
  }

  constexpr uint32_t kX = 200;
  constexpr uint32_t kY = 120;
  input.gl_cursor->SetPosition(kX, kY);
  const std::vector<uint32_t> with = Frame();
  ASSERT_EQ(with.size(), without.size());
  uint32_t min_x = UINT32_MAX;
  uint32_t min_y = UINT32_MAX;
  uint32_t max_x = 0;
  uint32_t max_y = 0;
  for (size_t i = 0; i < with.size(); ++i) {
    if (with[i] != without[i]) {
      const auto x = static_cast<uint32_t>(i % card_.mode_w[1]);
      const auto y = static_cast<uint32_t>(i / card_.mode_w[1]);
      min_x = std::min(min_x, x);
      min_y = std::min(min_y, y);
      max_x = std::max(max_x, x);
      max_y = std::max(max_y, y);
    }
  }
  ASSERT_NE(min_x, UINT32_MAX) << "no cursor in the frame";
  // The arrow's outline is black, as an unpainted store is: up to two texels
  // of it, at the embedded sprite's double size, do not show.
  EXPECT_NEAR(min_x, kX, 4);
  EXPECT_NEAR(min_y, kY, 4);
  EXPECT_LT(max_x - min_x, 64u);
  EXPECT_LT(max_y - min_y, 64u);

  input.gl_cursor->Hide();
  EXPECT_EQ(Frame(), without) << "still shown once hidden";
}

#if BUILD_HUD
// Enabled after the output is added, as the shell does it.
TEST_F(VulkanDrmVkmsDualCursor, TheHudIsOnTheSecondOutputToo) {
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1));
  ihs::hud::HudConfig config;
  config.bg_alpha = 0.0f;
  backend_->SetHudConfig(config, true);
  std::vector<uint32_t> frame;
  for (int i = 0; i < 3; ++i) {  // imgui sizes the window on its first frames
    frame = Frame();
  }
  if (frame.empty()) {
    GTEST_SKIP() << "the CRTC cannot be read back from this Vulkan device; "
                    "VK_DRIVER_FILES=<lavapipe ICD> runs this case";
  }
  // Its text is white, in the top-left corner, on a store nothing painted.
  const uint32_t width = card_.mode_w[1];
  size_t white = 0;
  for (size_t i = 0; i < frame.size(); ++i) {
    if ((frame[i] & 0x00FFFFFFu) == 0x00FFFFFFu) {
      ++white;
      EXPECT_LT(i % width, width / 2);
      EXPECT_LT(i / width, card_.mode_h[1] / 2);
    }
  }
  EXPECT_GT(white, 50u) << "no HUD";
}

TEST_F(VulkanDrmVkmsDualCursor, TheCursorIsOverTheHud) {
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1));
  ihs::hud::HudConfig config;
  config.bg_alpha = 1.0f;
  // Text in red, so that white is only the arrow.
  config.text_g = 0.0f;
  config.text_b = 0.0f;
  backend_->SetHudConfig(config, true);
  const homescreen::ViewInput input = backend_->InputForView(1);
  ASSERT_NE(input.gl_cursor, nullptr);
  const uint32_t width = card_.mode_w[1];
  const auto white = [&](const std::vector<uint32_t>& frame) {
    size_t n = 0;
    for (uint32_t y = 30; y < 94; ++y) {
      for (uint32_t x = 30; x < 94; ++x) {
        n += (frame[static_cast<size_t>(y) * width + x] & 0x00FFFFFFu) ==
             0x00FFFFFFu;
      }
    }
    return n;
  };
  std::vector<uint32_t> frame;
  for (int i = 0; i < 3; ++i) {
    frame = Frame();
  }
  if (frame.empty()) {
    GTEST_SKIP() << "the CRTC cannot be read back from this Vulkan device; "
                    "VK_DRIVER_FILES=<lavapipe ICD> runs this case";
  }
  const size_t before = white(frame);
  input.gl_cursor->SetPosition(30, 30);
  EXPECT_GT(white(Frame()), before + 50) << "the HUD covers the arrow";
}
#endif
#endif  // IHS_TEST_HAVE_CAPTURE

TEST_F(VulkanDrmVkmsDual, AVtSwitchReachesTheSecondOutput) {
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1));
  VulkanDrmBackend* second = backend_->OutputForViewForTest(1);
  ASSERT_NE(second, nullptr);
  ASSERT_TRUE(PresentView(1, card_.mode_w[1], card_.mode_h[1]));
  second->SetFlipPendingForTest(true);
  backend_->OnSessionPaused();
  EXPECT_TRUE(second->SessionPaused());
  EXPECT_FALSE(second->FlipPendingForTest());
  backend_->OnSessionResumed(backend_->DrmFdForTest());
  EXPECT_FALSE(second->SessionPaused());
  const uint64_t before = second->PresentedFramesForTest();
  EXPECT_TRUE(PresentView(1, card_.mode_w[1], card_.mode_h[1]));
  EXPECT_GT(second->PresentedFramesForTest(), before);
}

// #1008: a lease of the dual card's connectors and their CRTCs, one engine on
// it with a view on each. Made from this process's own master fd, so it needs
// root, as the other vkms tests do.
class VulkanDrmVkmsDualLease : public VulkanDrmVkmsDual {
 protected:
  void SetUp() override {
    card_ = FindVkmsDual();
    if (card_.path.empty()) {
      GTEST_SKIP() << "no vkms card with two connected outputs "
                      "(sudo third_party/drm-cxx/scripts/vkms_dual.sh up)";
    }
    if (const char* prev = std::getenv(kAllowSoftware); prev != nullptr) {
      saved_allow_lease_ = prev;
    }
    ::setenv(kAllowSoftware, "1", 1);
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
    if (lease_fd_ >= 0) {
      ::close(lease_fd_);
    }
    if (card_fd_ >= 0) {
      ::close(card_fd_);
    }
    if (saved_allow_lease_) {
      ::setenv(kAllowSoftware, saved_allow_lease_->c_str(), 1);
    } else {
      ::unsetenv(kAllowSoftware);
    }
  }

  // Leases the first @p outputs connectors with their CRTCs and starts a
  // backend on the lease for the first of them.
  [[nodiscard]] bool Lease(const size_t outputs) {
    std::vector<uint32_t> objects;
    for (size_t i = 0; i < outputs; ++i) {
      objects.push_back(connector_[i]);
      objects.push_back(crtc_[i]);
    }
    lease_fd_ = drmModeCreateLease(card_fd_, objects.data(),
                                   static_cast<int>(objects.size()), O_CLOEXEC,
                                   &lessee_);
    if (lease_fd_ < 0) {
      return false;
    }
    backend_ = VulkanDrmBackend::Create(
        lease_fd_, /*fd_owner=*/nullptr, card_.path,
        /*enable_validation=*/false, "", /*rotation=*/0, connector_[0],
        [this] { return revoked_.load(std::memory_order_acquire); },
        drm_config::TriState::kAuto);
    if (backend_ == nullptr) {
      return false;
    }
    compositor_ = backend_->GetCompositorConfig();
    return compositor_.present_view_callback != nullptr;
  }

  void Revoke() {
    ASSERT_EQ(drmModeRevokeLease(card_fd_, lessee_), 0);
    revoked_.store(true, std::memory_order_release);
  }

  std::array<uint32_t, 2> connector_{};
  std::array<uint32_t, 2> crtc_{};

 private:
  // Each connector's id, and a CRTC apiece it can drive.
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
      const std::string name = ConnectorName(*conn);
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
  std::optional<std::string> saved_allow_lease_;
};

TEST_F(VulkanDrmVkmsDualLease, BothLeasedOutputsPresentUntilTheLeaseIsRevoked) {
  ASSERT_TRUE(Lease(2));
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1));
  VulkanDrmBackend* second = backend_->OutputForViewForTest(1);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(backend_->ScanoutCrtcForTest(), crtc_[0]);
  EXPECT_EQ(second->ScanoutCrtcForTest(), crtc_[1]);
  EXPECT_EQ(second->DrmFdForTest(), backend_->DrmFdForTest())
      << "the second output commits on the lease fd";
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(PresentView(0, card_.mode_w[0], card_.mode_h[0])) << i;
    ASSERT_TRUE(PresentView(1, card_.mode_w[1], card_.mode_h[1])) << i;
  }
  EXPECT_GE(backend_->PresentedFramesForTest(), 5u);
  EXPECT_GE(second->PresentedFramesForTest(), 5u);
  for (int i = 0; i < 100 && second->LastFlipNsForTest() == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_NE(second->LastFlipNsForTest(), 0u)
      << "no flip event reached the second output";

  Revoke();
  const uint64_t first_before = backend_->PresentedFramesForTest();
  const uint64_t second_before = second->PresentedFramesForTest();
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE(PresentView(0, card_.mode_w[0], card_.mode_h[0])) << i;
    EXPECT_TRUE(PresentView(1, card_.mode_w[1], card_.mode_h[1])) << i;
  }
  EXPECT_EQ(backend_->PresentedFramesForTest(), first_before);
  EXPECT_EQ(second->PresentedFramesForTest(), second_before)
      << "the second output kept committing on a revoked lease";
}

TEST_F(VulkanDrmVkmsDualLease, AConnectorOutsideTheLeaseIsRefused) {
  ASSERT_TRUE(Lease(1));
  EXPECT_FALSE(backend_->AddOutput(card_.connectors[1], 1));
  EXPECT_EQ(backend_->OutputForViewForTest(1), nullptr);
}

TEST_F(VulkanDrmVkmsDualLease, AnotherCardIsRefused) {
  ASSERT_TRUE(Lease(2));
  EXPECT_FALSE(backend_->AddOutput(card_.connectors[1], 1, 0, "/dev/null"));
}

// #1005: the planes each output of a card holds.
TEST(PlaneClaims, EachOutputSeesWhatTheOthersHold) {
  drm_kms_vulkan::PlaneClaims claims;
  int a = 0;
  int b = 0;
  int c = 0;
  EXPECT_TRUE(claims.HeldByOthers(&a).empty());
  claims.Set(&a, {31, 40});
  claims.Set(&b, {35, 40});
  EXPECT_EQ(claims.HeldByOthers(&a), (std::vector<uint32_t>{35, 40}));
  EXPECT_EQ(claims.HeldByOthers(&b), (std::vector<uint32_t>{31, 40}));
  EXPECT_EQ(claims.HeldByOthers(&c), (std::vector<uint32_t>{31, 35, 40}))
      << "sorted, each once";
  // A later commit replaces what an output holds.
  claims.Set(&a, {31});
  EXPECT_EQ(claims.HeldByOthers(&b), (std::vector<uint32_t>{31}));
  claims.Release(&a);
  EXPECT_TRUE(claims.HeldByOthers(&b).empty());
}

// Plane layers on both outputs of one card (#1005). Each holds the planes it
// armed and no other's, and neither commit fails for a plane the other holds.
// On vkms each CRTC has planes of its own; IHS_TEST_DRM_DUAL_CARD on a card
// whose overlays both CRTCs can take (a Raspberry Pi 5's vc4) is where two
// scenes would otherwise pick the same one.
class VulkanDrmVkmsDualPlanes : public VulkanDrmVkmsDual {
 protected:
  void SetUp() override {
    if (const char* prev = std::getenv(kPlaneLayersEnv); prev != nullptr) {
      saved_planes_ = prev;
    }
    ::setenv(kPlaneLayersEnv, "1", 1);
    VulkanDrmVkmsDual::SetUp();
  }
  void TearDown() override {
    VulkanDrmVkmsDual::TearDown();
    if (saved_planes_) {
      ::setenv(kPlaneLayersEnv, saved_planes_->c_str(), 1);
    } else {
      ::unsetenv(kPlaneLayersEnv);
    }
  }
  static constexpr const char* kPlaneLayersEnv = "IVI_DRMVK_PLANE_LAYERS";

 private:
  std::optional<std::string> saved_planes_;
};

TEST_F(VulkanDrmVkmsDualPlanes, EachOutputHoldsOnlyItsOwnPlanes) {
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1));
  VulkanDrmBackend* second = backend_->OutputForViewForTest(1);
  ASSERT_NE(second, nullptr);
  const drm_kms_vulkan::PlaneClaims* claims = backend_->PlaneClaimsForTest();
  ASSERT_NE(claims, nullptr);
  EXPECT_EQ(second->PlaneClaimsForTest(), claims) << "one per card";
  // More layers than a CRTC has planes of its own: on a Pi 5 each has two,
  // and the rest come from the overlays the CRTCs share. Two frames each:
  // what an output holds is settled by its first commit, and a 4K output's
  // three full-size layers per frame fill a Pi 5's 256 MB of CMA soon after.
  constexpr size_t kStores = 3;
  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(PresentView(0, card_.mode_w[0], card_.mode_h[0], kStores)) << i;
    ASSERT_TRUE(PresentView(1, card_.mode_w[1], card_.mode_h[1], kStores)) << i;
  }
  // With two outputs, what the one holds is what the other sees as held.
  const std::vector<uint32_t> first_holds = claims->HeldByOthers(second);
  const std::vector<uint32_t> second_holds =
      claims->HeldByOthers(backend_.get());
  EXPECT_FALSE(first_holds.empty());
  EXPECT_FALSE(second_holds.empty());
  for (const uint32_t p : first_holds) {
    EXPECT_EQ(std::count(second_holds.begin(), second_holds.end(), p), 0)
        << "plane " << p << " held by both";
  }
  // A card named for this test has overlays both CRTCs can take, and enough
  // of them: each output gets one for every layer. Without the claims the
  // second picks an overlay the first holds, the kernel turns the frame down,
  // and that output blends.
  if (std::getenv("IHS_TEST_DRM_DUAL_CARD") != nullptr) {
    EXPECT_EQ(first_holds.size(), kStores);
    EXPECT_EQ(second_holds.size(), kStores);
  }
  std::printf("[ planes  ] view 0 holds %zu plane(s), view 1 %zu\n",
              first_holds.size(), second_holds.size());
}

// #1009: an additional output whose connector goes away is not presented to;
// its view's frames are dropped until the connector is back.
TEST_F(VulkanDrmVkmsDual, AGoneOutputIsNotPresentedToUntilItIsBack) {
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1));
  VulkanDrmBackend* second = backend_->OutputForViewForTest(1);
  ASSERT_NE(second, nullptr);
  ASSERT_TRUE(PresentView(1, card_.mode_w[1], card_.mode_h[1]));

  // The primary's connector and a stranger's are not additional outputs.
  EXPECT_FALSE(backend_->OnAdditionalOutputRemoved(card_.connectors[0], ""));
  EXPECT_FALSE(backend_->OnAdditionalOutputRemoved("Virtual-99", ""));
  EXPECT_EQ(backend_->OnAdditionalOutputRemoved(card_.connectors[1], ""),
            std::optional<int64_t>(1));
  EXPECT_FALSE(backend_->OnAdditionalOutputRemoved(card_.connectors[1], ""))
      << "parked once";

  const uint64_t parked = second->PresentedFramesForTest();
  const uint64_t primary = backend_->PresentedFramesForTest();
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE(PresentView(1, card_.mode_w[1], card_.mode_h[1]))
        << "a dropped frame is not an error";
    EXPECT_TRUE(PresentView(0, card_.mode_w[0], card_.mode_h[0]));
  }
  EXPECT_EQ(second->PresentedFramesForTest(), parked);
  EXPECT_GT(backend_->PresentedFramesForTest(), primary)
      << "the other view goes on";

  // The connector is still connected on vkms, so it reads as back.
  const auto back =
      backend_->OnAdditionalOutputReturned(card_.connectors[1], "");
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(back->view_id, 1);
  EXPECT_EQ(back->width, card_.mode_w[1]);
  EXPECT_EQ(back->height, card_.mode_h[1]);
  EXPECT_FALSE(backend_->OnAdditionalOutputReturned(card_.connectors[1], ""))
      << "not parked any more";
  EXPECT_TRUE(PresentView(1, card_.mode_w[1], card_.mode_h[1]));
  EXPECT_GT(second->PresentedFramesForTest(), parked);
}

// A monitor swapped for one of another resolution (#1035): the output takes the
// new one with the first frame drawn at it. Run with the stores scanned out as
// they are, turned a quarter on the GPU, and on a plane per layer.
struct NewExtentCase {
  const char* name;
  int rotation;
  const char* env;  // set to 1 for the case, or null
  size_t stores;    // layers per frame
};

class VulkanDrmVkmsDualNewExtent
    : public VulkanDrmVkmsDual,
      public ::testing::WithParamInterface<NewExtentCase> {
 protected:
  void SetUp() override {
    if (GetParam().env != nullptr) {
      ::setenv(GetParam().env, "1", 1);
    }
    VulkanDrmVkmsDual::SetUp();
    if (IsSkipped()) {
      return;
    }
    if (!backend_->AddOutput(card_.connectors[1], 1, GetParam().rotation)) {
      GTEST_SKIP() << "no output at rotation " << GetParam().rotation;
    }
    second_ = backend_->OutputForViewForTest(1);
    ASSERT_NE(second_, nullptr);
    first_ = second_->ScanoutModeForTest();
  }
  void TearDown() override {
    VulkanDrmVkmsDual::TearDown();
    if (GetParam().env != nullptr) {
      ::unsetenv(GetParam().env);
    }
  }

  [[nodiscard]] std::optional<drmModeModeInfo> OtherExtent() const {
    std::optional<drmModeModeInfo> found;
    drmModeConnector* conn = drmModeGetConnector(
        backend_->DrmFdForTest(), second_->ScanoutConnectorForTest());
    if (conn == nullptr) {
      return found;
    }
    for (int m = 0; m < conn->count_modes && !found; ++m) {
      if (conn->modes[m].hdisplay != first_.hdisplay &&
          conn->modes[m].vdisplay != first_.vdisplay) {
        found = conn->modes[m];
      }
    }
    drmModeFreeConnector(conn);
    return found;
  }

  // One frame of view 1 laid out for @p mode.
  [[nodiscard]] bool PresentAt(const drmModeModeInfo& mode) const {
    const bool swap = GetParam().rotation == 90 || GetParam().rotation == 270;
    return PresentView(1, swap ? mode.vdisplay : mode.hdisplay,
                       swap ? mode.hdisplay : mode.vdisplay, GetParam().stores);
  }

  void ExpectCrtcAt(const drmModeModeInfo& mode) const {
    drmModeCrtc* crtc =
        drmModeGetCrtc(backend_->DrmFdForTest(), second_->ScanoutCrtcForTest());
    ASSERT_NE(crtc, nullptr);
    EXPECT_NE(crtc->mode_valid, 0);
    EXPECT_EQ(crtc->mode.hdisplay, mode.hdisplay);
    EXPECT_EQ(crtc->mode.vdisplay, mode.vdisplay);
    EXPECT_NE(crtc->buffer_id, 0u) << "nothing is being scanned out";
    drmModeFreeCrtc(crtc);
  }

  VulkanDrmBackend* second_{nullptr};
  drmModeModeInfo first_{};
};

TEST_P(VulkanDrmVkmsDualNewExtent, ItIsAdoptedWithTheFirstFrameDrawnAtIt) {
  const auto other = OtherExtent();
  if (!other) {
    GTEST_SKIP() << card_.connectors[1] << " offers one extent";
  }
  ASSERT_TRUE(PresentAt(first_));
  ASSERT_TRUE(PresentAt(first_));
  ASSERT_TRUE(backend_->OnAdditionalOutputRemoved(card_.connectors[1], ""));
  ASSERT_TRUE(backend_->OnAdditionalOutputReturned(card_.connectors[1], ""));

  ASSERT_EQ(second_->RequestModeChange(*other),
            VulkanDrmBackend::ModeDivergence::kExtent);
  const bool swap = GetParam().rotation == 90 || GetParam().rotation == 270;
  const auto views = backend_->AdditionalViews();
  ASSERT_EQ(views.size(), 1u);
  EXPECT_EQ(views[0].width, swap ? other->vdisplay : other->hdisplay);
  EXPECT_EQ(views[0].height, swap ? other->hdisplay : other->vdisplay);
  EXPECT_EQ(views[0].physical.width_px, other->hdisplay);
  EXPECT_EQ(views[0].physical.height_px, other->vdisplay);

  // Drawn before the engine heard: dropped, and the change still waits.
  const uint64_t before = second_->PresentedFramesForTest();
  EXPECT_TRUE(PresentAt(first_)) << "a dropped frame is not an error";
  EXPECT_EQ(second_->PresentedFramesForTest(), before);
  EXPECT_TRUE(second_->ModeChangePendingForTest());

  ASSERT_TRUE(PresentAt(*other));
  EXPECT_FALSE(second_->ModeChangePendingForTest());
  ExpectCrtcAt(*other);
  for (int i = 0; i < 8; ++i) {
    ASSERT_TRUE(PresentAt(*other)) << "frame " << i;
    ASSERT_TRUE(PresentView(0, card_.mode_w[0], card_.mode_h[0])) << i;
  }
  EXPECT_EQ(second_->PresentedFramesForTest(), before + 9);
  ExpectCrtcAt(*other);
}

// Every round frees the old buffers and allocates new ones, so a leak or a
// stale framebuffer shows up on a later one.
TEST_P(VulkanDrmVkmsDualNewExtent, ItCanChangeBackAndForth) {
  const auto other = OtherExtent();
  if (!other) {
    GTEST_SKIP() << card_.connectors[1] << " offers one extent";
  }
  ASSERT_TRUE(PresentAt(first_));
  for (int round = 0; round < 6; ++round) {
    const drmModeModeInfo& want = round % 2 == 0 ? *other : first_;
    ASSERT_EQ(second_->RequestModeChange(want),
              VulkanDrmBackend::ModeDivergence::kExtent);
    for (int i = 0; i < 4; ++i) {
      ASSERT_TRUE(PresentAt(want)) << "round " << round << " frame " << i;
    }
    ExpectCrtcAt(want);
  }
}

// Swapped and swapped back before a frame went out: nothing to adopt.
TEST_P(VulkanDrmVkmsDualNewExtent, ChangedBackBeforeAFrameIsNoChange) {
  const auto other = OtherExtent();
  if (!other) {
    GTEST_SKIP() << card_.connectors[1] << " offers one extent";
  }
  ASSERT_TRUE(PresentAt(first_));
  ASSERT_EQ(second_->RequestModeChange(*other),
            VulkanDrmBackend::ModeDivergence::kExtent);
  ASSERT_EQ(second_->RequestModeChange(first_),
            VulkanDrmBackend::ModeDivergence::kExtent);
  const uint64_t before = second_->PresentedFramesForTest();
  ASSERT_TRUE(PresentAt(first_));
  EXPECT_EQ(second_->PresentedFramesForTest(), before + 1);
  ExpectCrtcAt(first_);
}

// A resolution the display refuses parks the output rather than failing every
// frame, and its connector's next change brings it back.
TEST_P(VulkanDrmVkmsDualNewExtent, OneTheDisplayRefusesParksTheOutput) {
  ASSERT_TRUE(PresentAt(first_));
  drmModeModeInfo bad = first_;
  bad.hdisplay = static_cast<uint16_t>(first_.hdisplay / 2);
  bad.vdisplay = static_cast<uint16_t>(first_.vdisplay / 2);
  bad.htotal = 1;  // less than hdisplay: never a valid timing
  ASSERT_EQ(second_->RequestModeChange(bad),
            VulkanDrmBackend::ModeDivergence::kExtent);
  (void)PresentAt(bad);
  const uint64_t parked = second_->PresentedFramesForTest();
  EXPECT_TRUE(PresentAt(bad)) << "a dropped frame is not an error";
  EXPECT_EQ(second_->PresentedFramesForTest(), parked);
  EXPECT_TRUE(PresentView(0, card_.mode_w[0], card_.mode_h[0]));

  ASSERT_TRUE(backend_->OnAdditionalOutputReturned(card_.connectors[1], ""));
  ASSERT_TRUE(PresentAt(first_));
  EXPECT_GT(second_->PresentedFramesForTest(), parked);
  ExpectCrtcAt(first_);
}

INSTANTIATE_TEST_SUITE_P(
    Paths,
    VulkanDrmVkmsDualNewExtent,
    ::testing::Values(
        NewExtentCase{"Scanout", 0, nullptr, 1},
        NewExtentCase{"Blend", 0, nullptr, 2},
        NewExtentCase{"TurnedOnGpu", 90, "IVI_DRMVK_GPU_ROTATION", 1},
        NewExtentCase{"PlaneLayers", 0, "IVI_DRMVK_PLANE_LAYERS", 1}),
    [](const ::testing::TestParamInfo<NewExtentCase>& info) {
      return std::string(info.param.name);
    });

// A session resume reopens every output it paused, but not one that is gone.
TEST_F(VulkanDrmVkmsDual, ASessionResumeLeavesAGoneOutputParked) {
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 1));
  VulkanDrmBackend* second = backend_->OutputForViewForTest(1);
  ASSERT_NE(second, nullptr);
  ASSERT_TRUE(backend_->OnAdditionalOutputRemoved(card_.connectors[1], ""));
  backend_->OnSessionPaused();
  backend_->OnSessionResumed(backend_->DrmFdForTest());
  const uint64_t parked = second->PresentedFramesForTest();
  EXPECT_TRUE(PresentView(1, card_.mode_w[1], card_.mode_h[1]));
  EXPECT_EQ(second->PresentedFramesForTest(), parked);
}

// A connected Virtual connector on a vkms card other than @p not_path, with
// its first mode. Empty path when there is none.
struct VkmsOther {
  std::string path;
  std::string connector;
  uint32_t mode_w = 0;
  uint32_t mode_h = 0;
};

VkmsOther FindOtherVkms(const std::string& not_path) {
  for (int i = 0; i < 8; ++i) {
    const std::string path = "/dev/dri/card" + std::to_string(i);
    if (path == not_path) {
      continue;
    }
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
    VkmsOther out;
    if (is_vkms) {
      if (drmModeRes* res = drmModeGetResources(fd); res != nullptr) {
        for (int c = 0; c < res->count_connectors && out.path.empty(); ++c) {
          drmModeConnector* conn = drmModeGetConnector(fd, res->connectors[c]);
          if (conn == nullptr) {
            continue;
          }
          if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0 &&
              conn->connector_type == DRM_MODE_CONNECTOR_VIRTUAL) {
            out.path = path;
            out.connector =
                "Virtual-" + std::to_string(conn->connector_type_id);
            out.mode_w = conn->modes[0].hdisplay;
            out.mode_h = conn->modes[0].vdisplay;
          }
          drmModeFreeConnector(conn);
        }
        drmModeFreeResources(res);
      }
    }
    ::close(fd);
    if (!out.path.empty()) {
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

// One engine across two cards (#968): the primary on the dual vkms card, an
// additional output on another vkms card.
class VulkanDrmVkmsCrossCard : public VulkanDrmVkmsDual {
 protected:
  void SetUp() override {
    VulkanDrmVkmsDual::SetUp();
    if (IsSkipped()) {
      return;
    }
    other_ = FindOtherVkms(card_.path);
    if (other_.path.empty()) {
      GTEST_SKIP() << "no second vkms card with a connected output "
                      "(modprobe vkms gives one; vkms_dual.sh up the other)";
    }
  }

  VkmsOther other_;
};

TEST_F(VulkanDrmVkmsCrossCard, AnOutputOnAnotherCardHasThatCardsFd) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  const auto views = backend_->AdditionalViews();
  ASSERT_EQ(views.size(), 1u);
  EXPECT_EQ(views[0].view_id, 1);
  EXPECT_EQ(views[0].width, other_.mode_w);
  EXPECT_EQ(views[0].height, other_.mode_h);
  EXPECT_EQ(views[0].output_name, other_.connector);
  VulkanDrmBackend* other = backend_->OutputForViewForTest(1);
  ASSERT_NE(other, nullptr);
  EXPECT_NE(other->DrmFdForTest(), backend_->DrmFdForTest());
  EXPECT_EQ(backend_->OtherCards(), std::vector<std::string>{other_.path});
  // The primary's card still has its second CRTC free: the other card's
  // output took none of this card's.
  EXPECT_TRUE(backend_->AddOutput(card_.connectors[1], 2));
  EXPECT_EQ(backend_->OtherCards().size(), 1u);
}

TEST_F(VulkanDrmVkmsCrossCard, EachCardPresentsItsViewAndReadsItsFlips) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  VulkanDrmBackend* other = backend_->OutputForViewForTest(1);
  ASSERT_NE(other, nullptr);
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(PresentView(0, card_.mode_w[0], card_.mode_h[0])) << i;
    ASSERT_TRUE(PresentView(1, other_.mode_w, other_.mode_h)) << i;
  }
  EXPECT_GE(backend_->PresentedFramesForTest(), 5u);
  EXPECT_GE(other->PresentedFramesForTest(), 5u);
  // Its flips arrive on its own card's fd, which the primary does not read.
  for (int i = 0; i < 100 && other->LastFlipNsForTest() == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_NE(other->LastFlipNsForTest(), 0u)
      << "no flip event reached the output on the other card";
}

// A resume names its card: the other card's output comes back on that card's
// alone, and the primary's card's on its own.
TEST_F(VulkanDrmVkmsCrossCard, AResumeReachesOnlyTheOutputsOnItsCard) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  VulkanDrmBackend* other = backend_->OutputForViewForTest(1);
  ASSERT_NE(other, nullptr);
  ASSERT_TRUE(PresentView(1, other_.mode_w, other_.mode_h));
  backend_->OnSessionPaused();
  EXPECT_TRUE(backend_->SessionPaused());
  EXPECT_TRUE(other->SessionPaused());
  backend_->OnSessionResumed(backend_->DrmFdForTest());
  EXPECT_FALSE(backend_->SessionPaused());
  EXPECT_TRUE(other->SessionPaused()) << "resumed on the other card's behalf";
  backend_->OnSessionResumed(other_.path, other->DrmFdForTest());
  EXPECT_FALSE(other->SessionPaused());
  const uint64_t before = other->PresentedFramesForTest();
  EXPECT_TRUE(PresentView(1, other_.mode_w, other_.mode_h));
  EXPECT_GT(other->PresentedFramesForTest(), before);
}

// Connector names repeat across cards, so a reconfigure is matched by card
// too: the other card's connector named without its card is not this
// backend's.
// Planes are a card's own: an output on another card claims from its own set
// (#1005).
TEST_F(VulkanDrmVkmsCrossCard, EachCardHasItsOwnPlaneClaims) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  VulkanDrmBackend* other = backend_->OutputForViewForTest(1);
  ASSERT_NE(other, nullptr);
  ASSERT_NE(other->PlaneClaimsForTest(), nullptr);
  EXPECT_NE(other->PlaneClaimsForTest(), backend_->PlaneClaimsForTest());
}

TEST_F(VulkanDrmVkmsCrossCard, AReconfigureIsMatchedByCard) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  EXPECT_FALSE(backend_->OnAdditionalOutputReconfigured(other_.connector, ""));
  EXPECT_FALSE(
      backend_->OnAdditionalOutputReconfigured(other_.connector, card_.path));
  // Its own card, but nothing moved.
  EXPECT_FALSE(
      backend_->OnAdditionalOutputReconfigured(other_.connector, other_.path));
}

// Gone and back on another card, matched by card as a reconfigure is (#1009).
TEST_F(VulkanDrmVkmsCrossCard, AGoneOutputIsMatchedByCard) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  EXPECT_FALSE(backend_->OnAdditionalOutputRemoved(other_.connector, ""));
  EXPECT_FALSE(
      backend_->OnAdditionalOutputRemoved(other_.connector, card_.path));
  EXPECT_EQ(backend_->OnAdditionalOutputRemoved(other_.connector, other_.path),
            std::optional<int64_t>(1));
  EXPECT_FALSE(backend_->OnAdditionalOutputReturned(other_.connector, ""));
  const auto back =
      backend_->OnAdditionalOutputReturned(other_.connector, other_.path);
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(back->view_id, 1);
}

// With its outputs all gone another process can have the card (#1035), and
// while one has it an output that is back waits.
TEST_F(VulkanDrmVkmsCrossCard, ACardWithNoOutputLeftIsGivenUpAndTakenAgain) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  VulkanDrmBackend* other = backend_->OutputForViewForTest(1);
  ASSERT_NE(other, nullptr);
  ASSERT_TRUE(PresentView(1, other_.mode_w, other_.mode_h));
  EXPECT_EQ(TakeMaster(other_.path), -1);
  for (int round = 0; round < 3; ++round) {
    ASSERT_TRUE(
        backend_->OnAdditionalOutputRemoved(other_.connector, other_.path));
    const int theirs = TakeMaster(other_.path);
    ASSERT_GE(theirs, 0) << "round " << round << ": the card is still held";
    EXPECT_FALSE(
        backend_->OnAdditionalOutputReturned(other_.connector, other_.path));
    EXPECT_TRUE(PresentView(1, other_.mode_w, other_.mode_h));
    ::close(theirs);
    ASSERT_TRUE(
        backend_->OnAdditionalOutputReturned(other_.connector, other_.path));
    EXPECT_EQ(TakeMaster(other_.path), -1);
    const uint64_t before = other->PresentedFramesForTest();
    for (int i = 0; i < 4; ++i) {
      ASSERT_TRUE(PresentView(1, other_.mode_w, other_.mode_h)) << i;
      ASSERT_TRUE(PresentView(0, card_.mode_w[0], card_.mode_h[0])) << i;
    }
    EXPECT_GE(other->PresentedFramesForTest(), before + 3);
    for (int i = 0; i < 100 && other->LastFlipNsForTest() == 0; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_NE(other->LastFlipNsForTest(), 0u) << "its flips are not read again";
  }
}

// The engine goes on with a suspended view: stores it held when the card went,
// and frames it draws meanwhile.
TEST_F(VulkanDrmVkmsCrossCard, TheEngineKeepsItsStoresWhileTheCardIsAway) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  const auto create = [&](FlutterBackingStore& bs) {
    FlutterBackingStoreConfig cfg{};
    cfg.struct_size = sizeof(FlutterBackingStoreConfig);
    cfg.size = FlutterSize{static_cast<double>(other_.mode_w),
                           static_cast<double>(other_.mode_h)};
    cfg.view_id = 1;
    return compositor_.create_backing_store_callback(&cfg, &bs,
                                                     compositor_.user_data);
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
    info.user_data = compositor_.user_data;
    return compositor_.present_view_callback(&info);
  };
  const auto collect = [&](FlutterBackingStore& bs) {
    return compositor_.collect_backing_store_callback(&bs,
                                                      compositor_.user_data);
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
  EXPECT_TRUE(collect(before)) << "a store from before the card went";
  const VulkanDrmBackend* other = backend_->OutputForViewForTest(1);
  EXPECT_EQ(other->PresentedFramesForTest(), 0u);
  EXPECT_TRUE(PresentView(1, other_.mode_w, other_.mode_h));
  EXPECT_EQ(other->PresentedFramesForTest(), 1u);
}

// The engine presents on its raster thread while the platform thread gives the
// card up and takes it again.
TEST_F(VulkanDrmVkmsCrossCard, TheCardComesAndGoesUnderThePresents) {
  ASSERT_TRUE(backend_->AddOutput(other_.connector, 1, 0, other_.path));
  const FlutterCompositor& engine = compositor_;
  std::atomic<bool> stop{false};
  std::atomic<int> failed{0};
  std::thread raster([&] {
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

// The cards the other way round: both additional outputs on the dual card.
TEST_F(VulkanDrmVkmsCrossCard, TheCardGoesWithTheLastAndComesWithEither) {
  backend_ = VulkanDrmBackend::Create(
      other_.path, /*enable_validation=*/false, /*session=*/nullptr,
      /*shared_device=*/nullptr, "", other_.connector, /*rotation=*/0);
  ASSERT_NE(backend_, nullptr);
  compositor_ = backend_->GetCompositorConfig();
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[0], 1, 0, card_.path));
  ASSERT_TRUE(backend_->AddOutput(card_.connectors[1], 2, 0, card_.path));
  const homescreen::ViewInput input = backend_->InputForView(1);
  for (const int first : {1, 0}) {
    ASSERT_TRUE(
        backend_->OnAdditionalOutputRemoved(card_.connectors[0], card_.path));
    EXPECT_EQ(TakeMaster(card_.path), -1) << "one output is still there";
    ASSERT_TRUE(PresentView(2, card_.mode_w[1], card_.mode_h[1]));
    ASSERT_TRUE(
        backend_->OnAdditionalOutputRemoved(card_.connectors[1], card_.path));
    const int theirs = TakeMaster(card_.path);
    ASSERT_GE(theirs, 0);
    ::close(theirs);
    // The seat does not know, and goes on moving it.
    if (input.cursor != nullptr) {
      input.cursor->Move(5, 5);
    }
    for (const int i : {first, 1 - first}) {
      ASSERT_TRUE(backend_->OnAdditionalOutputReturned(card_.connectors[i],
                                                       card_.path));
      ASSERT_TRUE(PresentView(i + 1, card_.mode_w[i], card_.mode_h[i]));
      // One that has not come back yet is drawn, not shown.
      ASSERT_TRUE(PresentView(2 - i, card_.mode_w[1 - i], card_.mode_h[1 - i]));
    }
    EXPECT_NE(backend_->OutputForViewForTest(1)->ScanoutCrtcForTest(),
              backend_->OutputForViewForTest(2)->ScanoutCrtcForTest());
    EXPECT_EQ(backend_->InputForView(1).cursor, input.cursor);
    if (input.cursor != nullptr) {
      input.cursor->Move(50, 50);
      EXPECT_NE(input.cursor->plane_id(), 0u);
    }
  }
}

#endif  // BUILD_COMPOSITOR
