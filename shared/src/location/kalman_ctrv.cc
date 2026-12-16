/*
 * Copyright 2026 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 */

#include "kalman_ctrv.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "location.hpp"  // ValidLatLon

namespace ihs::location {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kMetersPerDegLat = 111320.0;

// Below this yaw rate the arc is straight; use the limit form to avoid a
// 1/omega singularity.
constexpr double kOmegaEps = 1.0e-4;  // rad/s

// Process-noise 1-sigma (the two tuning knobs): longitudinal acceleration and
// yaw acceleration. The "qa="/"qw=" config values are these sigmas, squared to
// variances in Create(). Each is how far the speed or the yaw rate wanders in
// one second. Defaults suit a road vehicle.
constexpr double kDefaultSigmaA = 2.0;   // m/s^2
constexpr double kDefaultSigmaW = 0.15;  // rad/s^2
// Seed variances for the states a single position cannot observe.
constexpr double kInitSpeedVar = 50.0 * 50.0;   // (m/s)^2
constexpr double kInitYawRateVar = 1.0 * 1.0;   // (rad/s)^2
constexpr double kDefaultPosVar = 10.0 * 10.0;  // m^2
// Chi-square gates: 2-DOF (position) and 1-DOF (scalar) at p=0.001.
constexpr double kChi2Gate2Dof = 13.816;
constexpr double kChi2Gate1Dof = 10.828;
constexpr int kMaxConsecutiveRejects = 3;
constexpr double kReanchorMeters = 10000.0;
constexpr double kMinSpeedForBearing = 0.5;
// The course is known, and CTRV can take over, once its 1-sigma is below this.
// With a measured speed the bound is looser: the speed says it is moving, and
// cannot be what is wrong about the course.
constexpr double kMaxCourseSigma = 0.25;          // rad
constexpr double kMaxCourseSigmaMeasured = 0.40;  // rad
// Too slow for a course: below this a measured speed is standing still.
constexpr double kMinSpeedForCourse = 1.0;  // m/s
// The error of a measured course that comes without one: a receiver's velocity
// error across the course, over the speed, and a floor for its lag in a turn.
constexpr double kCourseVelocitySigma = 0.5;             // m/s
constexpr double kCourseSigmaFloor = 2.0 * kPi / 180.0;  // rad
// Past this heading variance CTRV's linearization says nothing; find the
// course again.
constexpr double kLostHeadingVar = 1.0;  // rad^2
// A measurement this much older than the newest is still used: separate
// sources do not deliver in step.
constexpr double kMaxLateness = 0.5;  // s
// How long a speed sample vouches for the speed.
constexpr double kSpeedMaxAge = 2.0;  // s

// The longest prediction step, and the most steps: past their product, 20 s,
// the steps get longer.
constexpr double kMaxStep = 0.5;  // s
constexpr double kMaxSteps = 40.0;

double MetersPerDegLon(double lat_deg) {
  // Clamp near the poles (cos -> 0) so the meters<->degrees divisor stays
  // finite.
  constexpr double kMinMetersPerDegLon = 1.0;
  const double scale = kMetersPerDegLat * std::cos(lat_deg * kPi / 180.0);
  return scale > kMinMetersPerDegLon ? scale : kMinMetersPerDegLon;
}

double FiniteVarianceOr(double variance, double fallback) {
  return (std::isfinite(variance) && variance >= 0.0) ? variance : fallback;
}

using Vec5 = std::array<double, 5>;
using Mat5 = std::array<std::array<double, 5>, 5>;

Mat5 Zero5() {
  return Mat5{};
}

Mat5 Identity5() {
  Mat5 m = Zero5();
  for (std::size_t i = 0; i < 5; ++i) {
    m[i][i] = 1.0;
  }
  return m;
}

Mat5 Mul(const Mat5& a, const Mat5& b) {
  Mat5 c = Zero5();
  for (std::size_t i = 0; i < 5; ++i) {
    for (std::size_t k = 0; k < 5; ++k) {
      const double aik = a[i][k];
      for (std::size_t j = 0; j < 5; ++j) {
        c[i][j] += aik * b[k][j];
      }
    }
  }
  return c;
}

Mat5 Transpose(const Mat5& a) {
  Mat5 t = Zero5();
  for (std::size_t i = 0; i < 5; ++i) {
    for (std::size_t j = 0; j < 5; ++j) {
      t[i][j] = a[j][i];
    }
  }
  return t;
}

// Parse "qa=<v>" / "qw=<v>" out of the config (space/comma separated, any
// order).
double ParseNamed(const char* config, const char* key, double fallback) {
  if (config == nullptr) {
    return fallback;
  }
  const char* at = std::strstr(config, key);
  if (at == nullptr) {
    return fallback;
  }
  char* end = nullptr;
  const double v = std::strtod(at + std::strlen(key), &end);
  return (end != at + std::strlen(key) && std::isfinite(v) && v > 0.0)
             ? v
             : fallback;
}

// Position and velocity along one axis, constant velocity, with their 2x2
// covariance.
struct Axis {
  double p = 0.0;
  double v = 0.0;
  double ppp = 0.0;
  double ppv = 0.0;
  double pvv = 0.0;

