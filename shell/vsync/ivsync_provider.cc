/*
 * Copyright 2020-2026 Toyota Connected North America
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

#include "vsync/ivsync_provider.h"
#include "vsync/frame_clock.h"

#include <algorithm>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <string_view>

#include "asio/post.hpp"
#include "asio/steady_timer.hpp"

#include "libflutter_engine.h"
#include "task_runner.h"

namespace ivi {

// Shared with every deferred-delivery wait, so a wait that fires after the
// provider was stopped or destroyed finds out, under the lock, that there is
// no one to deliver to. Each wait owns its own timer (see ScheduleDeferred),
// so no timer outlives the io_context it was made on: the provider can outlive
// the runner, as a Wayland display outlives its views.
struct IVsyncProvider::PaceTimer {
  std::mutex mu;
  IVsyncProvider* owner{nullptr};
};

bool IVsyncProvider::PaceEnabledByEnv() {
  const char* env = std::getenv("IVI_VSYNC_PACE");
  return !(env != nullptr && std::string_view(env) == "0");
}

IVsyncProvider::IVsyncProvider() : pace_timer_(std::make_shared<PaceTimer>()) {}

IVsyncProvider::~IVsyncProvider() {
  PublishFrameClock(false);
  const std::lock_guard<std::mutex> lock(pace_timer_->mu);
  pace_timer_->owner = nullptr;
}

void IVsyncProvider::PublishFrameClock(const bool publish) {
  const bool was =
      publish_frame_clock_.exchange(publish, std::memory_order_acq_rel);
  if (publish) {
    // Even when already publishing: a host installed again over the same
    // backend has just reset the clock, and nothing else brings it back.
    FrameClock::Instance().SetState(FrameClock::State::kLive);
  } else if (was) {
    FrameClock::Instance().Detach();
  }
}

uint64_t IVsyncProvider::NowNs() const {
  if (now_for_test_) {
    return now_for_test_();
  }
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
         static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t IVsyncProvider::NextVblankAfter(const uint64_t t_ns) const {
  const uint64_t period = PeriodNs();
  const uint64_t last = last_vblank_ns_.load(std::memory_order_acquire);
  if (period == 0) {
    return t_ns;
  }
  if (last == 0 || t_ns < last) {
    return t_ns + period;
  }
  return last + ((t_ns - last) / period + 1) * period;
}

int64_t IVsyncProvider::PhaseNs() const {
  const auto half = static_cast<int64_t>(PeriodNs() / 2);
  return std::clamp<int64_t>(pace_phase_ns_.load(std::memory_order_acquire),
                             -half, half);
}

uint64_t IVsyncProvider::HandOutNs(const uint64_t vblank_ns) const {
  if (vblank_ns == 0) {
    return 0;  // no refresh yet: nothing to wait for
  }
  const int64_t phase = PhaseNs();
  if (phase < 0 && vblank_ns < static_cast<uint64_t>(-phase)) {
    return 0;
  }
  return vblank_ns + phase;
}

void IVsyncProvider::NoteHandOut(const uint64_t at_ns, const bool on_vblank) {
  if (!pace_.load(std::memory_order_acquire)) {
    return;
  }
  uint64_t next = NextVblankAfter(at_ns);
  if (on_vblank) {
    // A vblank counted from an older presentation can fall just before the
    // one the latest presentation counts: the frame belongs to the refresh
    // that one begins. Half a period on picks the vblank after it, from the
    // latest presentation. A frame start older than the refresh it is handed
    // out in (a late presentation) still holds that refresh.
    next = std::max(NextVblankAfter(at_ns + PeriodNs() / 2),
                    NextVblankAfter(NowNs()));
  }
  next_allowed_ns_.store(next, std::memory_order_release);
}

void IVsyncProvider::ScheduleDeferred(const uint64_t due_ns) {
  // @p due_ns is the vblank that begins the frame's refresh; the delivery is
  // at its hand-out time.
  if (deferred_due_ns_.exchange(due_ns, std::memory_order_acq_rel) == due_ns) {
    return;  // already armed for that vblank
  }
  const uint64_t at_ns = HandOutNs(due_ns);
  if (schedule_for_test_) {
    schedule_for_test_(at_ns);
    return;
  }
  auto* runner = runner_.load(std::memory_order_acquire);
  if (runner == nullptr || runner->GetIoContext() == nullptr ||
      runner->GetStrandContext() == nullptr) {
    deferred_due_ns_.store(0, std::memory_order_release);
    return;  // the kick latch delivers it once the runner is wired
  }
  auto state = pace_timer_;
  auto* io = runner->GetIoContext();
  asio::post(*runner->GetStrandContext(), [state, io, due_ns, at_ns]() {
    // A timer per wait, owned by its handler: it dies when the wait completes,
    // or with the io_context if that goes first. A wait superseded by a later
    // one is not canceled; it fires, and OnDeferredDue ignores a due time no
    // longer asked for.
    auto timer = std::make_shared<asio::steady_timer>(*io);
    // Both clocks are CLOCK_MONOTONIC; express the due time as a delay.
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t now = static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
                         static_cast<uint64_t>(ts.tv_nsec);
    timer->expires_after(
        std::chrono::nanoseconds(at_ns > now ? at_ns - now : 0));
    timer->async_wait([state, timer, due_ns](const asio::error_code& ec) {
      if (ec) {
        return;  // shutting down
      }
      const std::lock_guard<std::mutex> lock(state->mu);
      if (state->owner != nullptr) {
        state->owner->OnDeferredDue(due_ns);
      }
    });
  });
}

bool IVsyncProvider::CallLater(const uint64_t delay_ns,
                               std::function<void()> fn) {
  if (later_for_test_) {
    later_for_test_(delay_ns, std::move(fn));
    return true;
  }
  auto* runner = runner_.load(std::memory_order_acquire);
  if (runner == nullptr || runner->GetIoContext() == nullptr ||
      runner->GetStrandContext() == nullptr) {
    return false;
  }
  auto state = pace_timer_;
  auto* io = runner->GetIoContext();
  asio::post(*runner->GetStrandContext(),
             [state, io, delay_ns, fn = std::move(fn)]() mutable {
               // Owned by its handler, as in ScheduleDeferred.
               auto timer = std::make_shared<asio::steady_timer>(*io);
               timer->expires_after(std::chrono::nanoseconds(delay_ns));
               timer->async_wait([state, timer, fn = std::move(fn)](
                                     const asio::error_code& ec) {
                 if (ec) {
                   return;  // shutting down
                 }
                 const std::lock_guard<std::mutex> lock(state->mu);
                 if (state->owner != nullptr) {
                   fn();
                 }
               });
             });
  return true;
}

void IVsyncProvider::OnDeferredDue(const uint64_t due_ns) {
  // Only the delivery still asked for: a flip may have handed the baton back
  // meanwhile, and re-armed or cleared this.
  uint64_t expected = due_ns;
  if (due_ns == 0 || !deferred_due_ns_.compare_exchange_strong(
                         expected, 0, std::memory_order_acq_rel)) {
    return;
  }
  if (IsSourcePending()) {
    if (!StartsOverLatePresent()) {
      return;  // a present went out meanwhile: its flip returns the baton
    }
    // Its flip may still be about to arrive for this very vblank.
    over_present_ns_.store(due_ns, std::memory_order_release);
  }
  DeliverBaton(due_ns, /*on_vblank=*/true);  // the vblank is this frame's start
}

