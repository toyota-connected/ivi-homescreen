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

// A drive with the speed and the course of each fix, as the Manager submits
// them: the course as a receiver has it, good to a degree.
struct CourseRun {
  double rms_deg = 180.0;    // from 5 s on
  double first_deg = 180.0;  // at the third fix
  double rmse_m = 1.0e9;
};
CourseRun DriveWithCourse(const std::vector<TruthSample>& truth,
                          bool with_course,
                          uint64_t seed,
                          double course_offset_deg = 0.0) {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  void* inst = ops.create(nullptr, nullptr);
  Rng rng(seed);
  Rng course_rng(seed + 100);
  const auto fixes = AddNoise(truth, 3.0, rng);
  CourseRun run;
  double sum_deg = 0.0;
  double sum_m = 0.0;
  int n = 0;
  for (std::size_t i = 0; i < fixes.size(); ++i) {
    const uint64_t t = fixes[i].t_ns;
    const double course =
        std::atan2(truth[i].v_e, truth[i].v_n) * 180.0 / 3.14159265358979323846;
    const IhsMeasurement m = PosMeas(fixes[i].lat, fixes[i].lon, 3.0, t);
    ops.update(inst, &m);
    const IhsMeasurement s = ScalarMeas(
        IHS_MEAS_SPEED, std::hypot(truth[i].v_e, truth[i].v_n), 0.04, t);
    ops.update(inst, &s);
    if (with_course) {
      // As a receiver has it: 0 to 360.
      const double track = std::fmod(
          course + course_offset_deg + course_rng.Gaussian() + 720.0, 360.0);
      const IhsMeasurement h = ScalarMeas(IHS_MEAS_HEADING, track, -1.0, t);
      ops.update(inst, &h);
    }
    IhsPosition out{};
    ops.estimate(inst, t, &out);
    const double off =
        out.has_bearing != 0 ? BearingError(out.bearing_deg, course) : 180.0;
    if (i == 2) {
      run.first_deg = off;
    }
    if (t >= SecToNs(5.0)) {
      const double d = MetersBetween(out.latitude, out.longitude, truth[i].lat,
                                     truth[i].lon, kLat0);
      sum_deg += off * off;
      sum_m += d * d;
      ++n;
    }
  }
  ops.destroy(inst);
  if (n > 0) {
    run.rms_deg = std::sqrt(sum_deg / n);
    run.rmse_m = std::sqrt(sum_m / n);
  }
  return run;
}

// #1038: the course a source reports is used, on every course, straight and
// turning through north either way.
void TestReportedCourse() {
  CourseRun worst{0.0, 0.0, 0.0};
  CourseRun turn{0.0, 0.0, 0.0};
  double without = 0.0;
  for (int course = 0; course < 360; course += 45) {
    const double rad = course * 3.14159265358979323846 / 180.0;
    const auto straight = ihs::location::test::StraightTrack(
        kLat0, kLon0, 12.0 * std::sin(rad), 12.0 * std::cos(rad), 60, 1.0);
    for (uint64_t seed = 1; seed <= 5; ++seed) {
      const CourseRun r = DriveWithCourse(straight, true, seed);
      worst.rms_deg = std::fmax(worst.rms_deg, r.rms_deg);
      worst.first_deg = std::fmax(worst.first_deg, r.first_deg);
      worst.rmse_m = std::fmax(worst.rmse_m, r.rmse_m);
      without =
          std::fmax(without, DriveWithCourse(straight, false, seed).rms_deg);
      for (const double dps : {6.0, -6.0}) {
        const auto turning = ihs::location::test::ConstantTurnTrack(
            kLat0, kLon0, 12.0, dps, course, 60, 1.0);
        const CourseRun c = DriveWithCourse(turning, true, seed);
        turn.rms_deg = std::fmax(turn.rms_deg, c.rms_deg);
        turn.rmse_m = std::fmax(turn.rmse_m, c.rmse_m);
      }
    }
  }
  std::printf(
      "course   : straight rms %.2f deg (%.2f without), third fix %.2f deg, "
      "%.2f m; turning %.2f deg, %.2f m\n",
      worst.rms_deg, without, worst.first_deg, worst.rmse_m, turn.rms_deg,
      turn.rmse_m);
  Check(worst.rms_deg < 3.0, "the reported course is followed");
  Check(worst.first_deg < 5.0, "the reported course is known at once");
  Check(worst.rmse_m < 5.0, "the position is as good with a course");
  Check(turn.rms_deg < 5.0, "the reported course is followed in a turn");
  Check(turn.rmse_m < 6.0, "the position follows the turn with a course");
}