  // @qa is the acceleration variance a second adds.
  void Predict(double dt, double qa) {
    p += v * dt;
    ppp += dt * (2.0 * ppv + dt * pvv) + qa * dt * dt * dt / 3.0;
    ppv += dt * pvv + qa * 0.5 * dt * dt;
    pvv += qa * dt;
  }
  void CorrectPosition(double y, double r) {
    const double s = ppp + r;
    const double kp = ppp / s;
    const double kv = ppv / s;
    p += kp * y;
    v += kv * y;
    pvv -= kv * ppv;
    ppv *= 1.0 - kp;
    ppp *= 1.0 - kp;
  }
  void CorrectVelocity(double measured, double r) {
    const double s = pvv + r;
    if (!(s > 0.0)) {
      return;
    }
    const double kp = ppv / s;
    const double kv = pvv / s;
    const double y = measured - v;
    p += kp * y;
    v += kv * y;
    ppp -= kp * ppv;
    ppv *= 1.0 - kv;
    pvv *= 1.0 - kv;
  }
};

// Constant-turn-rate-and-velocity extended Kalman filter.
//
// CTRV is linearized about its heading, and one position gives none. Started
// on a guess, the first speed measurement makes it confident of motion along
// the guess, and on most courses it then rejects the fixes that say otherwise.
// So the filter begins by finding the course: position and velocity on two
// independent axes, which is linear and needs no heading. When the velocity
// points somewhere, its state and covariance become CTRV's. A measured
// course and speed are such a velocity.
class KalmanCtrv {
 public:
  // @qa_var / @qw_var are the acceleration / yaw-acceleration noise variances
  // (1-sigma^2) used by the process-noise model.
  KalmanCtrv(double qa_var, double qw_var) : qa_(qa_var), qw_(qw_var) {}

  void Update(const IhsMeasurement& m) {
    switch (m.kind) {
      case IHS_MEAS_POSITION_LLA:
        UpdatePosition(m);
        break;
      case IHS_MEAS_YAW_RATE:
        if (m.value_count >= 1) {
          UpdateScalar(m, /*state=*/4, FiniteVarianceOr(m.variance[0], 0.01));
        }
        break;
      case IHS_MEAS_SPEED:
        if (m.value_count >= 1) {
          UpdateScalar(m, /*state=*/3, FiniteVarianceOr(m.variance[0], 1.0));
        }
        break;
      case IHS_MEAS_HEADING:
        if (m.value_count >= 1) {
          UpdateCourse(m);
        }
        break;
      default:
        break;  // other kinds are not CTRV inputs
    }
  }

  int Estimate(uint64_t t_monotonic_ns, IhsPosition& out) const {
    if (!have_state_) {
      return 0;
    }
    double dt = SecondsSince(t_monotonic_ns);
    if (dt < 0.0) {
      dt = 0.0;
    }
    // What an update at that time would start from.
    KalmanCtrv ahead = *this;
    ahead.Advance(dt, t_monotonic_ns);
    ahead.Report(t_monotonic_ns, dt, out);
    return 1;
  }