void IVsyncProvider::SetEngine(FLUTTER_API_SYMBOL(FlutterEngine) engine,
                               TaskRunner* runner) {
  engine_.store(engine, std::memory_order_release);
  runner_.store(runner, std::memory_order_release);
  {
    // Deferred deliveries reach this provider again (Stop() let go of them).
    const std::lock_guard<std::mutex> lock(pace_timer_->mu);
    pace_timer_->owner = runner != nullptr ? this : nullptr;
  }
  // Kick latch (#210): the engine's first vsync request can land before the
  // runner is wired, leaving a baton parked. Drain it now that we can deliver.
  DrainParkedBaton();
}

void IVsyncProvider::SubmitBaton(FLUTTER_API_SYMBOL(FlutterEngine) engine,
                                 const intptr_t baton) {
  engine_.store(engine, std::memory_order_release);
  // Store the baton first so a source event racing us (a present landing
  // between the IsSourcePending() check and the store) still finds it.
  vsync_baton_.store(baton, std::memory_order_release);
  // Pairs with the fence in the source's completion path: either it sees this
  // baton, or this sees its present retired.
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (IsSourcePending()) {
    return;  // a present is in flight; its completion will return the baton
  }
  if (HeldBySkip()) {
    return;
  }
  // Paced: a baton already went out this refresh, so this one waits for the
  // next vblank rather than starting a second frame now.
  if (pace_.load(std::memory_order_acquire)) {
    // The vblank beginning the next refresh a frame may be handed out for,
    // and that frame's hand-out time: the vblank plus the hand-out phase.
    const uint64_t due = next_allowed_ns_.load(std::memory_order_acquire);
    const uint64_t hand_out = HandOutNs(due);
    const uint64_t now = NowNs();
    if (now < hand_out) {
      ScheduleDeferred(due);
      return;
    }
    // Frames are still coming: start this one at the next hand-out, not now,
    // unless its refresh's hand-out has only just passed (the start window).
    // Then it starts now, for the refresh that hand-out was for.
    const uint64_t period = PeriodNs();
    if (pace_keep_phase_.load(std::memory_order_acquire) && due != 0 &&
        now < hand_out + period) {
      const uint64_t window = std::min(
          pace_start_window_ns_.load(std::memory_order_acquire), period / 2);
      if (now - hand_out > window) {
        // The refresh whose hand-out is next: the first vblank whose hand-out
        // time is still to come.
        const int64_t phase = PhaseNs();
        const uint64_t from = phase >= 0 ? now - static_cast<uint64_t>(phase)
                                         : now + static_cast<uint64_t>(-phase);
        ScheduleDeferred(NextVblankAfter(from));
        return;
      }
      DrainParkedBaton(due);
      return;
    }
  }
  // Idle pipeline (first frame / post-resume / waking on input) — nothing will
  // fire a source event, so kick the baton inline (when the runner is wired).
  DrainParkedBaton();
}

