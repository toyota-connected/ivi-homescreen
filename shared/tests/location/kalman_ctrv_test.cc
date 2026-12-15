/*
 * Copyright 2026 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 */

// Unit tests for the CTRV extended Kalman filter. The load-bearing one is the
// numerical Jacobian check: an EKF's analytic Jacobian is its most error-prone
// piece, so it is finite-differenced against the predict function. The rest are
// behavioral: seeding, beating the raw fixes, beating the constant-velocity
// filter on a turn (the reason CTRV exists), the scalar speed/yaw-rate updates
// a CAN source drives, a growing covariance while coasting, every course
// tracked, driving off after standing, and late fixes.

#include "kalman_ctrv.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "ihs/location.h"
#include "kalman_cv.hpp"
#include "track_gen.hpp"

namespace {

using ihs::location::KalmanCtrvFilterOps;
using ihs::location::KalmanCtrvJacobianForTest;
using ihs::location::KalmanCtrvPredictForTest;
using ihs::location::KalmanCvFilterOps;
using ihs::location::test::AddNoise;
using ihs::location::test::MetersBetween;
using ihs::location::test::NoisyFix;
using ihs::location::test::Rng;
using ihs::location::test::TruthSample;

int g_tests = 0;
int g_failures = 0;
void Check(bool cond, const char* what) {
  ++g_tests;
  if (!cond) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

constexpr double kLat0 = 48.0;
constexpr double kLon0 = -122.0;

uint64_t SecToNs(double s) {
  return static_cast<uint64_t>(s * 1e9);
}

IhsMeasurement PosMeas(double lat, double lon, double sigma_m, uint64_t t_ns) {
  IhsMeasurement m{};
  m.struct_size = sizeof(m);
  m.kind = IHS_MEAS_POSITION_LLA;
  m.t_monotonic_ns = t_ns;
  m.value_count = 2;
  m.value[0] = lat;
  m.value[1] = lon;
  m.variance[0] = sigma_m * sigma_m;
  m.variance[1] = sigma_m * sigma_m;
  return m;
}

IhsMeasurement ScalarMeas(uint32_t kind, double v, double var, uint64_t t_ns) {
  IhsMeasurement m{};
  m.struct_size = sizeof(m);
  m.kind = kind;
  m.t_monotonic_ns = t_ns;
  m.value_count = 1;
  m.value[0] = v;
  m.variance[0] = var;
  return m;
}

// RMSE (meters) of a filter's estimate vs truth, feeding each noisy fix and
// sampling the estimate at that fix's time.
double RmseThroughOps(const IhsLocationFilterOps& ops,
                      const std::vector<TruthSample>& truth,
                      const std::vector<NoisyFix>& fixes) {
  void* inst = ops.create(nullptr, nullptr);
  // Without this a create() failure would make update/estimate no-ops and the
  // helper return 0, which a "< threshold" assertion would read as a pass.
  Check(inst != nullptr, "filter instance created");
  double sum = 0.0;
  std::size_t n = 0;
  for (std::size_t i = 0; i < fixes.size(); ++i) {
    const IhsMeasurement m =
        PosMeas(fixes[i].lat, fixes[i].lon, fixes[i].sigma_m, fixes[i].t_ns);
    ops.update(inst, &m);
    IhsPosition out{};
    if (ops.estimate(inst, fixes[i].t_ns, &out) == 1) {
      const double d = MetersBetween(out.latitude, out.longitude, truth[i].lat,
                                     truth[i].lon, kLat0);
      sum += d * d;
      ++n;
    }
  }
  ops.destroy(inst);
  // Guard the empty case: with no successful estimate(), an RMSE of 0 would let
  // a "< threshold" assertion pass even though the filter produced nothing.
  Check(n > 0, "filter produced estimates");
  return n == 0 ? 0.0 : std::sqrt(sum / static_cast<double>(n));
}

// The load-bearing test: the analytic Jacobian must match a central-difference
// of the predict function, at both turning and near-straight states.
void TestJacobianNumeric() {
  const double states[][5] = {
      {10.0, 20.0, 0.5, 12.0, 0.20},   // turning left
      {-5.0, 8.0, 2.5, 9.0, -0.35},    // turning right
      {3.0, -4.0, 1.0, 15.0, 1.0e-6},  // near-straight (limit branch)
      {0.0, 0.0, 0.0, 0.0, 0.0},       // at rest
      {1.0, 1.0, -1.2, 20.0, 0.05},    // fast, gentle turn
  };
  const double dt = 0.1;
  bool ok = true;
  for (const auto& s : states) {
    double ja[25];
    KalmanCtrvJacobianForTest(s, dt, ja);
    for (int j = 0; j < 5; ++j) {
      double xp[5];
      double xm[5];
      for (int c = 0; c < 5; ++c) {
        xp[c] = s[c];
        xm[c] = s[c];
      }
      const double h = 1.0e-6 * (std::fabs(s[j]) + 1.0e-3);
      xp[j] += h;
      xm[j] -= h;
      double fp[5];
      double fm[5];
      KalmanCtrvPredictForTest(xp, dt, fp);
      KalmanCtrvPredictForTest(xm, dt, fm);
      for (int i = 0; i < 5; ++i) {
        const double num = (fp[i] - fm[i]) / (2.0 * h);
        if (std::fabs(num - ja[i * 5 + j]) > 1.0e-4) {
          ok = false;
        }
      }
    }
  }
  Check(ok, "analytic Jacobian matches the numerical derivative");
}

void TestSeeding() {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  void* inst = ops.create(nullptr, nullptr);
  IhsPosition out{};
  Check(ops.estimate(inst, 0, &out) == 0, "no estimate before a measurement");
  const IhsMeasurement m = PosMeas(kLat0, kLon0, 8.0, SecToNs(0.0));
  ops.update(inst, &m);
  Check(ops.estimate(inst, SecToNs(0.0), &out) == 1, "estimate after seed");
  Check(MetersBetween(out.latitude, out.longitude, kLat0, kLon0, kLat0) < 1.0,
        "seed estimate sits on the first measurement");
  ops.destroy(inst);
}

void TestBeatsRawStraight() {
  const auto truth =
      ihs::location::test::StraightTrack(kLat0, kLon0, 10.0, 0.0, 120, 1.0);
  Rng rng(0xCC77);
  const double sigma = 8.0;
  const auto fixes = AddNoise(truth, sigma, rng);
  const double rmse = RmseThroughOps(KalmanCtrvFilterOps(), truth, fixes);
  std::printf("straight : rmse_ctrv=%.3f m (sigma=%.1f)\n", rmse, sigma);
  Check(rmse < sigma * 1.2, "CTRV beats raw on a straight track");
}

// The reason CTRV exists: on a constant-radius turn it should track the corner
// the straight-line CV filter lags.
void TestBeatsCvOnTurn() {
  const auto truth = ihs::location::test::ConstantTurnTrack(
      kLat0, kLon0, /*speed_mps=*/15.0, /*yaw_rate_dps=*/12.0,
      /*heading0_deg=*/0.0, /*n=*/120, /*dt_s=*/0.5);
  Rng rng(0x7717);
  const auto fixes = AddNoise(truth, 6.0, rng);
  const double rmse_ctrv = RmseThroughOps(KalmanCtrvFilterOps(), truth, fixes);
  const double rmse_cv = RmseThroughOps(KalmanCvFilterOps(), truth, fixes);
  std::printf("turn     : rmse_ctrv=%.3f m  rmse_cv=%.3f m\n", rmse_ctrv,
              rmse_cv);
  Check(rmse_ctrv < rmse_cv, "CTRV tracks a turn better than CV");
}

// A CAN ground-speed measurement is a scalar update on v: feeding it drives the
// reported speed toward the measured value.
void TestSpeedUpdate() {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  void* inst = ops.create(nullptr, nullptr);
  // Seed with a position, then feed speed measurements of 18 m/s.
  const IhsMeasurement seed = PosMeas(kLat0, kLon0, 5.0, SecToNs(0.0));
  ops.update(inst, &seed);
  for (int i = 1; i <= 20; ++i) {
    const IhsMeasurement s = ScalarMeas(IHS_MEAS_SPEED, 18.0, 0.25, SecToNs(i));
    ops.update(inst, &s);
  }
  IhsPosition out{};
  ops.estimate(inst, SecToNs(20), &out);
  std::printf("speed    : reported=%.2f m/s (measured 18.0)\n", out.speed_mps);
  Check(std::abs(out.speed_mps - 18.0) < 2.0, "speed measurement converges v");
  ops.destroy(inst);
}

// A yaw-rate measurement (gyro/CAN) sets omega, so a coasted estimate curves.
// Seed a straight eastward track (bearing 90 deg), inject a yaw rate, then
// coast and confirm the heading rotated.
void TestYawRateCurvesPrediction() {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  void* inst = ops.create(nullptr, nullptr);
  const auto truth =
      ihs::location::test::StraightTrack(kLat0, kLon0, 12.0, 0.0, 20, 0.5);
  for (const auto& s : truth) {
    const IhsMeasurement m = PosMeas(s.lat, s.lon, 3.0, s.t_ns);
    ops.update(inst, &m);
  }
  const uint64_t t = truth.back().t_ns;
  IhsPosition before{};
  ops.estimate(inst, t, &before);
  // Strong left yaw for a few samples (tight variance so omega moves).
  for (int i = 1; i <= 5; ++i) {
    const IhsMeasurement y =
        ScalarMeas(IHS_MEAS_YAW_RATE, 0.5, 0.0025, t + SecToNs(i * 0.1));
    ops.update(inst, &y);
  }
  IhsPosition after{};
  ops.estimate(inst, t + SecToNs(1.5), &after);
  std::printf("yaw-rate : bearing %.1f deg -> %.1f deg after a coasted turn\n",
              before.bearing_deg, after.bearing_deg);
  Check(before.has_bearing != 0 && after.has_bearing != 0,
        "bearing valid before and after");
  Check(std::abs(after.bearing_deg - before.bearing_deg) > 10.0,
        "a yaw-rate measurement curves the coasted heading");
  ops.destroy(inst);
}

// A single gross position spike must be gated out by the 2-DOF NIS check.
void TestOutlierRejection() {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  void* inst = ops.create(nullptr, nullptr);
  // Settle on a stationary point.
  for (int i = 0; i < 20; ++i) {
    const IhsMeasurement m = PosMeas(kLat0, kLon0, 5.0, SecToNs(i));
    ops.update(inst, &m);
  }
  IhsPosition before{};
  ops.estimate(inst, SecToNs(20), &before);
  // One gross outlier ~500 m north.
  const double bad_lat = kLat0 + 500.0 / ihs::location::test::MetersPerDegLat();
  const IhsMeasurement spike = PosMeas(bad_lat, kLon0, 5.0, SecToNs(21));
  ops.update(inst, &spike);
  IhsPosition after{};
  ops.estimate(inst, SecToNs(21), &after);
  const double moved = MetersBetween(after.latitude, after.longitude,
                                     before.latitude, before.longitude, kLat0);
  std::printf("outlier  : estimate moved %.2f m for a 500 m spike\n", moved);
  Check(moved < 20.0, "a single gross outlier is gated out");
  ops.destroy(inst);
}

void TestCoastingGrowsSigma() {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  void* inst = ops.create(nullptr, nullptr);
  const auto truth =
      ihs::location::test::StraightTrack(kLat0, kLon0, 6.0, 0.0, 20, 1.0);
  for (const auto& s : truth) {
    const IhsMeasurement m = PosMeas(s.lat, s.lon, 5.0, s.t_ns);
    ops.update(inst, &m);
  }
  const uint64_t t = truth.back().t_ns;
  IhsPosition a{};
  IhsPosition b{};
  ops.estimate(inst, t + SecToNs(1.0), &a);
  ops.estimate(inst, t + SecToNs(10.0), &b);
  std::printf("coast    : sigma_e %.2f m -> %.2f m over +9 s\n", a.sigma_e_m,
              b.sigma_e_m);
  Check(b.sigma_e_m > a.sigma_e_m && b.sigma_n_m > a.sigma_n_m,
        "reported accuracy degrades while coasting");
  ops.destroy(inst);
}

// Drives @truth through the filter with the fixes noisy at @sigma_m, and the
// true speed after each when @with_speed, as the Manager submits it. Returns
// the RMSE from @settle_s on, or a large number when the filter gave none.
double DriveRmse(const std::vector<TruthSample>& truth,
                 double sigma_m,
                 bool with_speed,
                 double settle_s,
                 uint64_t seed,
                 IhsPosition* last = nullptr) {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  void* inst = ops.create(nullptr, nullptr);
  Rng rng(seed);
  const auto fixes = AddNoise(truth, sigma_m, rng);
  double sum = 0.0;
  std::size_t n = 0;
  for (std::size_t i = 0; i < fixes.size(); ++i) {
    const uint64_t t = fixes[i].t_ns;
    const IhsMeasurement m = PosMeas(fixes[i].lat, fixes[i].lon, 3.0, t);
    ops.update(inst, &m);
    if (with_speed) {
      const IhsMeasurement s = ScalarMeas(
          IHS_MEAS_SPEED, std::hypot(truth[i].v_e, truth[i].v_n), 0.25, t);
      ops.update(inst, &s);
    }
    IhsPosition out{};
    if (ops.estimate(inst, t, &out) == 1 && t >= SecToNs(settle_s)) {
      const double d = MetersBetween(out.latitude, out.longitude, truth[i].lat,
                                     truth[i].lon, kLat0);
      sum += d * d;
      ++n;
    }
    if (last != nullptr) {
      *last = out;
    }
  }
  ops.destroy(inst);
  return n == 0 ? 1.0e9 : std::sqrt(sum / static_cast<double>(n));
}

double BearingError(double a_deg, double b_deg) {
  return std::fabs(std::remainder(a_deg - b_deg, 360.0));
}

// #1036: every course is tracked, not only those near east, with and without
// the speed the Manager submits, straight and turning.
void TestEveryCourse() {
  for (const bool with_speed : {false, true}) {
    double worst = 0.0;
    double worst_bearing = 0.0;
    double worst_turn = 0.0;
    for (int course = 0; course < 360; course += 45) {
      for (const double v : {12.0, 30.0}) {
        const double rad = course * 3.14159265358979323846 / 180.0;
        const auto straight = ihs::location::test::StraightTrack(
            kLat0, kLon0, v * std::sin(rad), v * std::cos(rad), 60, 1.0);
        IhsPosition last{};
        worst = std::fmax(worst,
                          DriveRmse(straight, 0.0, with_speed, 15.0, 1, &last));
        worst_bearing = std::fmax(worst_bearing,
                                  last.has_bearing != 0
                                      ? BearingError(last.bearing_deg, course)
                                      : 180.0);
        for (uint64_t seed = 1; seed <= 5; ++seed) {
          worst = std::fmax(worst,
                            DriveRmse(straight, 3.0, with_speed, 15.0, seed));
          const auto turning = ihs::location::test::ConstantTurnTrack(
              kLat0, kLon0, v, /*yaw_rate_dps=*/6.0, course, 120, 0.5);
          worst_turn = std::fmax(
              worst_turn, DriveRmse(turning, 3.0, with_speed, 15.0, seed));
        }
      }
    }
    std::printf(
        "courses  : %s speed, worst rmse straight=%.2f m turning=%.2f m, "
        "bearing off by %.2f deg\n",
        with_speed ? "with" : "no", worst, worst_turn, worst_bearing);
    Check(worst < 8.0, "every straight course is tracked");
    Check(worst_turn < 8.0, "a turn from every course is tracked");
    Check(worst_bearing < 2.0, "every course is reported as the bearing");
  }
}

// Standing, then driving off; and stopping, then leaving another way.
void TestStandingStart() {
  for (const bool with_speed : {false, true}) {
    double worst = 0.0;
    for (int course = 0; course < 360; course += 45) {
      const double rad = course * 3.14159265358979323846 / 180.0;
      std::vector<TruthSample> truth;
      double e = 0.0;
      double n = 0.0;
      for (int t = 0; t < 120; ++t) {
        // Stands 20 s, drives to 50 s, stands to 80 s, leaves the way it came.
        const double v = (t >= 20 && t < 50) ? 12.0 : (t >= 80 ? -12.0 : 0.0);
        TruthSample s;
        s.t_ns = SecToNs(t);
        s.lat = kLat0 + n / ihs::location::test::MetersPerDegLat();
        s.lon = kLon0 + e / ihs::location::test::MetersPerDegLon(kLat0);
        s.v_e = v * std::sin(rad);
        s.v_n = v * std::cos(rad);
        truth.push_back(s);
        e += s.v_e;
        n += s.v_n;
      }
      IhsPosition last{};
      for (uint64_t seed = 1; seed <= 5; ++seed) {
        DriveRmse(truth, 3.0, with_speed, 0.0, seed, &last);
        worst = std::fmax(
            worst, MetersBetween(last.latitude, last.longitude,
                                 truth.back().lat, truth.back().lon, kLat0));
      }
    }
    std::printf("standing : %s speed, worst end error %.2f m\n",
                with_speed ? "with" : "no", worst);
    Check(worst < 15.0, "driving off after standing is tracked");
  }
}

// The gate works while the course is still unknown, on the second fix.
void TestOutlierBeforeCourse() {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  void* inst = ops.create(nullptr, nullptr);
  const IhsMeasurement seed = PosMeas(kLat0, kLon0, 5.0, SecToNs(0.0));
  ops.update(inst, &seed);
  const IhsMeasurement spike =
      PosMeas(kLat0 + 500.0 / ihs::location::test::MetersPerDegLat(), kLon0,
              5.0, SecToNs(1.0));
  ops.update(inst, &spike);
  IhsPosition out{};
  ops.estimate(inst, SecToNs(1.0), &out);
  Check(MetersBetween(out.latitude, out.longitude, kLat0, kLon0, kLat0) < 20.0,
        "an outlier before the course is known is gated out");
  ops.destroy(inst);
}

// A speed that is not a number is ignored, before and after the course is
// known.
void TestNonFiniteSpeed() {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  void* inst = ops.create(nullptr, nullptr);
  const auto truth =
      ihs::location::test::StraightTrack(kLat0, kLon0, 0.0, 12.0, 20, 1.0);
  for (const auto& s : truth) {
    const IhsMeasurement m = PosMeas(s.lat, s.lon, 3.0, s.t_ns);
    ops.update(inst, &m);
    const IhsMeasurement v =
        ScalarMeas(IHS_MEAS_SPEED, std::nan(""), 0.25, s.t_ns);
    ops.update(inst, &v);
  }
  IhsPosition out{};
  ops.estimate(inst, truth.back().t_ns, &out);
  // Written so that NaN fails.
  Check(MetersBetween(out.latitude, out.longitude, truth.back().lat,
                      truth.back().lon, kLat0) < 5.0,
        "a speed that is not a number is ignored");
  ops.destroy(inst);
}

// A fix stamped a little before a speed sample already applied is used, at its
// own time; one older than a fix already used, or much older, is not.
void TestLateFix() {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  const auto truth =
      ihs::location::test::StraightTrack(kLat0, kLon0, 0.0, 20.0, 60, 1.0);
  for (const double late : {0.001, 0.4}) {
    void* inst = ops.create(nullptr, nullptr);
    for (const auto& s : truth) {
      const IhsMeasurement v =
          ScalarMeas(IHS_MEAS_SPEED, 20.0, 0.25, s.t_ns + SecToNs(late));
      ops.update(inst, &v);
      const IhsMeasurement m = PosMeas(s.lat, s.lon, 3.0, s.t_ns);
      ops.update(inst, &m);
    }
    IhsPosition out{};
    const uint64_t t = truth.back().t_ns + SecToNs(late);
    ops.estimate(inst, t, &out);
    const double north = (out.latitude - truth.back().lat) *
                         ihs::location::test::MetersPerDegLat();
    std::printf("late     : fixes %.0f ms late, %.2f m off\n", late * 1e3,
                north - 20.0 * late);
    Check(std::fabs(north - 20.0 * late) < 1.0, "a late fix is used in place");
    // 30 m off, older than the last fix by 100 ms.
    const IhsMeasurement old =
        PosMeas(truth.back().lat, truth.back().lon + 0.0004, 3.0,
                truth.back().t_ns - SecToNs(0.1));
    ops.update(inst, &old);
    IhsPosition after{};
    ops.estimate(inst, t, &after);
    Check(after.longitude == out.longitude,
          "a fix older than the last one is dropped");
    ops.destroy(inst);
  }
}

}  // namespace

int main() {
  TestJacobianNumeric();
  TestSeeding();
  TestBeatsRawStraight();
  TestBeatsCvOnTurn();
  TestSpeedUpdate();
  TestYawRateCurvesPrediction();
  TestOutlierRejection();
  TestCoastingGrowsSigma();
  TestEveryCourse();
  TestStandingStart();
  TestOutlierBeforeCourse();
  TestNonFiniteSpeed();
  TestLateFix();

  if (g_failures == 0) {
    std::printf("kalman_ctrv_test: all %d checks passed\n", g_tests);
  } else {
    std::fprintf(stderr, "kalman_ctrv_test: %d/%d checks FAILED\n", g_failures,
                 g_tests);
  }
  return g_failures == 0 ? 0 : 1;
}