  // Exposed for the numerical-Jacobian unit test.
  static Vec5 PredictStateFor(const Vec5& x, double dt) {
    return PredictState(x, dt);
  }
  static Mat5 JacobianFor(const Vec5& x, double dt) { return Jacobian(x, dt); }

 private:
  [[nodiscard]] double SecondsSince(uint64_t t_monotonic_ns) const {
    const int64_t d =
        static_cast<int64_t>(t_monotonic_ns) - static_cast<int64_t>(last_t_ns_);
    return static_cast<double>(d) * 1e-9;
  }

  // CTRV motion model: propagate the state forward by dt.
  static Vec5 PredictState(const Vec5& x, double dt) {
    const double px = x[0];
    const double py = x[1];
    const double psi = x[2];
    const double v = x[3];
    const double w = x[4];
    Vec5 out = x;
    if (std::fabs(w) > kOmegaEps) {
      const double psi_new = psi + w * dt;
      out[0] = px + (v / w) * (std::sin(psi_new) - std::sin(psi));
      out[1] = py + (v / w) * (-std::cos(psi_new) + std::cos(psi));
      out[2] = psi_new;
    } else {
      out[0] = px + v * std::cos(psi) * dt;
      out[1] = py + v * std::sin(psi) * dt;
      out[2] = psi + w * dt;
    }
    out[3] = v;
    out[4] = w;
    return out;
  }

  // Analytic Jacobian d f / d x of PredictState (verified numerically in
  // tests).
  static Mat5 Jacobian(const Vec5& x, double dt) {
    const double psi = x[2];
    const double v = x[3];
    const double w = x[4];
    Mat5 f = Identity5();
    if (std::fabs(w) > kOmegaEps) {
      const double a = psi + w * dt;
      const double sa = std::sin(a);
      const double ca = std::cos(a);
      const double sp = std::sin(psi);
      const double cp = std::cos(psi);
      f[0][2] = (v / w) * (ca - cp);
      f[0][3] = (1.0 / w) * (sa - sp);
      f[0][4] = (v * dt / w) * ca - (v / (w * w)) * (sa - sp);
      f[1][2] = (v / w) * (sa - sp);
      f[1][3] = (1.0 / w) * (-ca + cp);
      f[1][4] = (v * dt / w) * sa - (v / (w * w)) * (-ca + cp);
    } else {
      // Straight-line branch: PredictState uses px += v cos(psi) dt (no omega
      // term), so d(px,py)/d(omega) is exactly 0 here — the Jacobian must match
      // the predict actually used, not the w->0 limit of the arc form, or the
      // covariance is inconsistent with the propagation. Omega stays observable
      // across steps through psi' = psi + omega dt (f[2][4] below).
      const double sp = std::sin(psi);
      const double cp = std::cos(psi);
      f[0][2] = -v * sp * dt;
      f[0][3] = cp * dt;
      f[1][2] = v * cp * dt;
      f[1][3] = sp * dt;
    }
    f[2][4] = dt;
    return f;
  }

  // Process noise from acceleration and yaw acceleration, white in time: over
  // a second it adds up the same in one step as in fifty, so a fast source does
  // not make the filter surer of itself.
  [[nodiscard]] Mat5 ProcessNoise(double dt, double psi) const {
    // The integral over the step, for a state and its rate.
    const double pp = dt * dt * dt / 3.0;
    const double pr = 0.5 * dt * dt;
    const double c = std::cos(psi);
    const double s = std::sin(psi);
    Mat5 q = Zero5();
    q[0][0] = qa_ * pp * c * c;
    q[0][1] = q[1][0] = qa_ * pp * c * s;
    q[1][1] = qa_ * pp * s * s;
    q[0][3] = q[3][0] = qa_ * pr * c;
    q[1][3] = q[3][1] = qa_ * pr * s;
    q[3][3] = qa_ * dt;
    q[2][2] = qw_ * pp;
    q[2][4] = q[4][2] = qw_ * pr;
    q[4][4] = qw_ * dt;
    return q;
  }

