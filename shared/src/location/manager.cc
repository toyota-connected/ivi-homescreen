/*
 * Copyright 2026 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 */

// The location Manager (see manager.hpp): binds registered sources, fuses the
// measurements they push into a Position, and serves it through
// ILocationProvider. Not yet on the ihs_location_start() path — exercised only
// by manager_test until the gpsd/geoclue sources are registered.

#include "manager.hpp"

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <utility>

#include "registry.hpp"

namespace ihs::location {

namespace {

// 1-sigma from a per-component variance (1-sigma^2); < 0 stays "unknown".
double SigmaFromVariance(double variance) {
  return variance >= 0.0 ? std::sqrt(variance) : -1.0;
}

// Copy the C-ABI IhsPosition a filter fills into the internal Position.
void FromIhsPosition(Position& out, const IhsPosition& in) {
  out.latitude = in.latitude;
  out.longitude = in.longitude;
  out.bearing_deg = in.bearing_deg;
  out.speed_mps = in.speed_mps;
  out.mode = in.mode;
  out.has_bearing = in.has_bearing != 0;
  out.t_monotonic_ns = in.t_monotonic_ns;
  out.sigma_e_m = in.sigma_e_m;
  out.sigma_n_m = in.sigma_n_m;
  out.sigma_v_mps = in.sigma_v_mps;
}

}  // namespace

Manager::Manager(std::vector<std::string> source_keys,
                 std::string filter_key,
                 std::string filter_config)
    : source_keys_(std::move(source_keys)),
      filter_key_(std::move(filter_key)),
      filter_config_(std::move(filter_config)) {}

Manager::~Manager() {
  Shutdown();
}

void Manager::PublishFix(const Position& fix) {
  // Ignore a Position that is not a usable fix (providers validate too), so the
  // counters below never mark an invalid one. The whole fix is stored in one
  // step — no partial-assembly window.
  if (!fix.valid() || !ValidLatLon(fix.latitude, fix.longitude)) {
    return;
  }
  std::function<void()> notify;
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    latest_ = fix;
    have_fix_ = true;
    ++generation_;
    notify = fix_notify_;  // copy under the lock; invoke below without it
  }
  if (notify) {
    notify();
  }
}

void Manager::SubmitPositionFix(const Position& fix) {
  if (!fix.valid() || !ValidLatLon(fix.latitude, fix.longitude)) {
    return;  // not a usable fix (OnMeasurement validates too)
  }
  // With no filter actually bound (a missing or create-failed filter_key),
  // behave exactly like the unfiltered path: store the whole fix, preserving
  // the source's speed/heading rather than dropping them by decomposing to a
  // position-only measurement. filter_instance_ is set at Start() before any
  // source pushes and cleared at Shutdown() after they stop, so it is stable
  // here; read it under the lock for good measure.
  bool has_filter = false;
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    has_filter = filter_instance_ != nullptr;
  }
  if (!has_filter) {
    PublishFix(fix);
    return;
  }
  IhsMeasurement m{};
  m.struct_size = sizeof(m);
  m.kind = IHS_MEAS_POSITION_LLA;
  m.t_monotonic_ns = fix.t_monotonic_ns;
  // Carry the source's 2D/3D mode through value_count. A position-only filter
  // (kalman.cv) ignores the altitude slot, but the reported mode should not be
  // downgraded, so the altitude component is present (value 0) only to mark a
  // 3D fix.
  m.value_count = fix.mode >= 3 ? 3 : 2;
  m.value[0] = fix.latitude;
  m.value[1] = fix.longitude;
  m.value[2] = 0.0;
  // Service convention: variance[0] = east, variance[1] = north (a < 0 sigma is
  // "unknown", left as the -1 sentinel for the filter/passthrough to handle).
  m.variance[0] = fix.sigma_e_m >= 0.0 ? fix.sigma_e_m * fix.sigma_e_m : -1.0;
  m.variance[1] = fix.sigma_n_m >= 0.0 ? fix.sigma_n_m * fix.sigma_n_m : -1.0;
  m.variance[2] = -1.0;
  OnMeasurement(m);

  // The source's ground speed, when it reported one. A position-only filter
  // (kalman.cv) ignores this kind; kalman.ctrv corrects its speed state from
  // the measurement instead of re-deriving speed from position differences.
  //
  // After the position, never before: a scalar that reaches a filter with no
  // position anchor is dropped (KalmanCtrv::UpdateScalar returns while
  // have_state_ is false). Same timestamp, so the filter predicts dt = 0 for
  // it. OnMeasurement counts a generation for a position only, so this second
  // submission neither bumps it nor fires the notify twice.
  if (fix.speed_mps >= 0.0) {
    IhsMeasurement s{};
    s.struct_size = sizeof(s);
    s.kind = IHS_MEAS_SPEED;
    s.t_monotonic_ns = fix.t_monotonic_ns;
    s.value_count = 1;
    s.value[0] = fix.speed_mps;
    s.variance[0] =
        fix.sigma_v_mps >= 0.0 ? fix.sigma_v_mps * fix.sigma_v_mps : -1.0;
    OnMeasurement(s);
  }

  // The source's course, when it reported one. A receiver takes it from its
  // velocity, far better than a filter can from noisy positions. After the
  // speed, which says how much a course is worth. No source reports its error:
  // the filter knows best what to assume.
  if (fix.has_bearing && std::isfinite(fix.bearing_deg)) {
    IhsMeasurement h{};
    h.struct_size = sizeof(h);
    h.kind = IHS_MEAS_HEADING;
    h.t_monotonic_ns = fix.t_monotonic_ns;
    h.value_count = 1;
    h.value[0] = fix.bearing_deg;
    h.variance[0] = -1.0;
    OnMeasurement(h);
  }
}

