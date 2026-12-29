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

#include <poll.h>

#include <chrono>
#include <cstdint>

#include "backend/common/sync_file_time.h"

// How much longer the flip of a committed frame may take, once a wait for it
// has run out of @p timeout. A flip waits for the frame's fence first and for
// the vblank after it, so its event is late only once the GPU has been done for
// the whole timeout, however long the frame took to draw.

// @p signaled_ns is when the fence signaled; 0 when the kernel does not say.
[[nodiscard]] constexpr std::chrono::nanoseconds FlipGraceAfterSignal(
    const uint64_t signaled_ns,
    const uint64_t now_ns,
    const std::chrono::nanoseconds timeout) {
  if (signaled_ns == 0) {
    return std::chrono::nanoseconds::zero();
  }
  const auto since =
      std::chrono::nanoseconds(now_ns > signaled_ns ? now_ns - signaled_ns : 0);
  return since < timeout ? timeout - since : std::chrono::nanoseconds::zero();
}

// All of @p timeout while the sync_file @p fence_fd has not signaled, what is
// left of it since then, and none for a frame without a fence (-1).
[[nodiscard]] inline std::chrono::nanoseconds FlipGraceLeft(
    const int fence_fd,
    const uint64_t now_ns,
    const std::chrono::nanoseconds timeout) {
  if (fence_fd < 0) {
    return std::chrono::nanoseconds::zero();
  }
  pollfd pfd{fence_fd, POLLIN, 0};
  if (::poll(&pfd, 1, 0) == 0) {
    return timeout;
  }
  return FlipGraceAfterSignal(SyncFileSignaledNs(fence_fd), now_ns, timeout);
}