  // Predicts state and covariance forward by one step: P' = Fj P Fj^T + Q.
  void Predict(double dt, Vec5& x, Mat5& p) const {
    const Mat5 f = Jacobian(x, dt);
    const Mat5 q = ProcessNoise(dt, x[2]);
    p = Mul(Mul(f, p), Transpose(f));
    for (std::size_t i = 0; i < 5; ++i) {
      for (std::size_t j = 0; j < 5; ++j) {
        p[i][j] += q[i][j];
      }
    }
    x = PredictState(x, dt);
  }

  // Moves the state, whichever it is, forward by dt, in short steps: in a long
  // one the noise of the yaw rate would turn the vehicle without moving it.
  void Advance(double dt, uint64_t t_ns) {
    if (dt <= 0.0) {
      return;
    }
    const double steps =
        std::fmin(std::fmax(std::ceil(dt / kMaxStep), 1.0), kMaxSteps);
    for (int i = 0; i < static_cast<int>(steps); ++i) {
      if (course_known_) {
        Predict(dt / steps, x_, p_);
        if (p_[2][2] > kLostHeadingVar) {
          LoseCourse();
        }
      } else {
        east_.Predict(dt / steps, qa_);
        north_.Predict(dt / steps, qa_);
      }
    }
    last_t_ns_ = t_ns;
  }

  static void SetBearing(double ve, double vn, bool moving, IhsPosition& out) {
    double course = 0.0;
    if (moving) {
      course = std::atan2(ve, vn) * 180.0 / kPi;  // clockwise from north
      if (course < 0.0) {
        course += 360.0;
      }
    }
    out.bearing_deg = course;
    out.has_bearing = moving ? 1 : 0;
  }

  [[nodiscard]] bool SpeedIsFresh(uint64_t t_ns) const {
    return have_speed_ &&
           std::fabs(static_cast<double>(static_cast<int64_t>(t_ns) -
                                         static_cast<int64_t>(speed_t_ns_)) *
                     1e-9) <= kSpeedMaxAge;
  }

  // The state as a position. @dt is the time since the last measurement.
  void Report(uint64_t t_monotonic_ns, double dt, IhsPosition& out) const {
    if (!course_known_) {
      ReportFindingCourse(t_monotonic_ns, dt, out);
      return;
    }
    out.latitude = anchor_lat_ + x_[1] / kMetersPerDegLat;
    out.longitude = anchor_lon_ + x_[0] / MetersPerDegLon(anchor_lat_);
    out.mode = last_mode_;
    const double v = x_[3];
    out.speed_mps = std::fabs(v);
    SetBearing(v * std::cos(x_[2]), v * std::sin(x_[2]),
               out.speed_mps > kMinSpeedForBearing, out);
    out.t_monotonic_ns = t_monotonic_ns;
    out.sigma_e_m = std::sqrt(p_[0][0] > 0.0 ? p_[0][0] : 0.0);
    out.sigma_n_m = std::sqrt(p_[1][1] > 0.0 ? p_[1][1] : 0.0);
    out.sigma_v_mps = std::sqrt(p_[3][3] > 0.0 ? p_[3][3] : 0.0);
  }

  // Report() while the course is not known.
  void ReportFindingCourse(uint64_t t_ns, double dt, IhsPosition& out) const {
    const Axis& e = east_;
    const Axis& n = north_;
    out.latitude = anchor_lat_ + n.p / kMetersPerDegLat;
    out.longitude = anchor_lon_ + e.p / MetersPerDegLon(anchor_lat_);
    out.mode = last_mode_;
    const double v = std::hypot(e.v, n.v);
    const double var_v = 0.5 * (e.pvv + n.pvv);
    const bool measured = SpeedIsFresh(t_ns);
    out.speed_mps = measured ? speed_ : v;
    SetBearing(e.v, n.v, std::fmin(v, out.speed_mps) > kMinSpeedForBearing,
               out);
    out.t_monotonic_ns = t_ns;
    out.sigma_e_m = std::sqrt(std::fmax(e.ppp, 0.0));
    out.sigma_n_m = std::sqrt(std::fmax(n.ppp, 0.0));
    out.sigma_v_mps =
        std::sqrt(std::fmax(measured ? speed_var_ + qa_ * dt : var_v, 0.0));
  }