void IVsyncProvider::EnableProfile(const bool enabled, std::string label) {
  profile_enabled_ = enabled;
  profile_label_ = std::move(label);
}

void IVsyncProvider::DeliverVsync(const uint64_t frame_start_ns) {
  if (publish_frame_clock_.load(std::memory_order_acquire)) {
    FrameClock::Reading reading;
    reading.vblank_ns = frame_start_ns;
    reading.period_ns = PeriodNs();
    reading.hand_out_ns = static_cast<int32_t>(PhaseNs());
    reading.paced = pace_.load(std::memory_order_acquire);
    FrameClock::Instance().Publish(reading);
  }
  if (profile_enabled_) {
    // Real present — record the inter-present interval from its timestamp.
    profile_.Record(profile_label_, /*ok=*/true, frame_start_ns);
  }
  if (pace_.load(std::memory_order_acquire)) {
    last_vblank_ns_.store(frame_start_ns, std::memory_order_release);
    // A baton already went out on this refresh: the presentation of an older
    // frame must not start a second one. It waits for the next vblank.
    if (AnsweredOverPresent(frame_start_ns) || DeferToPace() || HeldBySkip()) {
      return;
    }
    deferred_due_ns_.store(0, std::memory_order_release);  // the flip delivers
  }
  DeliverBaton(frame_start_ns, /*on_vblank=*/true);
}

bool IVsyncProvider::AnsweredOverPresent(const uint64_t vblank_ns) {
  const uint64_t over = over_present_ns_.exchange(0, std::memory_order_acq_rel);
  if (over == 0 || vblank_ns >= over + PeriodNs() / 2) {
    return false;  // shown on a later vblank: that one starts a frame
  }
  // Pairs with SubmitBaton's fence, as in DeferToPace.
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (HasParkedBaton()) {
    ScheduleDeferred(next_allowed_ns_.load(std::memory_order_acquire));
  }
  return true;
}