// A course that is wrong from the start does not keep the filter from the
// fixes; nor does one wrong sample later, a course that is not a number, or
// the noise a receiver reports standing still.
void TestWrongCourse() {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  const auto truth =
      ihs::location::test::StraightTrack(kLat0, kLon0, 12.0, 0.0, 60, 1.0);
  for (const int wrong_until : {1, 3}) {
    void* inst = ops.create(nullptr, nullptr);
    double end_m = 1.0e9;
    double end_deg = 180.0;
    for (int i = 0; i < 30; ++i) {
      const TruthSample& s = truth[static_cast<std::size_t>(i)];
      const IhsMeasurement m = PosMeas(s.lat, s.lon, 3.0, s.t_ns);
      ops.update(inst, &m);
      const IhsMeasurement v = ScalarMeas(IHS_MEAS_SPEED, 12.0, 0.04, s.t_ns);
      ops.update(inst, &v);
      const double track =
          i < wrong_until ? 270.0 : (i == 20 ? std::nan("") : 90.0);
      const IhsMeasurement h =
          ScalarMeas(IHS_MEAS_HEADING, track, -1.0, s.t_ns);
      ops.update(inst, &h);
      IhsPosition out{};
      ops.estimate(inst, s.t_ns, &out);
      end_m = MetersBetween(out.latitude, out.longitude, s.lat, s.lon, kLat0);
      end_deg = BearingError(out.bearing_deg, 90.0);
      if (i == 25) {  // one wrong sample, once settled
        const IhsMeasurement bad =
            ScalarMeas(IHS_MEAS_HEADING, 200.0, -1.0, s.t_ns);
        ops.update(inst, &bad);
        IhsPosition after{};
        ops.estimate(inst, s.t_ns, &after);
        Check(BearingError(after.bearing_deg, out.bearing_deg) < 1.0,
              "one wrong course is gated out");
      }
    }
    std::printf("wrong    : first %d courses backward, end %.2f m %.2f deg\n",
                wrong_until, end_m, end_deg);
    Check(end_m < 5.0 && end_deg < 5.0, "a wrong course at first is undone");
    ops.destroy(inst);
  }

  // Standing, with a course that says anything; then off to the north.
  void* inst = ops.create(nullptr, nullptr);
  Rng rng(7);
  double north = 0.0;
  double moved = 0.0;
  double off = 180.0;
  for (int i = 0; i < 40; ++i) {
    const uint64_t t = SecToNs(i);
    const double speed = i < 20 ? 0.0 : 10.0;
    const IhsMeasurement m = PosMeas(
        kLat0 + north / ihs::location::test::MetersPerDegLat(), kLon0, 3.0, t);
    ops.update(inst, &m);
    const IhsMeasurement v = ScalarMeas(
        IHS_MEAS_SPEED, speed + 0.2 * std::fabs(rng.Gaussian()), 0.04, t);
    ops.update(inst, &v);
    const double track =
        speed > 0.0 ? 0.0 : std::fabs(std::fmod(rng.Gaussian() * 1e3, 360.0));
    const IhsMeasurement h = ScalarMeas(IHS_MEAS_HEADING, track, -1.0, t);
    ops.update(inst, &h);
    IhsPosition out{};
    ops.estimate(inst, t, &out);
    if (i < 20) {
      moved = std::fmax(moved, MetersBetween(out.latitude, out.longitude, kLat0,
                                             kLon0, kLat0));
    }
    off = out.has_bearing != 0 ? BearingError(out.bearing_deg, 0.0) : 180.0;
    north += speed;
  }
  std::printf("standing : moved %.2f m on a noisy course, then %.2f deg off\n",
              moved, off);
  Check(moved < 1.0, "a course while standing is ignored");
  Check(off < 3.0, "the course is right after driving off");
  ops.destroy(inst);
}