  // Hands over to CTRV once the velocity gives a course.
  void FindCourse() {
    const double ve = east_.v;
    const double vn = north_.v;
    const double v2 = ve * ve + vn * vn;
    const bool measured = SpeedIsFresh(last_t_ns_);
    if (measured && speed_ < kMinSpeedForCourse) {
      return;
    }
    if (v2 < kMinSpeedForCourse * kMinSpeedForCourse) {
      return;
    }
    const double var_psi =
        (vn * vn * east_.pvv + ve * ve * north_.pvv) / (v2 * v2);
    const double limit = measured ? kMaxCourseSigmaMeasured : kMaxCourseSigma;
    if (var_psi > limit * limit) {
      return;
    }
    const double v = std::sqrt(v2);
    x_ = {east_.p, north_.p, std::atan2(vn, ve), v, 0.0};
    // J P J^T, J the derivative of (px, py, psi, v) by (px, py, ve, vn).
    const double psi_e = -vn / v2;
    const double psi_n = ve / v2;
    const double v_e = ve / v;
    const double v_n = vn / v;
    p_ = Zero5();
    p_[0][0] = east_.ppp;
    p_[1][1] = north_.ppp;
    p_[0][2] = p_[2][0] = psi_e * east_.ppv;
    p_[1][2] = p_[2][1] = psi_n * north_.ppv;
    p_[0][3] = p_[3][0] = v_e * east_.ppv;
    p_[1][3] = p_[3][1] = v_n * north_.ppv;
    p_[2][2] = var_psi;
    p_[2][3] = p_[3][2] = psi_e * v_e * east_.pvv + psi_n * v_n * north_.pvv;
    p_[3][3] = v_e * v_e * east_.pvv + v_n * v_n * north_.pvv;
    p_[4][4] = kInitYawRateVar;
    course_known_ = true;
    if (measured) {
      CorrectScalar(/*state=*/3, speed_, speed_var_);
    }
  }

  // The heading has drifted too far to linearize about, as after standing with
  // no fix saying which way it points: back to finding it.
  void LoseCourse() {
    const double c = std::cos(x_[2]);
    const double s = std::sin(x_[2]);
    const double v = x_[3];
    const double across = v * v * p_[2][2];
    east_ = {x_[0], v * c, p_[0][0], 0.0, c * c * p_[3][3] + s * s * across};
    north_ = {x_[1], v * s, p_[1][1], 0.0, s * s * p_[3][3] + c * c * across};
    course_known_ = false;
  }

  void Seed(double lat, double lon, double var_e, double var_n, uint64_t t_ns) {
    anchor_lat_ = lat;
    anchor_lon_ = lon;
    east_ = {0.0, 0.0, var_e, 0.0, kInitSpeedVar};
    north_ = {0.0, 0.0, var_n, 0.0, kInitSpeedVar};
    course_known_ = false;
    last_t_ns_ = t_ns;
    last_fix_t_ns_ = t_ns;
    have_state_ = true;
    consecutive_rejects_ = 0;
  }

  // Gates a fix on its normalized innovation squared. A persistent run of
  // rejections starts over from the fix.
  bool Rejected(double nis,
                const IhsMeasurement& m,
                double var_e,
                double var_n,
                int mode) {
    if (nis <= kChi2Gate2Dof) {
      consecutive_rejects_ = 0;
      last_mode_ = mode;  // measurement accepted
      return false;
    }
    if (++consecutive_rejects_ >= kMaxConsecutiveRejects) {
      Seed(m.value[0], m.value[1], var_e, var_n, m.t_monotonic_ns);
      last_mode_ = mode;  // reset adopts the measurement
    }
    return true;
  }