bool IVsyncProvider::DeferToPace() {
  if (!pace_flips_.load(std::memory_order_acquire)) {
    return false;
  }
  const uint64_t due = next_allowed_ns_.load(std::memory_order_acquire);
  if (NowNs() >= HandOutNs(due)) {
    return false;  // the next refresh's hand-out time has come: deliver now
  }
  // Pairs with SubmitBaton's fence: see a baton it parked, or it sees what
  // retired the present.
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (HasParkedBaton()) {
    ScheduleDeferred(due);
  }
  return true;
}

void IVsyncProvider::DeliverDiscard() {
  if (parked_.load(std::memory_order_acquire)) {
    return;  // parked: the baton stays held, and this is not a dropped frame
  }
  if (profile_enabled_) {
    profile_.Record(profile_label_, /*ok=*/false);  // counts a discard
  }
  // Paced and a baton already went out this refresh: the discard of an older
  // commit must not start a second frame either.
  if (pace_.load(std::memory_order_acquire) && DeferToPace()) {
    return;
  }
  // Still hand the baton back (wall clock) so Flutter keeps scheduling.
  DeliverBaton(NowNs(), /*on_vblank=*/false);
}

bool IVsyncProvider::DeliverParkedBaton() {
  // Check the runner before taking the baton, as DrainParkedBaton does.
  // PostOnVsync silently no-ops without one, so exchanging first would drop
  // the baton on the floor and leave Flutter waiting for a vsync that can
  // never arrive. Leaving it parked is recoverable: SetRunner's kick latch
  // drains it once the runner is wired.
  auto* runner = runner_.load(std::memory_order_acquire);
  if (runner == nullptr || runner->GetStrandContext() == nullptr) {
    return false;
  }
  const intptr_t baton = vsync_baton_.exchange(0, std::memory_order_acq_rel);
  if (baton == 0) {
    return false;
  }
  NoteHandOut(NowNs(), /*on_vblank=*/false);
  auto* engine = engine_.load(std::memory_order_acquire);
  if (engine != nullptr) {
    const uint64_t start = LibFlutterEngine->GetCurrentTime();
    PostOnVsync(engine, baton, start, start + PeriodNs());
  }
  return true;
}

void IVsyncProvider::SkipNextVblank() {
  if (!pace_.load(std::memory_order_acquire) || PeriodNs() == 0) {
    return;
  }
  skip_until_ns_.store(NextVblankAfter(NowNs()) + PeriodNs(),
                       std::memory_order_release);
  (void)HeldBySkip();
}

bool IVsyncProvider::HeldBySkip() {
  const uint64_t until = skip_until_ns_.load(std::memory_order_acquire);
  // Half a period early still counts as that vblank.
  if (until == 0 || NowNs() + PeriodNs() / 2 >= HandOutNs(until)) {
    return false;
  }
  if (HasParkedBaton()) {
    ScheduleDeferred(until);
  }
  return true;
}

bool IVsyncProvider::AnswerHeldRequest() {
  if (!pace_.load(std::memory_order_acquire) ||
      parked_.load(std::memory_order_acquire) || !HasParkedBaton()) {
    return false;
  }
  // The timer still fires, and finds nothing asked for.
  deferred_due_ns_.store(0, std::memory_order_release);
  DeliverBaton(NowNs(), /*on_vblank=*/false);
  return true;
}

void IVsyncProvider::SetParked(const bool parked) {
  if (parked_.exchange(parked, std::memory_order_acq_rel) == parked) {
    return;
  }
  if (!parked) {
    // Hand back whatever the engine was waiting on. If it was idle when we
    // parked there is nothing held, and its next request proceeds normally.
    DeliverParkedBaton();
  }
}

