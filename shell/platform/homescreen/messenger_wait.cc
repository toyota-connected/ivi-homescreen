// Copyright 2026 Toyota Connected North America
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "messenger_wait.h"

bool WaitForPostedSend(std::future<bool>& result,
                       const std::function<bool()>& detached,
                       const std::chrono::milliseconds poll) {
  while (result.wait_for(poll) != std::future_status::ready) {
    if (detached()) {
      return false;
    }
  }
  try {
    return result.get();
  } catch (const std::future_error&) {
    return false;  // the task was destroyed without running
  }
}