  void UpdatePosition(const IhsMeasurement& m) {
    if (m.value_count < 2 || !ValidLatLon(m.value[0], m.value[1])) {
      return;
    }
    const double lat = m.value[0];
    const double lon = m.value[1];
    // Service convention: variance[0] = east, variance[1] = north.
    const double var_e = FiniteVarianceOr(m.variance[0], kDefaultPosVar);
    const double var_n = FiniteVarianceOr(m.variance[1], kDefaultPosVar);
    // mode describes the last ACCEPTED fix, so it is set only on seed/reset and
    // on acceptance below — never for a rejected or out-of-order measurement.
    const int mode = m.value_count >= 3 ? 3 : 2;

    if (!have_state_) {
      Seed(lat, lon, var_e, var_n, m.t_monotonic_ns);
      last_mode_ = mode;
      return;
    }
    const double dt = SecondsSince(m.t_monotonic_ns);
    if (dt < -kMaxLateness || m.t_monotonic_ns < last_fix_t_ns_) {
      return;  // too old, or older than a fix already used: drop
    }
    last_fix_t_ns_ = m.t_monotonic_ns;
    Advance(dt, m.t_monotonic_ns);

    const double z_e = (lon - anchor_lon_) * MetersPerDegLon(anchor_lat_);
    const double z_n = (lat - anchor_lat_) * kMetersPerDegLat;
    // A late fix is compared with where the state was at its time.
    const double late = dt < 0.0 ? dt : 0.0;
    if (!course_known_) {
      const double y_e = z_e - (east_.p + east_.v * late);
      const double y_n = z_n - (north_.p + north_.v * late);
      const double nis =
          y_e * y_e / (east_.ppp + var_e) + y_n * y_n / (north_.ppp + var_n);
      if (Rejected(nis, m, var_e, var_n, mode)) {
        return;
      }
      east_.CorrectPosition(y_e, var_e);
      north_.CorrectPosition(y_n, var_n);
      FindCourse();
      ReanchorIfFar();
      return;
    }
    const Vec5 at = PredictState(x_, late);
    const double y_e = z_e - at[0];
    const double y_n = z_n - at[1];
    // S = H P H^T + R (top-left 2x2 of P plus R), H = [I2 | 0].
    const double s00 = p_[0][0] + var_e;
    const double s01 = p_[0][1];
    const double s10 = p_[1][0];
    const double s11 = p_[1][1] + var_n;
    const double det = s00 * s11 - s01 * s10;
    if (!(std::fabs(det) > 0.0)) {
      return;
    }
    const double inv = 1.0 / det;
    const double si00 = s11 * inv;
    const double si01 = -s01 * inv;
    const double si10 = -s10 * inv;
    const double si11 = s00 * inv;
    const double nis =
        y_e * (si00 * y_e + si01 * y_n) + y_n * (si10 * y_e + si11 * y_n);
    if (Rejected(nis, m, var_e, var_n, mode)) {
      return;
    }

    // K = P H^T S^-1 (P H^T is the first two columns of P).
    std::array<std::array<double, 2>, 5> k{};
    for (std::size_t i = 0; i < 5; ++i) {
      const double a = p_[i][0];
      const double b = p_[i][1];
      k[i][0] = a * si00 + b * si10;
      k[i][1] = a * si01 + b * si11;
    }
    for (std::size_t i = 0; i < 5; ++i) {
      x_[i] += k[i][0] * y_e + k[i][1] * y_n;
    }
    // P = (I - K H) P, H picks rows 0,1.
    Mat5 ikh = Identity5();
    for (std::size_t i = 0; i < 5; ++i) {
      ikh[i][0] -= k[i][0];
      ikh[i][1] -= k[i][1];
    }
    p_ = Mul(ikh, p_);
    Symmetrize();
    ReanchorIfFar();
  }

  // Linear scalar update on a single @state index (yaw rate = 4, speed = 3).
  void UpdateScalar(const IhsMeasurement& m, std::size_t state, double r) {
    if (!have_state_) {
      return;  // no position anchor yet; a scalar alone cannot seed a fix
    }
    const double dt = SecondsSince(m.t_monotonic_ns);
    if (dt < -kMaxLateness || !std::isfinite(m.value[0])) {
      return;
    }
    Advance(dt, m.t_monotonic_ns);
    if (state == 3) {
      speed_ = std::fabs(m.value[0]);
      speed_var_ = r;
      speed_t_ns_ = m.t_monotonic_ns;
      have_speed_ = true;
    }
    if (course_known_) {
      CorrectScalar(state, m.value[0], r);
    } else if (state == 3 && speed_ < kMinSpeedForCourse) {
      // Standing: no velocity on either axis, whatever the course. More than
      // that a speed does not say before there is a course.
      const double still = speed_ * speed_ + r;
      east_.CorrectVelocity(0.0, still);
      north_.CorrectVelocity(0.0, still);
    }
  }