void Manager::SetFixNotify(std::function<void()> notify) {
  const std::lock_guard<std::mutex> lock(mutex_);
  fix_notify_ = std::move(notify);
}

bool Manager::Start() {
  if (started_) {
    return true;
  }

  // Resolve the optional filter first, so its instance exists before any
  // measurement can arrive from a source.
  if (!filter_key_.empty()) {
    FilterEntry fe;
    if (LookupFilter(filter_key_, fe) && fe.ops.create != nullptr) {
      // create() is a user callback, so run it outside the lock; publish the
      // resolved filter under the lock so a concurrent Latest() never reads a
      // torn pointer. Sources are not started yet, so no measurement races it.
      void* const inst = fe.ops.create(
          fe.user_data,
          filter_config_.empty() ? nullptr : filter_config_.c_str());
      {
        const std::lock_guard<std::mutex> lock(mutex_);
        filter_ops_ = fe.ops;
        filter_user_data_ = fe.user_data;
        filter_instance_ = inst;
      }
      // Report outside the lock: create() rejecting its config is the caller's
      // to know about, and an unfiltered service looks exactly like a working
      // filtered one from the outside.
      if (inst == nullptr) {
        std::fprintf(stderr,
                     "[ihs.location] filter \"%s\" failed to initialize; "
                     "continuing unfiltered\n",
                     filter_key_.c_str());
      }
    } else {
      // Not registered: a typo, or a build without that filter. Name it rather
      // than run unfiltered in silence.
      std::fprintf(stderr,
                   "[ihs.location] filter \"%s\" is not registered; "
                   "continuing unfiltered\n",
                   filter_key_.c_str());
    }
    // A configured-but-missing (or create-failed) filter leaves
    // filter_instance_ null, so the built-in passthrough is used instead of
    // failing the whole service.
  }

  // Bind each registered source key (skipping the unregistered), then start
  // them.
  for (const std::string& key : source_keys_) {
    SourceEntry se;
    if (LookupSource(key, se)) {
      sources_.push_back(BoundSource{se.ops, se.user_data, false});
    }
  }
  for (BoundSource& s : sources_) {
    if (s.ops.start != nullptr &&
        s.ops.start(s.user_data, &SinkThunk, this) == 1) {
      s.started = true;
    }
  }

  // Return true even if no bound source has produced a fix yet: a live source
  // may only start reporting later, matching the enum providers' "handle
  // returned, no fix yet" contract. Sources bind once here and are not
  // re-queried, so registering one after Start() has no effect.
  started_ = true;
  return true;
}

bool Manager::filter_active() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return filter_instance_ != nullptr;
}

void Manager::Stop() {
  Shutdown();
}

void Manager::Shutdown() {
  // Stop sources before tearing down the filter so no measurement can arrive
  // after the filter instance is destroyed. A source's stop() joins its worker,
  // so no sink call is in flight once it returns.
  for (BoundSource& s : sources_) {
    if (s.started && s.ops.stop != nullptr) {
      s.ops.stop(s.user_data);
    }
    s.started = false;
  }
  sources_.clear();

  // Detach the filter under the lock (a concurrent Latest() reads it there) and
  // reset the whole fix state to pristine, so a restarted Manager behaves like
  // a fresh one: no fix and generation 0 until a new fix arrives (the
  // documented "0 before any fix" contract). Resetting have_fix_ without
  // generation_ would leave generation() non-zero while Latest() reports
  // nothing. Destroy the instance outside the lock (destroy() is a user
  // callback).
  void* inst = nullptr;
  IhsLocationFilterOps ops{};
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    inst = filter_instance_;
    ops = filter_ops_;
    filter_instance_ = nullptr;
    filter_ops_ = IhsLocationFilterOps{};
    filter_user_data_ = nullptr;
    have_fix_ = false;
    generation_ = 0;
    latest_ = Position{};
    fix_notify_ = nullptr;
  }
  if (inst != nullptr && ops.destroy != nullptr) {
    ops.destroy(inst);
  }
  started_ = false;
}

