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
 * A platform-view producer that exists to be measured.
 *
 * It hands the registry a ring of dma-bufs carrying a moving pattern at the
 * display rate -- the shape a camera or a video decoder has, minus the decode.
 * That is enough to put a real platform-view layer in the scene, which is the
 * thing the compositor path exists for: with a compositor the layer is imported
 * and placed as its own layer, without one it has nowhere to go and the scene
 * is Flutter's alone.
 *
 * Deliberately CPU-filled. A GL or Vulkan producer would measure the producer's
 * renderer as much as the shell's composition, and the question here is what
 * the shell does with a layer, not how fast we can draw one.
 *
 * Load it over FFI and call pv_bench_register() from the platform thread; then
 * put up a platform view of type "pv_bench". See lib/main.dart.
 *
 * PV_BENCH_SHM=1 fills the host's SOFTWARE_SHM buffers instead of its own ring
 * (ABI 1.19): the CPU floor, imported and composited the same way.
 */

#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cerrno>
#include <cstddef>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string_view>
#include <thread>
#include <vector>

#include <drm_fourcc.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>

#include "ihs/platform_view.h"

namespace {

constexpr uint32_t kRingSlots = 3;
constexpr int kFenceWaitMs = 100;
constexpr auto kFramePeriod = std::chrono::microseconds(16667);

void Log(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fprintf(stderr, "[pv_bench] ");
  vfprintf(stderr, fmt, ap);
  fprintf(stderr, "\n");
  fflush(stderr);
  va_end(ap);
}

/*
 * Wait for a release fence, then close it. Bounded: a registry that stops
 * releasing must not park this thread forever, and a torn frame beats a hang
 * in a benchmark whose whole output is a frame rate.
 */
bool WaitAndCloseFence(int fd) {
  if (fd < 0) {
    return true;
  }
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(kFenceWaitMs);
  pollfd pfd{fd, POLLIN, 0};
  for (;;) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    const int timeout = left.count() > 0 ? static_cast<int>(left.count()) : 0;
    const int rc = poll(&pfd, 1, timeout);
    // Against a deadline, not a fresh interval per pass: restarting the full
    // timeout on each EINTR is how a bounded wait becomes unbounded.
    if (rc != -1 || errno != EINTR || timeout == 0) {
      break;
    }
  }
  ::close(fd);
  return (pfd.revents & POLLIN) != 0;
}

// DMA_BUF_IOCTL_SYNC, retried as the kernel asks.
void DmabufSync(int fd, uint64_t flags) {
  dma_buf_sync sync{};
  sync.flags = flags;
  while (::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) != 0 &&
         (errno == EINTR || errno == EAGAIN)) {
  }
}

/* One ring buffer: allocated once, handed over many times. A linear buffer is
 * mapped once; a tiled one is mapped for each fill (see remap). */
struct Slot {
  gbm_bo* bo = nullptr;
  int fd = -1;
  uint32_t stride = 0;     /* the dma-buf's stride, what the registry imports */
  uint32_t map_stride = 0; /* what the CPU mapping uses; usually the same */
  void* map = nullptr;
  void* map_data = nullptr;
  uint64_t modifier = DRM_FORMAT_MOD_INVALID;
  uint32_t planes = 1;
  /* The rows allocated, which can be more than the frame's (see AllocRing). A
   * tiled buffer is described at this height and cropped to the frame. */
  uint32_t alloc_height = 0;
  int release_fence = -1;
  bool submitted = false;
  /* A SOFTWARE_SHM buffer: the host's, mapped with mmap rather than gbm, and
   * written between DMA_BUF_IOCTL_SYNC calls. */
  bool shm = false;
  /* From a CMA heap (PV_BENCH_CMA), mapped and written the same way. */
  bool cma = false;
  size_t map_bytes = 0;
  /* Not linear: gbm_bo_map gives a linear staging copy that reaches the buffer
   * only on gbm_bo_unmap, so each fill maps, writes and unmaps (#872). */
  bool remap = false;
};

class BenchView {
 public:
  BenchView(IhsPlatformView* view, uint32_t width, uint32_t height)
      : view_(view),
        width_(width ? width : 640),
        height_(height ? height : 360) {
    if (const char* env = ::getenv("PV_BENCH_LAYERS"); env != nullptr) {
      const long n = std::strtol(env, nullptr, 10);  // junk reads as 0 -> 1
      layers_ = n < 1 ? 1u : n > 3 ? 3u : static_cast<uint32_t>(n);
    }
    if (const char* env = ::getenv("PV_BENCH_MARK"); env != nullptr) {
      mark_ = std::strcmp(env, "1") == 0;
    }
    // The shell this runs in may predate layer lists; say so rather than
    // measuring something other than what was asked for.
    if (layers_ > 1 && ihs_pv_submit_layers == nullptr) {
      Log("PV_BENCH_LAYERS=%u, but this shell has no ihs_pv_submit_layers; "
          "submitting one layer",
          layers_);
      layers_ = 1;
    } else if (layers_ > 1) {
      Log("submitting %u layers per frame", layers_);
    }
  }

  ~BenchView() { Stop(); }