  // A course over ground, degrees clockwise from north.
  void UpdateCourse(const IhsMeasurement& m) {
    if (!have_state_) {
      return;
    }
    const double dt = SecondsSince(m.t_monotonic_ns);
    if (dt < -kMaxLateness || !std::isfinite(m.value[0])) {
      return;
    }
    Advance(dt, m.t_monotonic_ns);
    const double course = kPi / 2.0 - m.value[0] * kPi / 180.0;
    if (!course_known_) {
      if (SpeedIsFresh(last_t_ns_) && speed_ >= kMinSpeedForCourse) {
        CorrectVelocity(course, CourseVariance(m, speed_));
      }
      return;
    }
    // Standing still, a receiver's course is noise.
    const double v = x_[3];
    if (std::fabs(v) < kMinSpeedForCourse) {
      return;
    }
    // Compared with where the state was headed at its time. In reverse the
    // vehicle moves opposite to where it points.
    double at = x_[2] + x_[4] * std::fmin(dt, 0.0);
    if (v < 0.0) {
      at += kPi;
    }
    CorrectBy(/*state=*/2, std::remainder(course - at, 2.0 * kPi),
              CourseVariance(m, std::fabs(v)));
  }

  // The variance of a measured course, rad^2, at @speed.
  static double CourseVariance(const IhsMeasurement& m, double speed) {
    const double across = kCourseVelocitySigma / std::fmax(speed, 0.1);
    const double assumed =
        across * across + kCourseSigmaFloor * kCourseSigmaFloor;
    constexpr double kRadPerDeg = kPi / 180.0;
    return FiniteVarianceOr(m.variance[0] * kRadPerDeg * kRadPerDeg, assumed);
  }

  // While finding the course: a measured course and speed are a velocity. The
  // next fix that agrees hands over, never one course alone.
  void CorrectVelocity(double course, double var_psi) {
    const double c = std::cos(course);
    const double s = std::sin(course);
    const double across = speed_ * speed_ * var_psi;
    const double r_e = (c * c * speed_var_) + (s * s * across);
    const double r_n = (s * s * speed_var_) + (c * c * across);
    const double y_e = (speed_ * c) - east_.v;
    const double y_n = (speed_ * s) - north_.v;
    const double nis =
        (y_e * y_e / (east_.pvv + r_e)) + (y_n * y_n / (north_.pvv + r_n));
    if (!(nis <= kChi2Gate2Dof)) {
      return;  // an outlier (no reset: position drives the fix)
    }
    east_.CorrectVelocity(speed_ * c, r_e);
    north_.CorrectVelocity(speed_ * s, r_n);
  }

  void CorrectScalar(std::size_t state, double measured, double r) {
    CorrectBy(state, measured - x_[state], r);
  }

  // Corrects by an innovation @y on one state.
  void CorrectBy(std::size_t state, double y, double r) {
    const double s = p_[state][state] + r;
    if (!(s > 0.0)) {
      return;
    }
    const double nis = y * y / s;
    if (nis > kChi2Gate1Dof) {
      return;  // reject a scalar outlier (no reset: position drives the fix)
    }
    // K = P H^T / S = column `state` of P over S.
    Vec5 kgain{};
    for (std::size_t i = 0; i < 5; ++i) {
      kgain[i] = p_[i][state] / s;
    }
    for (std::size_t i = 0; i < 5; ++i) {
      x_[i] += kgain[i] * y;
    }
    // P = (I - K H) P, H = e_state^T.
    Mat5 ikh = Identity5();
    for (std::size_t i = 0; i < 5; ++i) {
      ikh[i][state] -= kgain[i];
    }
    p_ = Mul(ikh, p_);
    Symmetrize();
  }

