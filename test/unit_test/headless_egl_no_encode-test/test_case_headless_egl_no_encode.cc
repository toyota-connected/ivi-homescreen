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

// headless-egl with no encoder (#958): a packer or consumer that cannot start,
// or IVI_ENC_SINK=none, costs the encoded output and nothing else -- the
// context is made current, frames are presented and dropped, and the failed
// setup is not retried each frame.

#include <memory>

#include "backend/headless_egl/headless_egl.h"
#include "gtest/gtest.h"
#include "scanout_order.h"

namespace {

constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 64;
constexpr int kFrames = 5;

// Refuses every Configure, as an encoder that cannot open does; counts them.
class RejectingConsumer final : public INv12Consumer {
 public:
  explicit RejectingConsumer(int* configures) : configures_(configures) {}
  bool Configure(uint32_t, uint32_t, uint32_t) override {
    ++*configures_;
    return false;
  }
  bool OnFrame(int, const uint8_t*, uint64_t, bool, void (*)(void*), void*)
      override {
    ADD_FAILURE() << "a rejected consumer was handed a frame";
    return false;
  }

 private:
  int* configures_;
};

// Takes every frame and gives it straight back.
class AcceptingConsumer final : public INv12Consumer {
 public:
  bool Configure(uint32_t, uint32_t, uint32_t) override { return true; }
  bool OnFrame(int,
               const uint8_t*,
               uint64_t,
               bool,
               void (*release)(void*),
               void* data) override {
    if (release != nullptr) {
      release(data);
    }
    return true;
  }
};

// Make current and present a few frames. Returns false, having skipped the
// test, when the host has no render node for EGL.
bool RenderFrames(HeadlessEglBackend& backend) {
  if (!backend.MakeCurrent()) {
    // MakeCurrent fails only before a context exists: no usable render node.
    return false;
  }
  for (int i = 0; i < kFrames; ++i) {
    EXPECT_TRUE(backend.MakeCurrent()) << "frame " << i;
    EXPECT_TRUE(backend.Present(nullptr)) << "frame " << i;
  }
  backend.ClearCurrent();
  return true;
}

}  // namespace

TEST(HeadlessEglNoEncode, NoneOpensNoEncoder) {
  EXPECT_EQ(MakeHeadlessEglConsumer("none"), nullptr);
}

TEST(HeadlessEglNoEncode, AnUnknownSpecNamesNoConsumer) {
  EXPECT_EQ(MakeHeadlessEglConsumer("bogus:x"), nullptr);
}

TEST(HeadlessEglNoEncode, ARejectedConsumerStillRenders) {
  int configures = 0;
  HeadlessEglBackend backend(kWidth, kHeight,
                             std::make_unique<RejectingConsumer>(&configures));
  if (!RenderFrames(backend)) {
    GTEST_SKIP() << "no render node EGL can use on this host";
  }
  // Tried once, not again for every frame.
  EXPECT_EQ(configures, 1);
}

TEST(HeadlessEglNoEncode, NoConsumerRenders) {
  HeadlessEglBackend backend(kWidth, kHeight, nullptr);
  if (!RenderFrames(backend)) {
    GTEST_SKIP() << "no render node EGL can use on this host";
  }
}

// The frame held for the encoder goes back to the GBM surface while the EGL
// surface is still there: a driver frees the state that takes it with it.
TEST(HeadlessEglNoEncode, TheHeldFrameGoesBackBeforeItsSurfaceGoes) {
  auto backend = std::make_unique<HeadlessEglBackend>(
      kWidth, kHeight, std::make_unique<AcceptingConsumer>());
  if (!RenderFrames(*backend)) {
    GTEST_SKIP() << "no render node EGL can use on this host";
  }
  const scanout_order::Watch watch;
  backend.reset();
  if (watch.returned == 0) {
    GTEST_SKIP() << "the encode path did not come up, so no frame was held";
  }
  EXPECT_TRUE(watch.surface_gone);
  EXPECT_EQ(watch.returned_late, 0);
}