// Reversing with a speed that says so: the course is where the vehicle moves.
void TestCourseInReverse() {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  void* inst = ops.create(nullptr, nullptr);
  double east = 0.0;
  double v = 5.0;
  IhsPosition out{};
  for (int i = 0; i < 400; ++i) {
    const double t = i * 0.1;
    // East at 5 m/s, through 0, back west at 5 m/s; 1 m/s^2.
    v = t < 15.0 ? 5.0 : std::fmax(-5.0, 5.0 - (t - 15.0));
    east += v * 0.1;
    const uint64_t t_ns = SecToNs(t + 0.1);
    if (i % 10 == 9) {
      const IhsMeasurement m = PosMeas(
          kLat0, kLon0 + east / ihs::location::test::MetersPerDegLon(kLat0),
          3.0, t_ns);
      ops.update(inst, &m);
    }
    const IhsMeasurement s = ScalarMeas(IHS_MEAS_SPEED, v, 0.01, t_ns);
    ops.update(inst, &s);
    if (i % 10 == 9) {
      const IhsMeasurement h =
          ScalarMeas(IHS_MEAS_HEADING, v >= 0.0 ? 90.0 : 270.0, -1.0, t_ns);
      ops.update(inst, &h);
    }
    ops.estimate(inst, t_ns, &out);
  }
  const double off_m = MetersBetween(
      out.latitude, out.longitude, kLat0,
      kLon0 + east / ihs::location::test::MetersPerDegLon(kLat0), kLat0);
  std::printf("reverse  : %.2f m off, bearing %.1f deg\n", off_m,
              out.bearing_deg);
  Check(off_m < 3.0 && BearingError(out.bearing_deg, 270.0) < 5.0,
        "reversing with a course is tracked");
  ops.destroy(inst);
}

// The stated error after a gap does not depend on how often measurements that
// say nothing come in it.
void TestNoiseIndependentOfRate() {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  for (const bool course_known : {false, true}) {
    double sigma[3] = {};
    int at = 0;
    for (const int hz : {0, 5, 50}) {
      void* inst = ops.create(nullptr, nullptr);
      const int fixes = course_known ? 20 : 1;
      const auto truth = ihs::location::test::StraightTrack(kLat0, kLon0, 12.0,
                                                            0.0, fixes, 1.0);
      for (const auto& s : truth) {
        const IhsMeasurement m = PosMeas(s.lat, s.lon, 3.0, s.t_ns);
        ops.update(inst, &m);
      }
      for (int i = 1; i <= 4 * hz; ++i) {
        const IhsMeasurement y = ScalarMeas(
            IHS_MEAS_YAW_RATE, 0.0, 1.0e12,
            truth.back().t_ns + SecToNs(static_cast<double>(i) / hz));
        ops.update(inst, &y);
      }
      IhsPosition out{};
      ops.estimate(inst, truth.back().t_ns + SecToNs(4.0), &out);
      sigma[at++] = std::hypot(out.sigma_e_m, out.sigma_n_m);
      ops.destroy(inst);
    }
    std::printf("noise    : 4 s on, course %s: %.1f m, 5 Hz %.1f, 50 Hz %.1f\n",
                course_known ? "known" : "unknown", sigma[0], sigma[1],
                sigma[2]);
    Check(std::fabs(sigma[1] / sigma[0] - 1.0) < 0.1 &&
              std::fabs(sigma[2] / sigma[0] - 1.0) < 0.1,
          "the stated error does not depend on the rate of measurements");
  }
}