  void Symmetrize() {
    for (std::size_t i = 0; i < 5; ++i) {
      for (std::size_t j = i + 1; j < 5; ++j) {
        const double avg = 0.5 * (p_[i][j] + p_[j][i]);
        p_[i][j] = avg;
        p_[j][i] = avg;
      }
    }
  }

  void ReanchorIfFar() {
    double& e = course_known_ ? x_[0] : east_.p;
    double& n = course_known_ ? x_[1] : north_.p;
    if (std::hypot(e, n) <= kReanchorMeters) {
      return;
    }
    const double old_anchor_lat = anchor_lat_;
    anchor_lat_ += n / kMetersPerDegLat;
    anchor_lon_ += e / MetersPerDegLon(old_anchor_lat);
    e = 0.0;
    n = 0.0;
  }

  double qa_;
  double qw_;
  Vec5 x_{{0.0, 0.0, 0.0, 0.0, 0.0}};
  Mat5 p_ = Zero5();
  // x_ and p_ are the state when the course is known, these until then.
  bool course_known_ = false;
  Axis east_;
  Axis north_;
  // The last ground speed sample, for use when the course is found.
  double speed_ = 0.0;
  double speed_var_ = 0.0;
  uint64_t speed_t_ns_ = 0;
  bool have_speed_ = false;
  double anchor_lat_ = 0.0;
  double anchor_lon_ = 0.0;
  uint64_t last_t_ns_ = 0;
  uint64_t last_fix_t_ns_ = 0;
  int last_mode_ = 2;
  bool have_state_ = false;
  int consecutive_rejects_ = 0;
};

void* Create(void* /*user_data*/, const char* config) {
  try {
    // The config knobs are 1-sigma accelerations; square them to the variances
    // the process-noise model uses, so "qa=2" means 2 m/s^2 (the default).
    const double sigma_a = ParseNamed(config, "qa=", kDefaultSigmaA);
    const double sigma_w = ParseNamed(config, "qw=", kDefaultSigmaW);
    return new KalmanCtrv(sigma_a * sigma_a, sigma_w * sigma_w);
  } catch (...) {
    return nullptr;
  }
}

void Destroy(void* instance) {
  delete static_cast<KalmanCtrv*>(instance);
}

void Update(void* instance, const IhsMeasurement* m) {
  if (instance != nullptr && m != nullptr) {
    static_cast<KalmanCtrv*>(instance)->Update(*m);
  }
}

int Estimate(void* instance, uint64_t t_monotonic_ns, IhsPosition* out) {
  if (instance == nullptr || out == nullptr) {
    return 0;
  }
  return static_cast<const KalmanCtrv*>(instance)->Estimate(t_monotonic_ns,
                                                            *out);
}

}  // namespace

const IhsLocationFilterOps& KalmanCtrvFilterOps() {
  static const IhsLocationFilterOps ops = [] {
    IhsLocationFilterOps o{};
    o.struct_size = sizeof(o);
    o.create = &Create;
    o.destroy = &Destroy;
    o.update = &Update;
    o.estimate = &Estimate;
    return o;
  }();
  return ops;
}

bool RegisterKalmanCtrvFilter() {
  return ihs_location_register_filter("kalman.ctrv", &KalmanCtrvFilterOps(),
                                      nullptr) == 1;
}

void KalmanCtrvPredictForTest(const double x[5], double dt, double out5[5]) {
  Vec5 xin;
  for (std::size_t i = 0; i < 5; ++i) {
    xin[i] = x[i];
  }
  const Vec5 xout = KalmanCtrv::PredictStateFor(xin, dt);
  for (std::size_t i = 0; i < 5; ++i) {
    out5[i] = xout[i];
  }
}

void KalmanCtrvJacobianForTest(const double x[5], double dt, double out25[25]) {
  Vec5 xin;
  for (std::size_t i = 0; i < 5; ++i) {
    xin[i] = x[i];
  }
  const Mat5 f = KalmanCtrv::JacobianFor(xin, dt);
  for (std::size_t i = 0; i < 5; ++i) {
    for (std::size_t j = 0; j < 5; ++j) {
      out25[i * 5 + j] = f[i][j];
    }
  }
}

}  // namespace ihs::location