void IVsyncProvider::DeliverBaton(const uint64_t now_ns, const bool on_vblank) {
  if (parked_.load(std::memory_order_acquire)) {
    // Leave it parked. Not returning the baton is what stops frame
    // production; SetParked(false) hands this one back.
    return;
  }
  const intptr_t baton = vsync_baton_.exchange(0, std::memory_order_acq_rel);
  if (baton == 0) {
    return;
  }
  skip_until_ns_.store(0, std::memory_order_release);
  NoteHandOut(now_ns, on_vblank);
  auto* engine = engine_.load(std::memory_order_acquire);
  if (engine != nullptr) {
    if (!on_vblank) {
      PostOnVsync(engine, baton, now_ns, now_ns + PeriodNs());
      return;
    }
    // The frame of the refresh beginning at @p now_ns: it starts at its
    // hand-out time, or now when that is still to come (a presentation
    // handing it out early), and is for the vblank ending that refresh.
    const uint64_t start = std::min(HandOutNs(now_ns), NowNs());
    PostOnVsync(engine, baton, start, now_ns + PeriodNs());
  }
}

void IVsyncProvider::DrainParkedBaton(const uint64_t vblank_ns) {
  if (parked_.load(std::memory_order_acquire)) {
    // Parked. This is the inline kick SubmitBaton takes when no present is in
    // flight, so without this check a fresh request from the engine is served
    // immediately and frame production carries on regardless of the gate --
    // which is most of the traffic, not an edge case.
    return;
  }
  auto* runner = runner_.load(std::memory_order_acquire);
  if (runner == nullptr || runner->GetStrandContext() == nullptr) {
    return;  // leave parked; SetEngine's kick latch drains it once wired (#210)
  }
  const intptr_t baton = vsync_baton_.exchange(0, std::memory_order_acq_rel);
  if (baton == 0) {
    return;
  }
  // A vblank given is the one beginning the frame's refresh.
  NoteHandOut(vblank_ns != 0 ? vblank_ns : NowNs(),
              /*on_vblank=*/vblank_ns != 0);
  auto* engine = engine_.load(std::memory_order_acquire);
  if (engine != nullptr) {
    if (vblank_ns != 0) {
      PostOnVsync(engine, baton, std::min(HandOutNs(vblank_ns), NowNs()),
                  vblank_ns + PeriodNs());
    } else {
      const uint64_t start = LibFlutterEngine->GetCurrentTime();
      PostOnVsync(engine, baton, start, start + PeriodNs());
    }
  }
}

void IVsyncProvider::PostOnVsync(FLUTTER_API_SYMBOL(FlutterEngine) engine,
                                 const intptr_t baton,
                                 const uint64_t start_ns,
                                 const uint64_t target_ns) {
  if (engine == nullptr || baton == 0) {
    return;
  }
  auto* runner = runner_.load(std::memory_order_acquire);
  if (runner == nullptr || runner->GetStrandContext() == nullptr) {
    return;  // runner not wired yet — caller leaves the baton parked
  }
  // Record start_ns as this frame's input cutoff (frame_start_time) before we
  // hand Flutter the baton — a source's presentation feedback reads it back to
  // attribute inputs to the frame that consumed them (motion-to-photon).
  last_frame_start_ns_.store(start_ns, std::memory_order_release);
  asio::post(*runner->GetStrandContext(),
             [engine, baton, start_ns, target_ns]() {
               LibFlutterEngine->OnVsync(engine, baton, start_ns, target_ns);
             });
}

void IVsyncProvider::Stop() {
  // No vblanks follow a stop, so a reader must not go on pacing to the last.
  PublishFrameClock(false);
  // Unanswered baton is a documented leak, not a crash — Flutter is shutting
  // down. Clearing engine/runner makes any late source event a no-op.
  vsync_baton_.store(0, std::memory_order_release);
  engine_.store(nullptr, std::memory_order_release);
  runner_.store(nullptr, std::memory_order_release);
  deferred_due_ns_.store(0, std::memory_order_release);
  next_allowed_ns_.store(0, std::memory_order_release);
  last_vblank_ns_.store(0, std::memory_order_release);
  over_present_ns_.store(0, std::memory_order_release);
  {
    // Waits still armed fire into nothing; SetEngine() binds them again.
    const std::lock_guard<std::mutex> lock(pace_timer_->mu);
    pace_timer_->owner = nullptr;
  }

  if (profile_enabled_ && !summary_logged_) {
    summary_logged_ = true;
    profile_.LogSessionSummary(profile_label_);
  }
}

}  // namespace ivi
