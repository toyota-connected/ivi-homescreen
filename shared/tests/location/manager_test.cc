/*
 * Copyright 2026 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 */

// Unit test for the location Manager. Standalone (like registry_test): compiles
// manager.cc + registry.cc directly, registers fake measurement sources/filters
// through the public ABI, then drives measurements into the sink the manager
// hands each source and asserts the fused Position, the generation counter, the
// filter route, and source lifecycle.

#include "manager.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "ihs/location.h"
#include "location.hpp"

namespace {

int g_tests = 0;
int g_failures = 0;

void Check(bool cond, const char* what) {
  ++g_tests;
  if (!cond) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

// A fake source: start() records the sink so the test can push measurements as
// if the source's own thread produced them.
struct FakeSource {
  IhsMeasSink sink = nullptr;
  void* sink_ud = nullptr;
  int start_calls = 0;
  int stop_calls = 0;

  void Push(const IhsMeasurement& m) {
    if (sink != nullptr) {
      sink(sink_ud, &m);
    }
  }
};

int FakeSourceStart(void* ud, IhsMeasSink sink, void* sink_ud) {
  auto* s = static_cast<FakeSource*>(ud);
  s->sink = sink;
  s->sink_ud = sink_ud;
  ++s->start_calls;
  return 1;
}
void FakeSourceStop(void* ud) {
  ++static_cast<FakeSource*>(ud)->stop_calls;
}

IhsLocationSourceOps FakeSourceOps() {
  IhsLocationSourceOps ops{};
  ops.struct_size = sizeof(ops);
  ops.start = &FakeSourceStart;
  ops.stop = &FakeSourceStop;
  return ops;
}

// A position measurement with per-axis 1-sigma^2 variance.
IhsMeasurement PosMeas(double lat,
                       double lon,
                       uint64_t t,
                       double var_e = -1.0,
                       double var_n = -1.0) {
  IhsMeasurement m{};
  m.struct_size = sizeof(m);
  m.kind = IHS_MEAS_POSITION_LLA;
  m.t_monotonic_ns = t;
  m.value_count = 2;
  m.value[0] = lat;
  m.value[1] = lon;
  m.variance[0] = var_e;
  m.variance[1] = var_n;
  return m;
}

IhsMeasurement ScalarMeas(uint32_t kind, double v) {
  IhsMeasurement m{};
  m.struct_size = sizeof(m);
  m.kind = kind;
  m.value_count = 1;
  m.value[0] = v;
  m.variance[0] = -1.0;
  return m;
}

// value_count of the last measurement any filter saw — lets a test assert the
// manager clamped it before the filter was called.
uint32_t g_last_meas_value_count = 0;

// A fake filter that stores the last position measurement and reports it.
struct FakeFilter {
  double lat = 0.0;
  double lon = 0.0;
  int updates = 0;
  int position_updates = 0;
  int speed_updates = 0;
  double last_speed = -1.0;
  double last_speed_variance = 0.0;
  int course_updates = 0;
  double last_course = -1.0;
  double last_course_variance = 0.0;
  bool course_after_speed = false;
};

// The most recently created fake filter, so a test can inspect what the Manager
// handed it (this file already reaches filter state through a global).
FakeFilter* g_last_filter = nullptr;

void* FakeFilterCreate(void* /*ud*/, const char* /*config*/) {
  auto* f = new FakeFilter();
  g_last_filter = f;
  return f;
}
void FakeFilterDestroy(void* inst) {
  delete static_cast<FakeFilter*>(inst);
}
void FakeFilterUpdate(void* inst, const IhsMeasurement* m) {
  auto* f = static_cast<FakeFilter*>(inst);
  g_last_meas_value_count = m->value_count;
  if (m->kind == IHS_MEAS_POSITION_LLA && m->value_count >= 2) {
    f->lat = m->value[0];
    f->lon = m->value[1];
    ++f->position_updates;
  }
  if (m->kind == IHS_MEAS_SPEED && m->value_count >= 1) {
    f->last_speed = m->value[0];
    f->last_speed_variance = m->variance[0];
    ++f->speed_updates;
  }
  if (m->kind == IHS_MEAS_HEADING && m->value_count >= 1) {
    f->last_course = m->value[0];
    f->last_course_variance = m->variance[0];
    ++f->course_updates;
    f->course_after_speed = f->speed_updates == f->course_updates;
  }
  ++f->updates;
}
int FakeFilterEstimate(void* inst, uint64_t t_ns, IhsPosition* out) {
  auto* f = static_cast<FakeFilter*>(inst);
  if (f->updates == 0) {
    return 0;
  }
  out->latitude = f->lat;
  out->longitude = f->lon;
  out->t_monotonic_ns = t_ns;
  out->mode = 3;
  return 1;
}

}  // namespace

int main() {
  using namespace ihs::location;

  // --- passthrough: fuse position + speed + heading into one fix ------------
  {
    FakeSource src;
    IhsLocationSourceOps ops = FakeSourceOps();
    Check(ihs_location_register_source("gnss.mgr", &ops, &src) == 1,
          "register source");

    Manager m({"gnss.mgr"}, "", "");
    Position pos;
    Check(!m.Latest(pos), "no fix before Start");
    Check(m.Start(), "Start succeeds");
    Check(src.start_calls == 1, "source started once");
    Check(!m.Latest(pos), "no fix before any measurement");
    Check(m.generation() == 0, "generation 0 before any fix");

    src.Push(PosMeas(48.75, -122.48, 1000, 9.0, 16.0));  // sigma 3 / 4 m
    Check(m.Latest(pos), "fix after a position measurement");
    Check(pos.latitude == 48.75 && pos.longitude == -122.48, "lat/lon fused");
    Check(pos.mode == 2, "2-component position => 2D mode");
    Check(pos.t_monotonic_ns == 1000, "timestamp carried");
    Check(std::abs(pos.sigma_e_m - 3.0) < 1e-9 &&
              std::abs(pos.sigma_n_m - 4.0) < 1e-9,
          "variance -> 1-sigma");
    Check(m.generation() == 1, "generation bumped once by the position");
    Check(!pos.has_bearing, "no bearing until a heading arrives");

    src.Push(ScalarMeas(IHS_MEAS_SPEED, 5.5));
    src.Push(ScalarMeas(IHS_MEAS_HEADING, 90.0));
    Check(m.Latest(pos), "still a fix");
    Check(pos.speed_mps == 5.5, "speed fused");
    Check(pos.has_bearing && pos.bearing_deg == 90.0, "heading fused");
    Check(m.generation() == 1,
          "speed/heading augment the same fix (no extra generation)");

    src.Push(PosMeas(48.76, -122.49, 2000));
    Check(m.generation() == 2, "next position bumps generation");
    Check(m.Latest(pos) && pos.latitude == 48.76, "latest position wins");

    m.Stop();
    Check(src.stop_calls == 1, "source stopped");
  }

  // --- an invalid position is dropped: no fix, no generation bump, and it
  //     never clobbers a prior good fix
  //     ----------------------------------------
  {
    FakeSource src;
    IhsLocationSourceOps ops = FakeSourceOps();
    ihs_location_register_source("gnss.invalid", &ops, &src);
    Manager m({"gnss.invalid"}, "", "");
    m.Start();
    Position pos;

    src.Push(PosMeas(200.0, 10.0, 1));  // latitude out of range
    Check(!m.Latest(pos) && m.generation() == 0,
          "out-of-range position is dropped (no fix, no generation)");
    src.Push(PosMeas(std::nan(""), 10.0, 2));  // non-finite latitude
    Check(!m.Latest(pos) && m.generation() == 0, "NaN position is dropped");
    IhsMeasurement one_comp = PosMeas(10.0, 20.0, 3);
    one_comp.value_count = 1;
    src.Push(one_comp);
    Check(!m.Latest(pos) && m.generation() == 0,
          "a position with < 2 components is dropped");

    src.Push(PosMeas(10.0, 20.0, 4));  // finally a valid one
    Check(m.Latest(pos) && pos.latitude == 10.0 && m.generation() == 1,
          "a valid position after invalid ones is the first accepted fix");

    src.Push(PosMeas(-999.0, 0.0, 5));  // invalid again
    Check(m.Latest(pos) && pos.latitude == 10.0 && m.generation() == 1,
          "an invalid position after a fix neither bumps generation nor "
          "clobbers the prior fix");
    m.Stop();
  }

  // --- bounded copy at the sink: a shorter (no-flags) measurement is still
  //     understood; a runt too small for the value block is dropped ----------
  {
    FakeSource src;
    IhsLocationSourceOps ops = FakeSourceOps();
    ihs_location_register_source("gnss.short", &ops, &src);
    Manager m({"gnss.short"}, "", "");
    m.Start();

    // A source built against a layout without the trailing flags field (a
    // shorter struct_size) is copied bounded and fully understood.
    IhsMeasurement shortm = PosMeas(33.0, 44.0, 7);
    shortm.struct_size = offsetof(IhsMeasurement, flags);
    src.Push(shortm);
    Position pos;
    Check(m.Latest(pos) && pos.latitude == 33.0,
          "a measurement without the trailing flags field is accepted");

    // A runt whose struct_size cannot even cover the value/variance block is
    // dropped, not read past.
    IhsMeasurement runt = PosMeas(55.0, 66.0, 8);
    runt.struct_size = offsetof(IhsMeasurement, value_count);
    const uint64_t before = m.generation();
    src.Push(runt);
    Check(m.generation() == before && m.Latest(pos) && pos.latitude == 33.0,
          "a runt measurement is dropped, leaving the prior fix intact");
    m.Stop();
  }

  // --- a new position anchor clears stale per-fix speed/heading -------------
  {
    FakeSource src;
    IhsLocationSourceOps ops = FakeSourceOps();
    ihs_location_register_source("gnss.fresh", &ops, &src);
    Manager m({"gnss.fresh"}, "", "");
    m.Start();
    src.Push(PosMeas(1.0, 2.0, 1));
    src.Push(ScalarMeas(IHS_MEAS_SPEED, 7.0));
    src.Push(ScalarMeas(IHS_MEAS_HEADING, 45.0));
    Position pos;
    Check(m.Latest(pos) && pos.speed_mps == 7.0 && pos.has_bearing,
          "speed/heading present for the fix they follow");

    // A new position with no following speed/heading must not carry the old
    // ones forward (each fix is fresh, like the gpsd/geoclue providers).
    src.Push(PosMeas(1.1, 2.1, 2));
    Check(m.Latest(pos) && pos.latitude == 1.1 && pos.speed_mps < 0 &&
              !pos.has_bearing,
          "a new position anchor clears stale speed/heading");
    m.Stop();
  }

  // --- an over-declared value_count is clamped before a filter sees it ------
  {
    FakeSource src;
    IhsLocationSourceOps sops = FakeSourceOps();
    ihs_location_register_source("gnss.clamp", &sops, &src);
    IhsLocationFilterOps fops{};
    fops.struct_size = sizeof(fops);
    fops.create = &FakeFilterCreate;
    fops.destroy = &FakeFilterDestroy;
    fops.update = &FakeFilterUpdate;
    fops.estimate = &FakeFilterEstimate;
    ihs_location_register_filter("kalman.clamp", &fops, nullptr);

    Manager m({"gnss.clamp"}, "kalman.clamp", "");
    m.Start();
    IhsMeasurement over = PosMeas(1.0, 2.0, 1);
    over.value_count = 100;  // absurd; must be clamped to the array bound (6)
    g_last_meas_value_count = 0;
    src.Push(over);
    Check(g_last_meas_value_count == 6,
          "value_count is clamped to 6 before a filter is called");
    m.Stop();
  }

  // --- restart is pristine: after Stop, a fresh Start reports no fix and
  //     generation 0 until a new fix arrives (not a stale generation) ---------
  {
    FakeSource src;
    IhsLocationSourceOps ops = FakeSourceOps();
    ihs_location_register_source("gnss.restart", &ops, &src);
    Manager m({"gnss.restart"}, "", "");
    m.Start();
    src.Push(PosMeas(1.0, 2.0, 1));
    Position pos;
    Check(m.Latest(pos) && m.generation() == 1, "fix before restart");
    m.Stop();

    m.Start();
    Check(!m.Latest(pos) && m.generation() == 0,
          "after restart: no fix and generation 0, not a stale generation");
    src.Push(PosMeas(3.0, 4.0, 2));
    Check(m.Latest(pos) && pos.latitude == 3.0 && m.generation() == 1,
          "restarted Manager tracks fixes from generation 1");
    m.Stop();
  }

  // --- an unregistered source key is skipped, a registered one still binds --
  {
    FakeSource src;
    IhsLocationSourceOps ops = FakeSourceOps();
    ihs_location_register_source("gnss.present", &ops, &src);

    Manager m({"gnss.absent", "gnss.present"}, "", "");
    Check(m.Start(), "Start with a missing key");
    Check(src.start_calls == 1, "the registered source still started");
    src.Push(PosMeas(1.0, 2.0, 10));
    Position pos;
    Check(m.Latest(pos) && pos.latitude == 1.0, "fix from the present source");
    m.Stop();
  }

  // --- filter route: measurements go to update(), Latest() -> estimate() ----
  {
    FakeSource src;
    IhsLocationSourceOps sops = FakeSourceOps();
    ihs_location_register_source("gnss.filt", &sops, &src);

    IhsLocationFilterOps fops{};
    fops.struct_size = sizeof(fops);
    fops.create = &FakeFilterCreate;
    fops.destroy = &FakeFilterDestroy;
    fops.update = &FakeFilterUpdate;
    fops.estimate = &FakeFilterEstimate;
    Check(ihs_location_register_filter("kalman.mgr", &fops, nullptr) == 1,
          "register filter");

    Manager m({"gnss.filt"}, "kalman.mgr", "");
    Check(m.Start(), "Start with a filter");
    Position pos;
    Check(!m.Latest(pos), "filter reports no fix before any update");

    src.Push(PosMeas(51.5, -0.12, 42));
    Check(m.Latest(pos), "filter reports a fix after an update");
    Check(pos.latitude == 51.5 && pos.longitude == -0.12,
          "estimate carries the measurement");
    Check(pos.mode == 3, "estimate mode from the filter");
    m.Stop();  // destroys the filter instance (no leak)
  }

  // --- filter route: a whole fix also submits its speed as a measurement ----
  {
    IhsLocationFilterOps fops{};
    fops.struct_size = sizeof(fops);
    fops.create = &FakeFilterCreate;
    fops.destroy = &FakeFilterDestroy;
    fops.update = &FakeFilterUpdate;
    fops.estimate = &FakeFilterEstimate;
    ihs_location_register_filter("kalman.speed", &fops, nullptr);

    Manager m({}, "kalman.speed", "");
    Check(m.Start(), "Start with a filter (no sources; fixes submitted here)");
    FakeFilter* const f = g_last_filter;
    Check(f != nullptr, "filter instance created");

    Position fix;
    fix.latitude = 48.75;
    fix.longitude = -122.48;
    fix.mode = 3;
    fix.t_monotonic_ns = 1000;
    fix.speed_mps = 12.5;
    fix.sigma_v_mps = 2.0;
    fix.bearing_deg = 271.0;
    fix.has_bearing = true;
    m.SubmitPositionFix(fix);
    Check(f->position_updates == 1, "the position reached the filter");
    Check(f->speed_updates == 1, "the speed reached the filter too");
    Check(f->last_speed == 12.5, "speed value carried");
    Check(f->last_speed_variance == 4.0, "speed variance is sigma squared");
    Check(f->course_updates == 1 && f->last_course == 271.0,
          "the course reached the filter");
    Check(f->course_after_speed, "the course follows the speed");
    Check(f->last_course_variance < 0.0, "the course's error is unknown");
    Check(m.generation() == 1, "one generation per fix, not one per component");

    // A source that reported no speed submits the position alone.
    Position no_speed;
    no_speed.latitude = 48.76;
    no_speed.longitude = -122.49;
    no_speed.mode = 2;
    no_speed.t_monotonic_ns = 2000;
    m.SubmitPositionFix(no_speed);
    Check(f->position_updates == 2, "second position reached the filter");
    Check(f->speed_updates == 1, "no speed measurement when none was reported");
    Check(f->course_updates == 1, "no course when none was reported");
    Check(m.generation() == 2, "the second fix bumps the generation once");
    m.Stop();
  }

  // --- filter route: Latest() and generation() stay consistent — no fix is
  //     surfaced until a position correction, so a velocity-only-primed filter
  //     cannot report a fix while generation() is still 0 --------------------
  {
    FakeSource src;
    IhsLocationSourceOps sops = FakeSourceOps();
    ihs_location_register_source("gnss.prime", &sops, &src);
    IhsLocationFilterOps fops{};
    fops.struct_size = sizeof(fops);
    fops.create = &FakeFilterCreate;
    fops.destroy = &FakeFilterDestroy;
    fops.update = &FakeFilterUpdate;  // estimate() succeeds after ANY update
    fops.estimate = &FakeFilterEstimate;
    ihs_location_register_filter("kalman.prime", &fops, nullptr);

    Manager m({"gnss.prime"}, "kalman.prime", "");
    m.Start();
    Position pos;
    src.Push(ScalarMeas(IHS_MEAS_SPEED, 3.0));  // primes the filter, not a fix
    Check(!m.Latest(pos) && m.generation() == 0,
          "no fix and generation 0 before any position, even if the filter "
          "could estimate");
    src.Push(PosMeas(51.5, -0.12, 42));
    Check(m.Latest(pos) && m.generation() == 1,
          "the first position correction is the first fix; Latest and "
          "generation agree");
    m.Stop();
  }

  // --- a configured-but-missing filter falls back to passthrough ------------
  {
    FakeSource src;
    IhsLocationSourceOps ops = FakeSourceOps();
    ihs_location_register_source("gnss.fb", &ops, &src);

    Manager m({"gnss.fb"}, "kalman.nope", "");
    Check(m.Start(), "Start with an unregistered filter key");
    src.Push(PosMeas(10.0, 20.0, 5));
    Position pos;
    Check(m.Latest(pos) && pos.latitude == 10.0,
          "missing filter falls back to passthrough, not a dead service");
    m.Stop();
  }

  // --- PublishFix stores a whole fix atomically (the built-in source path) ---
  {
    Manager m({}, "", "");
    m.Start();
    Position pos;
    Check(!m.Latest(pos), "no fix before any PublishFix");

    Position fix;
    fix.latitude = 40.0;
    fix.longitude = -74.0;
    fix.mode = 3;
    fix.speed_mps = 5.0;
    fix.bearing_deg = 90.0;
    fix.has_bearing = true;
    fix.sigma_e_m = 2.0;
    fix.sigma_n_m = 3.0;
    fix.sigma_v_mps = 1.5;
    fix.t_monotonic_ns = 123;
    m.PublishFix(fix);
    Check(m.Latest(pos) && pos.latitude == 40.0 && pos.longitude == -74.0 &&
              pos.mode == 3 && pos.speed_mps == 5.0 && pos.has_bearing &&
              pos.bearing_deg == 90.0 && pos.sigma_e_m == 2.0 &&
              pos.sigma_n_m == 3.0 && pos.sigma_v_mps == 1.5 &&
              pos.t_monotonic_ns == 123,
          "PublishFix stores the whole fix atomically and exactly");
    Check(m.generation() == 1, "PublishFix bumps generation once");

    Position bad;  // out-of-range latitude
    bad.latitude = 200.0;
    bad.longitude = 0.0;
    bad.mode = 3;
    m.PublishFix(bad);
    Check(m.generation() == 1 && m.Latest(pos) && pos.latitude == 40.0,
          "an invalid PublishFix is dropped, prior fix intact");

    Position nofix;  // mode < 2 is not a fix
    nofix.latitude = 1.0;
    nofix.longitude = 2.0;
    nofix.mode = 1;
    m.PublishFix(nofix);
    Check(m.generation() == 1, "a mode<2 PublishFix is dropped");
    m.Stop();
  }

  // --- SetFixNotify fires once per accepted fix, unlocked (the push seam) ----
  {
    Manager m({}, "", "");
    m.Start();
    int calls = 0;
    m.SetFixNotify([&calls]() { ++calls; });

    Position fix;
    fix.latitude = 1.0;
    fix.longitude = 2.0;
    fix.mode = 3;
    m.PublishFix(fix);
    Check(calls == 1, "notify fires on an accepted fix");
    m.PublishFix(fix);
    Check(calls == 2, "notify fires again on the next fix");

    Position bad;  // dropped: out of range
    bad.latitude = 200.0;
    bad.longitude = 0.0;
    bad.mode = 3;
    m.PublishFix(bad);
    Check(calls == 2, "notify does not fire for a dropped fix");

    // The notify is invoked without the internal lock, so it may re-enter
    // Latest()/generation(); if it were fired under the lock this would
    // deadlock and hang the test.
    Position seen{};
    bool reentered = false;
    m.SetFixNotify(
        [&]() { reentered = m.Latest(seen) && seen.latitude == 3.0; });
    Position fix2;
    fix2.latitude = 3.0;
    fix2.longitude = 4.0;
    fix2.mode = 3;
    m.PublishFix(fix2);
    Check(reentered, "notify may re-enter Latest() without deadlock");

    m.SetFixNotify(nullptr);
    m.PublishFix(fix);
    Check(seen.latitude == 3.0, "cleared notify does not fire");
    m.Stop();
  }

  if (g_failures == 0) {
    std::printf("manager_test: all %d checks passed\n", g_tests);
  } else {
    std::fprintf(stderr, "manager_test: %d/%d checks FAILED\n", g_failures,
                 g_tests);
  }
  return g_failures == 0 ? 0 : 1;
}