  bool Start() {
    /*
     * Ask before assuming. Which format+modifier pairs the backend can import
     * is a property of the GPU, not of the format: a device whose texture unit
     * cannot address a linear image imports nothing linear, however ordinary
     * XRGB8888 looks.
     */
    IhsPvCapabilities caps{};
    caps.struct_size = sizeof(caps);
    if (ihs_pv_query_capabilities(&caps) != IHS_PV_OK) {
      Log("capability query failed; nothing to negotiate against");
      return false;
    }
    shm_ = [] {
      const char* env = ::getenv("PV_BENCH_SHM");
      return env != nullptr && env[0] == '1' && env[1] == '\0';
    }();
    cma_ = [] {
      const char* env = ::getenv("PV_BENCH_CMA");
      return env != nullptr && env[0] == '1' && env[1] == '\0';
    }();
    if (shm_ && layers_ > 1) {
      Log("PV_BENCH_SHM=1 submits one layer: SOFTWARE_SHM takes no layer list");
      layers_ = 1;
    }
    Log("backend=%s kinds=0x%x explicit_sync=%u formats=%zu",
        caps.backend_key ? caps.backend_key : "?", caps.kinds,
        caps.explicit_sync, caps.format_count);

    /* Only the packed 32-bit RGB ones: this producer fills pixels on the CPU
     * and has no business emitting YUV. */
    std::vector<IhsFormatModifier> wanted;
    for (size_t i = 0; i < caps.format_count; ++i) {
      const IhsFormatModifier& f = caps.formats[i];
      if (f.fourcc == DRM_FORMAT_XRGB8888 || f.fourcc == DRM_FORMAT_ARGB8888 ||
          f.fourcc == DRM_FORMAT_XBGR8888 || f.fourcc == DRM_FORMAT_ABGR8888) {
        Log("offered fourcc %#x modifier %#llx", f.fourcc,
            static_cast<unsigned long long>(f.modifier));
        wanted.push_back(f);
      }
    }
    if (wanted.empty()) {
      Log("no packed RGB format offered; nothing this producer can fill");
      return false;
    }
    /*
     * The grant is the first of these the backend offers, so the order here
     * decides the layout. This producer writes every pixel on the CPU, and a
     * tiled buffer filled through gbm_bo_map is tiled again on every unmap: at
     * 1280x1440 on a Pi 5 that is 4 to 5 ms a frame against 1 to 2 for a
     * linear one. So linear goes first. PV_BENCH_TILED=1 keeps the backend's
     * order, for measuring the tiled import; a backend that offers nothing
     * linear gets a tiled buffer either way.
     */
    const bool keep_tiled = [] {
      const char* env = ::getenv("PV_BENCH_TILED");
      return env != nullptr && env[0] == '1' && env[1] == '\0';
    }();
    if (!keep_tiled) {
      std::stable_partition(wanted.begin(), wanted.end(),
                            [](const IhsFormatModifier& f) {
                              return f.modifier == DRM_FORMAT_MOD_LINEAR;
                            });
    }

    if (!shm_ && !OpenGbm()) {
      Log("no gbm device; nothing to submit");
      return false;
    }

    IhsPvRequirements req{};
    req.struct_size = sizeof(req);
    /*
     * Import is the kind the compositor path composes, and the one being
     * measured. The floor stays in the mask so a backend without import still
     * runs -- it just is not measuring the same path, and the granted-kind log
     * below says which one it got. DRM_PLANE is deliberately not asked for: it
     * is offered only on drm-kms-egl, so including it would silently measure a
     * different path on the EGL backend than on the Vulkan one.
     */
    req.kinds = IHS_PV_KIND_TEXTURE_DMABUF_IMPORT | IHS_PV_KIND_SOFTWARE_SHM;
    /*
     * PV_BENCH_DRM_PLANE=1 measures the direct-scanout path instead of the
     * composited one. Off by default so the numbers above stay comparable
     * across backends; the granted-kind log says which path a run actually
     * took, and asking is not getting.
     *
     * Expressed as a preference, with import and shm left in the mask. Before
     * 1.17 this had to request DRM_PLANE *alone* -- the default order ranks
     * import above it, so a producer that also accepted import could never be
     * granted a plane (#673) -- which meant a plane run had no fallback and
     * failed outright wherever no plane was available.
     */
    const bool want_plane = [] {
      const char* env = ::getenv("PV_BENCH_DRM_PLANE");
      return env != nullptr && env[0] == '1' && env[1] == '\0';
    }();
    if (want_plane) {
      req.kinds |= IHS_PV_KIND_DRM_PLANE;
      req.preferred_kind = IHS_PV_KIND_DRM_PLANE;
    }
    if (shm_) {
      req.preferred_kind = IHS_PV_KIND_SOFTWARE_SHM;
    }
    req.formats = wanted.data();
    req.format_count = wanted.size();
    req.needs_alpha = 0;
    req.sync = IHS_PV_SYNC_EXPLICIT_PREFERRED;
    req.z_order = IHS_PV_Z_INLINE;

    IhsPvGrant grant{};
    grant.struct_size = sizeof(grant);
    const int rc = ihs_pv_negotiate(view_, &req, &grant);
    if (rc != IHS_PV_OK) {
      Log("negotiate failed: %d", rc);
      return false;
    }
    Log("grant kind=0x%x sync=%u fourcc=%#x modifier %#llx for %ux%u",
        grant.granted_kind, grant.sync, grant.format.fourcc,
        static_cast<unsigned long long>(grant.format.modifier), width_,
        height_);
    format_ = grant.format;
    if (want_plane) {
      // Say plainly which one arrived: a plane run that silently fell back to
      // import measures the composited path under the plane run's name.
      Log(grant.granted_kind == IHS_PV_KIND_DRM_PLANE
              ? "PV_BENCH_DRM_PLANE=1: granted a DRM plane (direct scanout)"
              : "PV_BENCH_DRM_PLANE=1 but the grant is NOT a plane: this run "
                "measures the composited path");
    } else if (shm_) {
      if (grant.granted_kind != IHS_PV_KIND_SOFTWARE_SHM) {
        Log("PV_BENCH_SHM=1 but the grant is NOT SOFTWARE_SHM");
        return false;
      }
    } else if (grant.granted_kind != IHS_PV_KIND_TEXTURE_DMABUF_IMPORT) {
      Log("not a dma-buf import grant: the plane path is NOT being measured");
    }

    if (!(shm_ ? AdoptShmSlots() : cma_ ? AllocCmaRing() : AllocRing())) {
      return false;
    }

    running_.store(true, std::memory_order_release);
    StartQueueIdler();
    thread_ = std::thread([this] { Run(); });
    return true;
  }

