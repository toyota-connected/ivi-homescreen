// Copyright 2026 Toyota Connected North America
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#pragma once

#include <chrono>
#include <functional>
#include <future>

// Waits for a platform message posted from a thread other than the platform
// thread.  The wait gives up, returning false, once |detached| reports that
// teardown has taken the engine away from the messenger: from then on the
// platform thread is tearing the view down and may never run the posted send,
// so an unbounded wait would hang the caller, and whatever it holds, for good.
// A send whose task was destroyed without running (its promise broken) also
// returns false.  |detached| is polled every |poll|.
bool WaitForPostedSend(std::future<bool>& result,
                       const std::function<bool()>& detached,
                       std::chrono::milliseconds poll);