// In a gap in the fixes while turning, the stated error covers the real one,
// with speed and yaw rate at any rate and without.
void TestStatedErrorInGap() {
  const IhsLocationFilterOps& ops = KalmanCtrvFilterOps();
  constexpr double kDeg = 3.14159265358979323846 / 180.0;
  for (const int hz : {0, 10, 50}) {
    int over = 0;
    int samples = 0;
    double sum = 0.0;
    for (uint64_t seed = 1; seed <= 50; ++seed) {
      void* inst = ops.create(nullptr, nullptr);
      Rng rng(seed);
      double e = 0.0;
      double n = 0.0;
      for (int i = 0; i < 5000; ++i) {
        const double t = i * 0.01;
        const double w = t < 20.0 ? 0.0 : 6.0 * kDeg;  // left
        const double psi = 2.3 + std::fmax(0.0, t - 20.0) * 6.0 * kDeg;
        const double lat = kLat0 + n / ihs::location::test::MetersPerDegLat();
        const double lon =
            kLon0 + e / ihs::location::test::MetersPerDegLon(kLat0);
        const auto push = [&](const IhsMeasurement& m) {
          ops.update(inst, &m);
        };
        if (i % 100 == 0 && t < 40.0) {
          const double s = 3.0 / ihs::location::test::MetersPerDegLat();
          const double s_lon =
              3.0 / ihs::location::test::MetersPerDegLon(kLat0);
          push(PosMeas(lat + s * rng.Gaussian(), lon + s_lon * rng.Gaussian(),
                       3.0, SecToNs(t)));
          push(ScalarMeas(IHS_MEAS_SPEED, 12.0 + 0.1 * rng.Gaussian(), 0.04,
                          SecToNs(t)));
          push(ScalarMeas(IHS_MEAS_HEADING, 90.0 - psi / kDeg + rng.Gaussian(),
                          -1.0, SecToNs(t)));
        }
        if (hz > 0 && i % (100 / hz) == 0) {
          push(ScalarMeas(IHS_MEAS_SPEED, 12.0 + 0.03 * rng.Gaussian(), 0.01,
                          SecToNs(t)));
          push(ScalarMeas(IHS_MEAS_YAW_RATE, w + 0.003 * rng.Gaussian(), 1.0e-4,
                          SecToNs(t)));
        }
        if (t >= 40.0 && i % 50 == 0) {
          IhsPosition out{};
          ops.estimate(inst, SecToNs(t), &out);
          const double d =
              MetersBetween(out.latitude, out.longitude, lat, lon, kLat0);
          over += d > 3.0 * std::fmax(out.sigma_e_m, out.sigma_n_m) ? 1 : 0;
          sum += d * d;
          ++samples;
        }
        e += 0.12 * std::cos(psi);
        n += 0.12 * std::sin(psi);
      }
      ops.destroy(inst);
    }
    const double percent = 100.0 * over / samples;
    const double rms = std::sqrt(sum / samples);
    std::printf(
        "gap      : speed and yaw rate at %d Hz, rms %.2f m, %.1f%% "
        "more than 3 sigma off\n",
        hz, rms, percent);
    Check(percent < 1.0, "the stated error covers the real one in a gap");
    Check(hz == 0 || rms < 3.0, "speed and yaw rate carry through a gap");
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
  TestReportedCourse();
  TestWrongCourse();
  TestCourseInReverse();
  TestNoiseIndependentOfRate();
  TestStatedErrorInGap();

  if (g_failures == 0) {
    std::printf("kalman_ctrv_test: all %d checks passed\n", g_tests);
  } else {
    std::fprintf(stderr, "kalman_ctrv_test: %d/%d checks FAILED\n", g_failures,
                 g_tests);
  }
  return g_failures == 0 ? 0 : 1;
}
