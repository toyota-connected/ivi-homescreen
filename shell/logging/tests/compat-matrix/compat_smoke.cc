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

// shell/logging/tests/compat-matrix/compat_smoke.cc
//
// Compat-matrix smoke test. Exercises the pieces that have to keep compiling
// (and running) across the C++17/20/23 toolchains and both DLT settings:
//
//   1. The logger.hpp lifecycle: IHS_LOGGING_START/STOP/FLUSH.
//   2. IHS_LOG_INFO format strings under both the std::format backend ("{}")
//      and the snprintf fallback ("%d"/"%s"), guarded by the same IHS_HAS_*
//      macros that switch the backend inside ihs::format_to.
//   3. The direct DltBridge::log() path (pre-formatted strings).
//   4. The per-thread SPSC ring: push N messages, flush, confirm zero drops.
//   5. Ring depth: within bounds, a power of two, and equal to
//      IHS_LOG_RING_CAPACITY when that asks for a legal depth. The CMake side
//      registers this binary twice, once with that variable set.
//
// The logging surface (ihs_log_* + the console/file sinks) is always compiled
// in; ENABLE_DLT only adds the DLT sink. So the same body runs in both
// variants — with DLT off the records simply fan out to the console sink. When
// libdlt is absent the DLT sink self-disables but logging still works via
// console, so the context stays valid either way.
//
// Prints "compat_smoke OK" on success and exits 0. A failing assertion aborts.

#include "logger.hpp"

#include "bridge.hpp"
#include "lazy_context.hpp"
#include "ring_registry.hpp"
#include "thread_ring.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

namespace {

void check(bool cond, const char* what) {
  if (!cond) {
    std::fprintf(stderr, "compat_smoke: FAIL: %s\n", what);
    std::abort();
  }
}

}  // namespace

int main() {
  // 0. A context opened before logging starts must not stay unresolved. A
  // plain cached static would hold the -1 forever and silence its call site
  // for the process; LazyLogContext re-attempts.
  static ihs::dlt::LazyLogContext kEarly("EARL");
  check(kEarly.index() < 0, "no context before start");

  // 1. Lifecycle.
  IHS_LOGGING_START("SMOK", "compat smoke");

  check(kEarly.index() >= 0, "the early context resolves once logging is up");

  // 2. Format-string portability. The context is valid regardless of DLT — the
  // console sink is always available — so the format paths always run.
  static IhsLogContext kCtx("SMOK", "smoke ctx");
  check(kCtx.is_valid(), "context should be valid (console sink always works)");

#if defined(IHS_HAS_FORMAT_TO_N)
  // C++20+: std::format backend — {} placeholders, compile-time checked.
  IHS_LOG_INFO(kCtx, "hello {}", "world");
  IHS_LOG_INFO(kCtx, "id={} flag={}", 42, true);
#else
  // C++17: snprintf fallback — printf-style placeholders.
  IHS_LOG_INFO(kCtx, "hello %s", "world");
  IHS_LOG_INFO(kCtx, "id=%d flag=%d", 42, 1);
#endif

  // 3. Direct log() path (pre-formatted, no format args). Acquire the bridge
  // handle directly — this harness compiles the bridge sources in, so the C++
  // API is available (the shell reaches the bridge only through the C ABI).
  const auto direct = ihs::dlt::DltBridge::instance().acquire_context(
      std::string_view{"SMOK"}, std::string_view{"smoke ctx"});
  const bool pushed = ihs::dlt::DltBridge::instance().log(
      direct, ihs::dlt::LogLevel::Info,
      std::string_view{"pre-formatted message"});
  check(pushed, "direct log push");

  // 4. Ring push stress: stay well under the ring depth so the worker drains
  // between bursts without any drops. Derived from ring_capacity() rather than
  // hardcoded, so the burst stays proportional when the depth is configured.
  auto& ring = ihs::dlt::RingRegistry::thread_local_ring();
  const std::uint64_t dropped_before = ring.dropped();
  const int burst = static_cast<int>(ihs::dlt::ring_capacity() / 2);

  for (int i = 0; i < burst; ++i) {
    IHS_LOG_INFO(kCtx,
#if defined(IHS_HAS_FORMAT_TO_N)
                 "burst {}",
#else
                 "burst %d",
#endif
                 i);
  }
  IHS_LOGGING_FLUSH();
  std::this_thread::sleep_for(std::chrono::milliseconds(25));

  check(ring.dropped() == dropped_before,
        "ring should not drop within capacity");

  // 5. Ring depth. The invariants the index mask depends on, plus the one that
  // makes the knob worth having: a depth that is read but not applied would
  // leave a diagnostic run shedding records while the operator believes it
  // raised the ceiling.
  const std::size_t capacity = ihs::dlt::ring_capacity();
  check(capacity >= ihs::dlt::kMinRingCapacity &&
            capacity <= ihs::dlt::kMaxRingCapacity,
        "ring capacity within bounds");
  check((capacity & (capacity - 1)) == 0, "ring capacity is a power of two");

  if (const char* asked = std::getenv("IHS_LOG_RING_CAPACITY");
      asked != nullptr && *asked != '\0') {
    const unsigned long long want = std::strtoull(asked, nullptr, 10);
    // Only a legal request must be honored exactly; anything else is clamped
    // or rounded on purpose, and the bounds checks above already cover it.
    if (want != 0 && (want & (want - 1)) == 0 &&
        want >= ihs::dlt::kMinRingCapacity &&
        want <= ihs::dlt::kMaxRingCapacity) {
      check(capacity == want, "configured ring capacity is honored");
    }
  }

  // 6. The C ABI reports the same depth, and a drop count that covers this
  // thread's ring (it sums every ring, so it can only be larger).
  check(ihs_log_ring_capacity() == capacity, "ihs_log_ring_capacity matches");
  check(ihs_log_dropped() >= ring.dropped(), "ihs_log_dropped covers the ring");

  IHS_LOGGING_FLUSH();
  IHS_LOGGING_STOP();

#if defined(ENABLE_DLT)
  const int dlt = 1;
#else
  const int dlt = 0;
#endif
  std::printf("compat_smoke OK (cxx=%ld, ENABLE_DLT=%d)\n",
              static_cast<long>(__cplusplus), dlt);
  return 0;
}