  /*
   * PV_BENCH_QUEUE_IDLE=1: idle the shell's Vulkan queue once a frame from a
   * thread of our own, as a Vulkan producer does when it has no acquire fence
   * to wait on instead (its renderer's flush-and-wait). The call goes through
   * the resolver the shell hands plugins, so it is the shell's interposed
   * vkQueueWaitIdle, on the queue the engine is submitting to. It measures
   * what that costs the shell: run it against IVI_VK_QUEUE_IDLE=locked, which
   * holds the queue lock for the whole idle.
   *
   * The handles are declared here rather than taken from vulkan.h, which this
   * producer otherwise has no use for: both are dispatchable handles, which
   * are pointers, and VkResult is an int.
   */
  using VoidFn = void (*)();
  using GetInstanceProcAddrFn = VoidFn (*)(void* instance, const char* name);
  using QueueWaitIdleFn = int (*)(void* queue);

  void StartQueueIdler() {
    const char* env = ::getenv("PV_BENCH_QUEUE_IDLE");
    if (env == nullptr || env[0] == '0' || env[0] == '\0') {
      return;
    }
    IhsVulkanContext vk{};
    vk.struct_size = sizeof(vk);
    if (ihs_pv_vulkan_context(&vk) != IHS_PV_OK || vk.queue == nullptr ||
        vk.get_instance_proc_addr == nullptr) {
      Log("PV_BENCH_QUEUE_IDLE: no Vulkan context from this backend; ignored");
      return;
    }
    const auto gipa =
        reinterpret_cast<GetInstanceProcAddrFn>(vk.get_instance_proc_addr);
    const auto idle =
        reinterpret_cast<QueueWaitIdleFn>(gipa(vk.instance, "vkQueueWaitIdle"));
    if (idle == nullptr) {
      Log("PV_BENCH_QUEUE_IDLE: vkQueueWaitIdle did not resolve; ignored");
      return;
    }
    Log("PV_BENCH_QUEUE_IDLE: idling the shell's queue once a frame");
    idler_ = std::thread([this, idle, queue = vk.queue] {
      auto next = std::chrono::steady_clock::now();
      while (running_.load(std::memory_order_acquire)) {
        next += kFramePeriod;
        const auto began = std::chrono::steady_clock::now();
        const int result = idle(queue);
        const auto ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - began)
                .count());
        idles_.fetch_add(1, std::memory_order_relaxed);
        idle_ns_.fetch_add(ns, std::memory_order_relaxed);
        uint64_t worst = idle_max_ns_.load(std::memory_order_relaxed);
        while (ns > worst && !idle_max_ns_.compare_exchange_weak(
                                 worst, ns, std::memory_order_relaxed)) {
        }
        if (result != 0) {
          idle_errors_.fetch_add(1, std::memory_order_relaxed);
        }
        std::this_thread::sleep_until(next);
      }
    });
  }

  void Stop() {
    const bool was_running =
        running_.exchange(false, std::memory_order_acq_rel);
    if (idler_.joinable()) {
      idler_.join();
    }
    if (was_running && thread_.joinable()) {
      thread_.join();
    }
    for (Slot& s : slots_) {
      WaitAndCloseFence(s.release_fence);
      s.release_fence = -1;
      if (s.map && (s.shm || s.cma)) {
        ::munmap(s.map, s.map_bytes);
      } else if (s.map) {
        gbm_bo_unmap(s.bo, s.map_data);
      }
      if (s.fd >= 0) {
        ::close(s.fd);
      }
      if (s.bo) {
        gbm_bo_destroy(s.bo);
      }
    }
    slots_.clear();
    if (gbm_) {
      gbm_device_destroy(gbm_);
      gbm_ = nullptr;
    }
    if (drm_fd_ >= 0) {
      ::close(drm_fd_);
      drm_fd_ = -1;
    }
  }

  /*
   * Size changes are logged and ignored. Reallocating mid-run would make the
   * numbers describe two different workloads; the app pins the view size.
   */
  void Resize(uint32_t w, uint32_t h) {
    if (w != width_ || h != height_) {
      Log("resize %ux%u ignored; still submitting %ux%u", w, h, width_,
          height_);
    }
  }

  // IhsPvCallbacks::presented, on the shell's display thread.
  void Presented(const uint32_t flags) {
    presented_.fetch_add(1, std::memory_order_relaxed);
    if ((flags & IHS_PV_PRESENTED_ZERO_COPY) != 0U) {
      zero_copy_.fetch_add(1, std::memory_order_relaxed);
    }
  }

  void Suspend(bool suspended) {
    suspended_.store(suspended, std::memory_order_release);
    Log("%s", suspended ? "suspended" : "resumed");
  }

 private:
  bool OpenGbm() {
    /*
     * Which node the buffers come from decides whether the shell can import
     * them at all, and the answer is per-platform: a split display/render SoC
     * has one device that scans out and another that renders, and only one of
     * them allocates something the compositor's Vulkan device will take. So it
     * is selectable, with the render node first -- opening a card node while
     * the shell owns it is how a producer takes the display away from the thing
     * it is supposed to be feeding.
     */
    const char* forced = ::getenv("PV_BENCH_DRM_NODE");
    const char* candidates[] = {forced, "/dev/dri/renderD128",
                                "/dev/dri/renderD129"};
    for (const char* node : candidates) {
      if (node == nullptr) {
        continue;
      }
      if (forced != nullptr && node != forced) {
        break;  // an explicit node is a request, not a preference
      }
      drm_fd_ = ::open(node, O_RDWR | O_CLOEXEC);
      if (drm_fd_ < 0) {
        continue;
      }
      gbm_ = gbm_create_device(drm_fd_);
      if (gbm_) {
        Log("allocating on %s", node);
        return true;
      }
      ::close(drm_fd_);
      drm_fd_ = -1;
    }
    return false;
  }

  /*
   * The host's buffers for a SOFTWARE_SHM grant: borrowed fds, so each is
   * dup'd for the life of the slot, and mapped for the image plus the row of
   * room the host allocates beyond it.
   */
  bool AdoptShmSlots() {
    int fds[4] = {-1, -1, -1, -1};
    size_t stride = 0;
    const size_t n = ihs_pv_grant_shm_slots(view_, fds, 4, &stride);
    if (n == 0 || n > 4) {
      Log("SOFTWARE_SHM grant has no buffers (%zu)", n);
      return false;
    }
    for (size_t i = 0; i < n; ++i) {
      Slot s;
      s.shm = true;
      s.fd = ::dup(fds[i]);
      s.stride = static_cast<uint32_t>(stride);
      s.map_stride = s.stride;
      s.modifier = DRM_FORMAT_MOD_LINEAR;
      s.map_bytes = stride * (height_ + 1);
      void* map = s.fd >= 0
                      ? ::mmap(nullptr, s.map_bytes, PROT_READ | PROT_WRITE,
                               MAP_SHARED, s.fd, 0)
                      : MAP_FAILED;
      if (map == MAP_FAILED) {
        Log("mmap of SOFTWARE_SHM buffer %zu failed: %s", i, strerror(errno));
        if (s.fd >= 0) {
          ::close(s.fd);
        }
        return false;
      }
      s.map = map;
      slots_.push_back(s);
    }
    Log("SOFTWARE_SHM: %zu host buffers %ux%u, stride %zu", n, width_, height_,
        stride);
    return true;
  }

  /*
   * PV_BENCH_CMA=1: the ring from a CMA heap, as a V4L2 decoder's buffers are
   * on a display that reads only contiguous memory (a Raspberry Pi 4). Linear
   * only, at the frame's own size. PV_BENCH_CMA_HEAP names the heap.
   */
  bool AllocCmaRing() {
    if (format_.modifier != DRM_FORMAT_MOD_LINEAR) {
      Log("PV_BENCH_CMA=1 needs a linear format; granted modifier %#llx",
          static_cast<unsigned long long>(format_.modifier));
      return false;
    }
    const char* forced = ::getenv("PV_BENCH_CMA_HEAP");
    const char* heaps[] = {forced, "/dev/dma_heap/linux,cma",
                           "/dev/dma_heap/default_cma_region",
                           "/dev/dma_heap/reserved"};
    int heap = -1;
    for (const char* path : heaps) {
      if (path == nullptr) {
        continue;
      }
      if (forced != nullptr && path != forced) {
        break;
      }
      heap = ::open(path, O_RDONLY | O_CLOEXEC);
      if (heap >= 0) {
        Log("allocating from %s", path);
        break;
      }
    }
    if (heap < 0) {
      Log("PV_BENCH_CMA=1: no CMA heap could be opened");
      return false;
    }
    const uint32_t stride = width_ * 4;
    const size_t bytes = static_cast<size_t>(stride) * height_;
    bool ok = true;
    for (uint32_t i = 0; i < kRingSlots && ok; ++i) {
      dma_heap_allocation_data alloc{};
      alloc.len = bytes;
      alloc.fd_flags = O_RDWR | O_CLOEXEC;
      if (::ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &alloc) != 0) {
        Log("CMA allocation of %zu bytes failed: %s", bytes, strerror(errno));
        ok = false;
        break;
      }
      Slot s;
      s.cma = true;
      s.fd = static_cast<int>(alloc.fd);
      s.stride = stride;
      s.map_stride = stride;
      s.map_bytes = bytes;
      s.modifier = DRM_FORMAT_MOD_LINEAR;
      s.alloc_height = height_;
      s.map =
          ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, s.fd, 0);
      if (s.map == MAP_FAILED) {
        Log("mmap of CMA buffer %u failed: %s", i, strerror(errno));
        ::close(s.fd);
        ok = false;
        break;
      }
      slots_.push_back(s);
    }
    ::close(heap);
    if (ok) {
      Log("ring of %u %ux%u CMA buffers, stride %u", kRingSlots, width_,
          height_, stride);
    }
    return ok;
  }

  bool AllocRing() {
    for (uint32_t i = 0; i < kRingSlots; ++i) {
      Slot s;
      /*
       * Allocated to the modifier that was granted, not to a convenient one.
       * gbm_bo_map hands back a linear view of whatever layout this is, so the
       * fill below stays the same even when the buffer is tiled -- the driver
       * does the tiling on unmap, which costs the producer time but keeps the
       * shell measuring its own work rather than a format it cannot sample.
       */
      const uint64_t modifier = format_.modifier;
      /*
       * Allocate taller than the frame. A tiled layout is padded to whole tiles
       * plus whatever the driver adds on top, and the allocator here does not
       * apply that padding even when it reports a tiled modifier -- so the
       * buffer is exactly width*height*4, the importing driver computes the
       * padded size it actually needs, finds the dma-buf short, and refuses the
       * import. From out here that arrives as VK_ERROR_INVALID_EXTERNAL_HANDLE
       * with nothing naming a size, which is a long way from "the buffer is too
       * small". Measured: 1280x1440 needed 64 more rows, so round up to a whole
       * tile and add one more.
       *
       * PV_BENCH_PAD_ROWS overrides it, which is how the number above was
       * found: at 0 every frame failed to import, at 64 none did. (A Pi 5 on
       * Mesa's v3d imports a UIF buffer at the frame's own height too.)
       *
       * A tiled buffer allocated taller is laid out for its full height, so
       * Submit describes it at that height and crops it to the frame (#876).
       */
      constexpr uint32_t kTileRows = 64;
      const char* pad_env = ::getenv("PV_BENCH_PAD_ROWS");
      const uint32_t alloc_height =
          pad_env != nullptr
              ? height_ + static_cast<uint32_t>(::atoi(pad_env))
              : ((height_ + kTileRows - 1) / kTileRows) * kTileRows + kTileRows;
#ifdef HAVE_GBM_BO_CREATE_WITH_MODIFIERS2
      // The usage matters to the allocator as much as the modifier does, and
      // which combination it will take differs per driver, so try the narrow
      // one before the broad one rather than guessing once and giving up.
      for (const uint32_t usage :
           {static_cast<uint32_t>(GBM_BO_USE_RENDERING),
            static_cast<uint32_t>(GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT),
            0u}) {
        s.bo = gbm_bo_create_with_modifiers2(
            gbm_, width_, alloc_height, format_.fourcc, &modifier, 1, usage);
        if (s.bo != nullptr) {
          if (i == 0) {
            Log("allocated with usage %#x", usage);
          }
          break;
        }
      }
#else
      // Pre-Mesa-21.1 gbm: modifiers without a usage argument. The allocator
      // picks the usage itself, so there is nothing to retry -- a failure here
      // means the modifier is refused outright.
      s.bo = gbm_bo_create_with_modifiers(gbm_, width_, alloc_height,
                                          format_.fourcc, &modifier, 1);
      if (s.bo != nullptr && i == 0) {
        Log("allocated (gbm without usage flags)");
      }
#endif
      if (!s.bo) {
        Log("gbm_bo_create_with_modifiers failed for slot %u (%ux%u fourcc %#x "
            "modifier %#llx)",
            i, width_, height_, format_.fourcc,
            static_cast<unsigned long long>(modifier));
        return false;
      }
      s.fd = gbm_bo_get_fd(s.bo);
      s.stride = gbm_bo_get_stride(s.bo);
      if (s.fd < 0) {
        Log("gbm_bo_get_fd failed for slot %u", i);
        return false;
      }
      uint32_t map_stride = 0;
      s.map = gbm_bo_map(s.bo, 0, 0, width_, height_, GBM_BO_TRANSFER_WRITE,
                         &map_stride, &s.map_data);  // map only the live rows
      if (!s.map) {
        Log("gbm_bo_map failed for slot %u", i);
        return false;
      }
      s.map_stride = map_stride ? map_stride : s.stride;
      s.modifier = gbm_bo_get_modifier(s.bo);
      s.planes = static_cast<uint32_t>(gbm_bo_get_plane_count(s.bo));
      s.alloc_height = alloc_height;
      if (s.modifier != DRM_FORMAT_MOD_LINEAR) {
        // A held map of a tiled buffer is a staging copy the buffer never
        // sees. The map above proved it can be mapped; Fill maps it again.
        gbm_bo_unmap(s.bo, s.map_data);
        s.map = nullptr;
        s.map_data = nullptr;
        s.remap = true;
      }
      slots_.push_back(s);
    }
    /*
     * The modifier the allocator actually chose, not the one asked for. Telling
     * the registry LINEAR for a buffer the driver laid out tiled is a lie it
     * cannot detect and the import fails with nothing to go on.
     */
    Log("ring of %u %ux%u buffers, stride %u modifier %#llx planes %u",
        kRingSlots, width_, height_, slots_[0].stride,
        static_cast<unsigned long long>(slots_[0].modifier), slots_[0].planes);
    if (slots_[0].modifier != format_.modifier) {
      Log("allocator gave modifier %#llx, not the granted %#llx; the import "
          "will fail",
          static_cast<unsigned long long>(slots_[0].modifier),
          static_cast<unsigned long long>(format_.modifier));
    }
    return true;
  }

  /*
   * A band that sweeps down the buffer: cheap to produce, and obvious on the
   * panel when it stops, which is the failure this benchmark can actually
   * suffer.
   */
  void Fill(const Slot& s, uint32_t frame) const {
    if (s.remap) {
      // The unmap writes the staging copy back, tiled, so its cost is part of
      // the fill time this producer reports.
      Slot m = s;
      uint32_t map_stride = 0;
      m.map = gbm_bo_map(s.bo, 0, 0, width_, height_, GBM_BO_TRANSFER_WRITE,
                         &map_stride, &m.map_data);
      if (m.map == nullptr) {
        static bool logged = false;  // the producer thread only
        if (!logged) {
          logged = true;
          Log("gbm_bo_map failed for frame %u; the view will not update",
              frame);
        }
        return;
      }
      m.map_stride = map_stride ? map_stride : s.stride;
      FillRows(m, frame);
      gbm_bo_unmap(s.bo, m.map_data);
      return;
    }
    if (s.shm || s.cma) {
      DmabufSync(s.fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
    }
    FillRows(s, frame);
    if (s.shm || s.cma) {
      DmabufSync(s.fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    }
  }

  void FillRows(const Slot& s, uint32_t frame) const {
    auto* base = static_cast<uint8_t*>(s.map);
    const uint32_t band = (frame * 4) % height_;
    for (uint32_t y = 0; y < height_; ++y) {
      auto* row = reinterpret_cast<uint32_t*>(base + static_cast<size_t>(y) *
                                                         s.map_stride);
      const uint32_t dist = (y >= band) ? (y - band) : (height_ - band + y);
      const uint32_t v = 255u - (dist * 255u / height_);
      const uint32_t color = 0xff000000u | (v << 16) | (0x40u << 8) | 0x80u;
      for (uint32_t x = 0; x < width_; ++x) {
        row[x] = color;
      }
      // PV_BENCH_MARK: the top-left corner white, a quarter of each side, so
      // where it shows on the output says which way the view was turned.
      if (mark_ && y < height_ / 4) {
        for (uint32_t x = 0; x < width_ / 4; ++x) {
          row[x] = 0xffffffffu;
        }
      }
    }
  }

  void Submit(Slot& s, uint32_t frame) {
    IhsFrame f{};
    f.struct_size = sizeof(f);
    f.format = format_;
    f.color_space = IHS_COLOR_SPACE_DEFAULT;
    f.color_range = IHS_COLOR_RANGE_DEFAULT;
    f.width = width_;
    /*
     * A tiled buffer's layout depends on its height, not only on its stride:
     * a reader that takes it for a shorter image than it was allocated as
     * reads its blocks from the wrong places (#876). So it is described at the
     * height it was allocated at and cropped back to the frame below. A
     * linear one is the same either way and keeps the frame's height.
     */
    const bool described_tall = s.modifier != DRM_FORMAT_MOD_LINEAR &&
                                s.alloc_height > height_ && !s.shm;
    f.height = described_tall ? s.alloc_height : height_;
    f.plane_count = 1;
    f.hdr = nullptr;
    f.buffer_id = frame % static_cast<uint32_t>(slots_.size());
    /* The registry consumes the fds it is handed -- on the import and again as
     * redundant on a cache hit -- so it gets a dup and the ring keeps its own
     * for the life of the slot. */
    f.plane_fd[0] = ::dup(s.fd);
    f.plane_offset[0] = 0;
    f.plane_stride[0] = s.stride;
    if (f.plane_fd[0] < 0) {
      Log("dup failed for buffer %u", f.buffer_id);
      return;
    }

    if (described_tall && ihs_pv_submit_layers == nullptr) {
      /* No way to crop: submit the frame's height and live with the old
       * picture rather than show the padding rows. */
      if (!warned_no_crop_) {
        warned_no_crop_ = true;
        Log("this shell has no ihs_pv_submit_layers to crop a tiled buffer "
            "with; it may show scrambled (#876)");
      }
      f.height = height_;
    }
    int release_fence = -1;
    const bool layered =
        layers_ > 1 || (f.height != height_ && ihs_pv_submit_layers != nullptr);
    const int rc = layered ? SubmitLayers(f, &release_fence, frame + 1ULL)
                           : ihs_pv_submit(view_, &f, -1, &release_fence);
    if (rc != IHS_PV_OK) {
      /*
       * The dup is gone either way: submit consumes plane_fd whatever it
       * returns, bar the malformed-frame rejection, and this frame is well
       * formed. Closing it here was a double close -- it ran 178 times in three
       * seconds on the import-failure path, each one able to take out an
       * unrelated fd that had reused the number.
       */
      if (submit_errors_++ % 60 == 0) {
        Log("submit failed: %d", rc);
      }
      return;
    }
    s.release_fence = release_fence;
    s.submitted = true;
    submitted_.fetch_add(1, std::memory_order_relaxed);
  }

  /*
   * PV_BENCH_LAYERS: the same buffer as a stack of up to three layers -- the
   * whole of it across the view, then its left half mirrored into the view's
   * top-right quarter, then its top half turned a quarter into the bottom-left
   * quarter. What a Wayland toplevel with subsurfaces costs, and a visual check
   * that crop, placement and transform land where they should: the band sweeps
   * sideways in the rotated layer.
   *
   * Each layer is handed its own dup of the buffer (the registry consumes the
   * fds of every layer). The release that matters is the bottom layer's; the
   * others name the same buffer, so their fences are closed.
   */
  int SubmitLayers(const IhsFrame& base, int* release_fence, uint64_t seq) {
    IhsFrame frames[3] = {base, base, base};
    IhsLayer layers[3]{};
    const auto fixed = [](uint32_t px) { return px << 16; };  // 16.16
    const uint32_t n = layers_;
    for (uint32_t i = 0; i < n; ++i) {
      if (i > 0) {
        frames[i].plane_fd[0] = ::dup(base.plane_fd[0]);
        if (frames[i].plane_fd[0] < 0) {
          for (uint32_t j = 0; j < i; ++j) {
            ::close(frames[j].plane_fd[0]);  // nothing handed over yet
          }
          return IHS_PV_ERR_INVALID;
        }
      }
      layers[i].struct_size = sizeof(IhsLayer);
      layers[i].frame = &frames[i];
      layers[i].acquire_fence_fd = -1;
      layers[i].layer_id = i;
    }
    // A buffer described taller than the frame: the bottom layer shows only
    // the frame's rows. The others crop inside them already.
    if (base.height != height_) {
      layers[0].src_w = fixed(width_);
      layers[0].src_h = fixed(height_);
    }
    if (n > 1) {
      layers[1].src_w = fixed(width_ / 2);
      layers[1].src_h = fixed(height_);
      layers[1].dst_x = static_cast<int32_t>(width_ / 2);
      layers[1].dst_w = width_ / 2;
      layers[1].dst_h = height_ / 2;
      layers[1].transform = IHS_TRANSFORM_FLIPPED;
    }
    if (n > 2) {
      layers[2].src_w = fixed(width_);
      layers[2].src_h = fixed(height_ / 2);
      layers[2].dst_y = static_cast<int32_t>(height_ / 2);
      layers[2].dst_w = width_ / 2;
      layers[2].dst_h = height_ / 2;
      layers[2].transform = IHS_TRANSFORM_90;
    }
    int fences[3] = {-1, -1, -1};
    const int rc = ihs_pv_submit_layers(view_, layers, n, seq, fences);
    *release_fence = fences[0];
    for (uint32_t i = 1; i < n; ++i) {
      if (fences[i] >= 0) {
        ::close(fences[i]);
      }
    }
    return rc;
  }

  void Run() {
    uint32_t frame = 0;
    auto next = std::chrono::steady_clock::now();
    auto window = next;
    uint64_t window_frames = 0;
    uint64_t window_wait_ns = 0;
    uint64_t window_timeouts = 0;
    uint64_t window_fill_ns = 0;

    while (running_.load(std::memory_order_acquire)) {
      next += kFramePeriod;

      if (suspended_.load(std::memory_order_acquire)) {
        std::this_thread::sleep_until(next);
        continue;
      }

      Slot& s = slots_[frame % slots_.size()];

      /* Reclaim the slot before drawing over it. On the first pass round the
       * ring there is legitimately no fence yet. */
      const auto wait_began = std::chrono::steady_clock::now();
      if (s.submitted) {
        if (!WaitAndCloseFence(s.release_fence)) {
          ++window_timeouts;
        }
        s.release_fence = -1;
      }
      window_wait_ns += static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - wait_began)
              .count());

      const auto fill_began = std::chrono::steady_clock::now();
      Fill(s, frame);
      window_fill_ns += static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - fill_began)
              .count());
      Submit(s, frame);
      ++frame;
      ++window_frames;

      /*
       * Producer-side health, once a second. If this is not pinned at the
       * display rate the numbers downstream are describing a starved producer,
       * not the shell.
       */
      const auto now = std::chrono::steady_clock::now();
      if (now - window >= std::chrono::seconds(1)) {
        const double secs = std::chrono::duration<double>(now - window).count();
        LogFrameClock();
        LogViewFrameClock();
        // Frames that reached the screen, and how many of them went straight
        // from this producer's buffer to a plane. 0 presented against a full
        // submit rate is a shell that predates the presented callback.
        const uint64_t shown =
            presented_.exchange(0, std::memory_order_relaxed);
        const uint64_t direct =
            zero_copy_.exchange(0, std::memory_order_relaxed);
        Log("%.1f submits/s, %.1f presented/s (%.0f%% zero-copy), fill %.2f "
            "ms/frame, release wait %.2f ms/frame, %llu release timeouts, %llu "
            "total",
            static_cast<double>(window_frames) / secs,
            static_cast<double>(shown) / secs,
            shown ? 100.0 * static_cast<double>(direct) /
                        static_cast<double>(shown)
                  : 0.0,
            window_frames
                ? static_cast<double>(window_fill_ns) / window_frames / 1e6
                : 0.0,
            window_frames
                ? static_cast<double>(window_wait_ns) / window_frames / 1e6
                : 0.0,
            static_cast<unsigned long long>(window_timeouts),
            static_cast<unsigned long long>(
                submitted_.load(std::memory_order_relaxed)));
        if (idler_.joinable()) {
          const uint64_t n = idles_.exchange(0, std::memory_order_relaxed);
          const uint64_t total =
              idle_ns_.exchange(0, std::memory_order_relaxed);
          const uint64_t worst =
              idle_max_ns_.exchange(0, std::memory_order_relaxed);
          Log("%.1f queue idles/s, mean %.2f ms, longest %.2f ms, %llu failed",
              static_cast<double>(n) / secs,
              n ? static_cast<double>(total) / static_cast<double>(n) / 1e6
                : 0.0,
              static_cast<double>(worst) / 1e6,
              static_cast<unsigned long long>(
                  idle_errors_.load(std::memory_order_relaxed)));
        }
        window = now;
        window_frames = 0;
        window_wait_ns = 0;
        window_timeouts = 0;
        window_fill_ns = 0;
      }

      /* Pace to the display rate. If a frame ran long, skip ahead rather than
       * chase the backlog at full speed. */
      if (next < now) {
        next = now;
      }
      std::this_thread::sleep_until(next);
    }
    Log("stopped after %llu submits",
        static_cast<unsigned long long>(
            submitted_.load(std::memory_order_relaxed)));
  }

  IhsPlatformView* const view_;
  const uint32_t width_;
  const uint32_t height_;
  bool warned_no_crop_ = false;
  IhsFormatModifier format_{};
  int drm_fd_ = -1;
  gbm_device* gbm_ = nullptr;
  std::vector<Slot> slots_;
  std::thread thread_;
  // PV_BENCH_QUEUE_IDLE: the thread idling the shell's queue, and what it has
  // seen since the last report.
  std::thread idler_;
  // PV_BENCH_FRAME_CLOCK=1: once a second, what ihs_pv_flutter_frame_clock
  // reports, called from this producer's thread as a texture producer would
  // call it from its own. The age is now minus the reported vblank, so a
  // healthy clock shows an age under a period or two and a period matching
  // the display.
  void LogFrameClock() {
    static const bool enabled = [] {
      const char* env = ::getenv("PV_BENCH_FRAME_CLOCK");
      return env != nullptr && std::string_view(env) == "1";
    }();
    if (!enabled) {
      return;
    }
    IhsFlutterFrameClock clock{};
    clock.struct_size = sizeof(clock);
    const int rc = ihs_pv_flutter_frame_clock(&clock);
    if (rc != IHS_PV_OK) {
      Log("frame clock: rc=%d", rc);
      return;
    }
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t now_ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
                            static_cast<uint64_t>(ts.tv_nsec);
    Log("frame clock: vblank age %.2f ms, period %.3f ms, hand-out %d us, %s",
        (static_cast<double>(now_ns) - static_cast<double>(clock.vblank_ns)) /
            1e6,
        clock.period_ns / 1e6, clock.hand_out_ns / 1000,
        (clock.flags & IHS_FLUTTER_FRAME_PACED) != 0 ? "paced" : "not paced");
  }

  // PV_BENCH_VIEW_CLOCK=<view id>: once a second, what
  // ihs_pv_flutter_view_frame_clock reports for that view's display, with the
  // same age (#966).
  void LogViewFrameClock() {
    static const int64_t view = [] {
      const char* env = ::getenv("PV_BENCH_VIEW_CLOCK");
      if (env == nullptr || *env == '\0') {
        return int64_t{-1};
      }
      char* end = nullptr;
      const long long id = std::strtoll(env, &end, 10);
      return (*end == '\0' && id >= 0) ? static_cast<int64_t>(id) : int64_t{-1};
    }();
    if (view < 0) {
      return;
    }
    IhsFlutterFrameClock clock{};
    clock.struct_size = sizeof(clock);
    const int rc = ihs_pv_flutter_view_frame_clock(view, &clock);
    if (rc != IHS_PV_OK) {
      Log("view %lld clock: rc=%d", static_cast<long long>(view), rc);
      return;
    }
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t now_ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
                            static_cast<uint64_t>(ts.tv_nsec);
    Log("view %lld clock: vblank age %.2f ms, period %.3f ms, %s",
        static_cast<long long>(view),
        (static_cast<double>(now_ns) - static_cast<double>(clock.vblank_ns)) /
            1e6,
        clock.period_ns / 1e6,
        (clock.flags & IHS_FLUTTER_FRAME_DRIVES_ENGINE) != 0
            ? "drives the engine"
            : "does not drive the engine");
  }

  std::atomic<uint64_t> idles_{0};
  std::atomic<uint64_t> idle_ns_{0};
  std::atomic<uint64_t> idle_max_ns_{0};
  std::atomic<uint64_t> idle_errors_{0};
  std::atomic<bool> running_{false};
  std::atomic<bool> suspended_{false};
  std::atomic<uint64_t> submitted_{0};
  std::atomic<uint64_t> presented_{0};
  std::atomic<uint64_t> zero_copy_{0};
  uint64_t submit_errors_ = 0;
  // Layers per submit (PV_BENCH_LAYERS, 1..3); 1 is a plain ihs_pv_submit.
  uint32_t layers_ = 1;
  // PV_BENCH_SHM=1: the host's SOFTWARE_SHM buffers.
  bool shm_ = false;
  bool cma_ = false;
  // PV_BENCH_MARK=1: the buffer's top-left corner drawn white.
  bool mark_ = false;
};