void Manager::SinkThunk(void* sink_user_data, const IhsMeasurement* m) {
  // Guard the trampoline: a misbehaving source could call the sink with an
  // unexpected user_data or a null measurement.
  if (sink_user_data == nullptr || m == nullptr) {
    return;
  }
  // Bounded copy across the ABI boundary (the #337 discipline the header
  // promises and the registry ops already apply): a source may be built against
  // a different IhsMeasurement layout, so copy only min(its struct_size, ours)
  // into a zeroed full-size struct and never read past the source's object. A
  // struct too small to carry the value/variance block cannot describe a fix,
  // so it is dropped rather than read speculatively.
  IhsMeasurement full{};
  const size_t n =
      m->struct_size < sizeof(full) ? m->struct_size : sizeof(full);
  if (n < offsetof(IhsMeasurement, flags)) {
    return;
  }
  std::memcpy(&full, m, n);
  full.struct_size = n;
  // Clamp value_count to the array bound: value[]/variance[] are fixed at 6, so
  // a source that over-declares it must not lead a downstream filter iterating
  // [0, value_count) to read past the arrays.
  const auto kMaxComponents =
      static_cast<uint32_t>(sizeof(full.value) / sizeof(full.value[0]));
  if (full.value_count > kMaxComponents) {
    full.value_count = kMaxComponents;
  }
  static_cast<Manager*>(sink_user_data)->OnMeasurement(full);
}

void Manager::OnMeasurement(const IhsMeasurement& m) {
  // Drop an unusable position up front so neither the filter nor the
  // passthrough ever sees NaN/out-of-range coordinates, and so
  // have_fix_/generation_ below never mark a fix that was not actually accepted
  // (which would let Latest() report the zero-initialized default, or bump
  // generation over a stale fix). Other measurement kinds carry their own
  // guards in ApplyToPassthrough.
  if (m.kind == IHS_MEAS_POSITION_LLA &&
      (m.value_count < 2 || !ValidLatLon(m.value[0], m.value[1]))) {
    return;
  }

  std::function<void()> notify;
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (filter_instance_ != nullptr && filter_ops_.update != nullptr) {
      filter_ops_.update(filter_instance_, &m);
    } else {
      ApplyToPassthrough(m);
    }
    // A position measurement is the anchor of a fix; count one generation per
    // accepted position (velocity/heading augment the same fix silently), so a
    // consumer sees one bump per fix regardless of how many components a source
    // splits it into.
    if (m.kind == IHS_MEAS_POSITION_LLA) {
      have_fix_ = true;
      ++generation_;
      notify = fix_notify_;  // copy under the lock; invoke below without it
    }
  }
  if (notify) {
    notify();
  }
}

void Manager::ApplyToPassthrough(const IhsMeasurement& m) {
  switch (m.kind) {
    case IHS_MEAS_POSITION_LLA:
      // A position anchors a new fix. Reset to a fresh Position so
      // speed/heading are reported only if (re)supplied for THIS fix, matching
      // the gpsd/geoclue providers that build each fix fresh (a TPV without
      // speed/track leaves those unknown) rather than carrying stale scalars
      // forward. A source emits the POSITION anchor first, then any SPEED/
      // HEADING for the same fix; independent multi-rate sensors are the
      // filter's domain, not the passthrough's. OnMeasurement has already
      // validated value_count >= 2 and the coordinates.
      latest_ = Position{};
      latest_.latitude = m.value[0];
      latest_.longitude = m.value[1];
      // A third component (altitude) marks a 3D fix, mirroring gpsd's
      // mode 2 (lat/lon) vs mode 3 (lat/lon/alt).
      latest_.mode = m.value_count >= 3 ? 3 : 2;
      latest_.t_monotonic_ns = m.t_monotonic_ns;
      latest_.sigma_e_m = SigmaFromVariance(m.variance[0]);
      latest_.sigma_n_m = SigmaFromVariance(m.variance[1]);
      break;
    case IHS_MEAS_SPEED:
      if (m.value_count >= 1) {
        latest_.speed_mps = m.value[0];
        latest_.sigma_v_mps = SigmaFromVariance(m.variance[0]);
      }
      break;
    case IHS_MEAS_HEADING:
      if (m.value_count >= 1) {
        latest_.bearing_deg = m.value[0];
        latest_.has_bearing = true;
      }
      break;
    default:
      // VELOCITY_NED / YAW_RATE / ACCEL_BODY are filter inputs; the passthrough
      // reports only what maps directly onto a fix.
      break;
  }
}

bool Manager::Latest(Position& out) {
  return Estimate(out, MonotonicNs());
}

bool Manager::Estimate(Position& out, uint64_t at_monotonic_ns) {
  const std::lock_guard<std::mutex> lock(mutex_);
  // No fix until at least one position correction has arrived — in both the
  // filter and passthrough paths. For the filter this keeps Latest() consistent
  // with generation() (which bumps on an accepted position): a filter that can
  // produce an estimate from velocity alone, with no position anchor, must not
  // surface a fix while generation() is still 0, and cannot know absolute
  // position anyway.
  if (!have_fix_) {
    return false;
  }
  if (filter_instance_ != nullptr && filter_ops_.estimate != nullptr) {
    IhsPosition est{};
    if (filter_ops_.estimate(filter_instance_, at_monotonic_ns, &est) == 1) {
      FromIhsPosition(out, est);
      return true;
    }
    return false;
  }
  out = latest_;
  return true;
}

uint64_t Manager::generation() const {
  const std::lock_guard<std::mutex> lock(mutex_);
  return generation_;
}

}  // namespace ihs::location
