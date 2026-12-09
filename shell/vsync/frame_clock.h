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

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace ivi {

/// When the engine's frames begin, for a producer outside the shell that wants
/// to pace to them (ihs_pv_flutter_frame_clock).
///
/// One per process and never freed, so a reader on any thread -- a raster
/// thread inside a texture callback, a producer's own thread during teardown --
/// reads it without a pointer to anything that can go away. The vsync provider
/// driving the engine publishes into it at each vblank it delivers; nothing
/// else writes the values.
///
/// The values are one consistent set: a seqlock, read without a lock and
/// written under a mutex only writers take.
class FrameClock {
 public:
  enum class State : uint8_t {
    kNoEngine,  // no engine running, or it has been torn down
    kNoSource,  // an engine runs, and nothing reports its vblanks
    kLive,      // a provider publishes here; values once it has delivered one
  };

  struct Reading {
    uint64_t vblank_ns = 0;   // CLOCK_MONOTONIC; 0 until one is reported
    uint32_t period_ns = 0;   // 0 when unknown
    int32_t hand_out_ns = 0;  // frames begin at vblank + this
    bool paced = false;       // at most one frame begins a refresh
  };

  static FrameClock& Instance();

  /// The state, and with it a clean slate: a new engine or a new source must
  /// not be read with the last one's values.
  void SetState(State state);

  /// From kLive back to kNoSource, when the publishing provider stops. A no-op
  /// in any other state: a provider stopping after the engine was torn down
  /// must not report a running engine with no source.
  void Detach();

  /// One vblank's worth, from the thread delivering it.
  void Publish(const Reading& reading);

  /// The state, and |out| filled when it is kLive and a consistent set could
  /// be read. Never waits on a writer: after a few torn reads it gives up and
  /// reports kNoSource, which a caller treats as "not known".
  [[nodiscard]] State Read(Reading* out) const;

 private:
  FrameClock() = default;

  std::mutex writer_mu_;
  std::atomic<uint8_t> state_{static_cast<uint8_t>(State::kNoEngine)};
  std::atomic<uint32_t> seq_{0};
  std::atomic<uint64_t> vblank_ns_{0};
  std::atomic<uint32_t> period_ns_{0};
  std::atomic<int32_t> hand_out_ns_{0};
  std::atomic<bool> paced_{false};

  void WriteLocked(const Reading& reading);
};

/// The vblanks of each added view's display, for
/// ihs_pv_flutter_view_frame_clock (view 0's are FrameClock's). A display that
/// shows a view but does not pace the engine still has a phase and a refresh of
/// its own, which a producer pacing to that display wants.
///
/// One per process and never freed, like FrameClock, with a fixed number of
/// slots so that neither a reader nor a writer allocates. A slot is taken when
/// the engine is asked to add the view and freed when the view is removed, so
/// a vblank reported after the removal (a reply still in flight) brings
/// nothing back; a view that finds every slot taken is not reported. Each
/// slot is a seqlock
/// whose sequence also covers which view holds it, so a reader never takes
/// one view's values for another's.
class ViewFrameClocks {
 public:
  static constexpr size_t kSlots = 16;

  struct Reading {
    uint64_t vblank_ns = 0;  // CLOCK_MONOTONIC
    uint32_t period_ns = 0;
  };

  static ViewFrameClocks& Instance();

  /// The engine is adding @p view_id: its display's vblanks are reported from
  /// now on. Ignored for view 0 and a view already tracked.
  void Track(int64_t view_id);

  /// One vblank of @p view_id's display, from the thread that reports it.
  /// Ignored for a view not tracked, a 0 vblank or a 0 period.
  void Publish(int64_t view_id, uint64_t vblank_ns, uint32_t period_ns);

  /// The view was removed: its display is no longer reported.
  void Forget(int64_t view_id);

  /// Every view forgotten: the engine is going, or a new one starts.
  void Clear();

  /// True with @p out filled when @p view_id is tracked, has reported a
  /// vblank, and a consistent set could be read.
  [[nodiscard]] bool Read(int64_t view_id, Reading* out) const;

 private:
  ViewFrameClocks() = default;

  static constexpr int64_t kFree = -1;

  struct Slot {
    std::atomic<uint32_t> seq{0};
    std::atomic<int64_t> view_id{kFree};
    std::atomic<uint64_t> vblank_ns{0};
    std::atomic<uint32_t> period_ns{0};
  };

  // Under writer_mu_.
  static void WriteLocked(Slot& slot,
                          int64_t view_id,
                          uint64_t vblank_ns,
                          uint32_t period_ns);

  std::mutex writer_mu_;
  std::array<Slot, kSlots> slots_{};
};

}  // namespace ivi