void OnResize(void* user_data, double w, double h) {
  static_cast<BenchView*>(user_data)->Resize(static_cast<uint32_t>(w),
                                             static_cast<uint32_t>(h));
}

void OnPresented(void* user_data,
                 uint64_t /*seq*/,
                 uint64_t /*ust_ns*/,
                 uint32_t /*refresh_ns*/,
                 uint64_t /*msc*/,
                 uint32_t flags) {
  static_cast<BenchView*>(user_data)->Presented(flags);
}

/* The shell would scan this layer out on a plane but for its format. This
 * producer allocates what it was granted and does not switch mid-run -- that
 * would change what is being measured -- so it only says so. */
void OnScanoutHint(void* /*user_data*/,
                   uint32_t layer_id,
                   uint64_t /*dev*/,
                   const IhsFormatModifier* formats,
                   size_t count) {
  if (count == 0) {
    Log("scanout hint for layer %u withdrawn", layer_id);
    return;
  }
  Log("scanout hint for layer %u: %zu plane formats, first 0x%08x/0x%llx",
      layer_id, count, formats[0].fourcc,
      static_cast<unsigned long long>(formats[0].modifier));
}

void OnSuspended(void* user_data, uint8_t suspended) {
  static_cast<BenchView*>(user_data)->Suspend(suspended != 0);
}

/* The grant is gone and this producer does not chase it: a renegotiation
 * mid-run would change the path being measured without saying so. */
void OnRenegotiate(void* user_data) {
  Log("grant revoked; this run is over");
  static_cast<BenchView*>(user_data)->Suspend(true);
}

/* The destructor joins the submit thread, which is what the contract asks for:
 * the registry destroys the view once this returns, so a submit still in flight
 * would be running against freed memory. A flag would not do -- the thread can
 * already be inside ihs_pv_submit when it is cleared. */
void OnDispose(void* user_data) {
  delete static_cast<BenchView*>(user_data);
}

int Factory(const IhsPvCreateInfo* info,
            void* /*factory_user_data*/,
            IhsPlatformView* view,
            IhsPvCallbacks* out_callbacks,
            void** out_user_data) {
  // The Flutter view to expect (ABI 1.31); an older shell's struct stops
  // short of it.
  if (info->struct_size >=
      offsetof(IhsPvCreateInfo, view_id) + sizeof(info->view_id)) {
    if (info->view_id == IHS_PV_VIEW_UNKNOWN) {
      Log("create %d: view unknown", info->id);
    } else {
      Log("create %d: view %lld", info->id,
          static_cast<long long>(info->view_id));
    }
  } else {
    Log("create %d: this shell does not say which view", info->id);
  }
  auto* bench = new BenchView(view, static_cast<uint32_t>(info->width),
                              static_cast<uint32_t>(info->height));
  if (!bench->Start()) {
    delete bench;
    return IHS_PV_ERR_UNSUPPORTED;
  }
  out_callbacks->struct_size = sizeof(IhsPvCallbacks);
  out_callbacks->resize = OnResize;
  out_callbacks->set_suspended = OnSuspended;
  out_callbacks->renegotiate = OnRenegotiate;
  out_callbacks->dispose = OnDispose;
  out_callbacks->presented = OnPresented;
  out_callbacks->scanout_hint = OnScanoutHint;
  *out_user_data = bench;
  return IHS_PV_OK;
}

}  // namespace

/* Platform-thread only, like every registry call. */
extern "C" __attribute__((visibility("default"))) void pv_bench_register(void) {
  const int rc = ihs_pv_register_factory("pv_bench", Factory, nullptr);
  Log("register_factory('pv_bench') rc=%d", rc);
}

extern "C" __attribute__((visibility("default"))) void pv_bench_unregister(
    void) {
  ihs_pv_unregister_factory("pv_bench");
}
