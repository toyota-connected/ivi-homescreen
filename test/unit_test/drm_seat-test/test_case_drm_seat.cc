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

#include <linux/input-event-codes.h>

#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "input/drm_seat.h"
#include "shell/platform/homescreen/flutter_desktop_view_controller_state.h"
#include "shell/platform/homescreen/text_input_plugin.h"

namespace {

using drm::input::InputEvent;
using drm::input::PointerButtonEvent;
using drm::input::PointerEvent;
using drm::input::PointerMotionEvent;
using drm::input::TouchEvent;
using homescreen::DrmSeat;
using homescreen::ViewInput;

struct FakeCursor final : homescreen::ICursorPositionSink {
  void SetPosition(const int32_t x, const int32_t y) override {
    at = {x, y};
    shown = true;
  }
  void Hide() override { shown = false; }
  std::pair<int32_t, int32_t> at{-1, -1};
  bool shown{false};
};

InputEvent Move(const double dx, const double dy) {
  PointerMotionEvent e{};
  e.dx = dx;
  e.dy = dy;
  return PointerEvent{e};
}

InputEvent Button(const bool pressed) {
  PointerButtonEvent e{};
  e.button = BTN_LEFT;
  e.pressed = pressed;
  return PointerEvent{e};
}

InputEvent Touch(const TouchEvent::Type type,
                 const char* device,
                 const int32_t slot = 0,
                 const double x = 0,
                 const double y = 0) {
  TouchEvent e{};
  e.type = type;
  e.slot = slot;
  e.x = x;
  e.y = y;
  e.device_name = device;
  return e;
}

InputEvent TouchFrame(const char* device) {
  return Touch(TouchEvent::Type::Frame, device, -1);
}

// View 0 is 1000x800 at the origin with its pointer in the middle, (500, 400).
class DrmSeatRouting : public ::testing::Test {
 protected:
  void SetUp() override {
    seat_.SetPointerSinkForTest(
        [this](const FlutterPointerEvent* e, const size_t n) {
          got_.insert(got_.end(), e, e + n);
        });
    seat_.SetFocusSinkForTest([this](const int64_t view, const bool focused) {
      focus_.emplace_back(view, focused, got_.size());
    });
    seat_.SetViewport(1000, 800);
    seat_.SetGlCursor(&cursor_[0]);
    seat_.SetRegionTouchDevice("panel-a");
  }

  ViewInput Extra(const int64_t id,
                  const int32_t w = 600,
                  const int32_t h = 400) {
    ViewInput in;
    in.view_id = id;
    in.width = w;
    in.height = h;
    in.gl_cursor = &cursor_[id];
    return in;
  }
  void Commit() { seat_.SetViewControllerState(&state_); }

  std::vector<FlutterPointerEvent> Send(const std::vector<InputEvent>& events) {
    got_.clear();
    seat_.InjectForTest(events);
    return got_;
  }

  static void Expect(const FlutterPointerEvent& e,
                     const int64_t view,
                     const FlutterPointerPhase phase,
                     const double x,
                     const double y) {
    EXPECT_EQ(e.view_id, view);
    EXPECT_EQ(e.phase, phase);
    EXPECT_DOUBLE_EQ(e.x, x);
    EXPECT_DOUBLE_EQ(e.y, y);
  }

  FakeCursor cursor_[4];
  FlutterDesktopViewControllerState state_{};
  DrmSeat seat_{1000, 800};
  std::vector<FlutterPointerEvent> got_;
  // View, focused, and how many pointer events of the Send() came before.
  using Focus = std::tuple<int64_t, bool, size_t>;
  std::vector<Focus> focus_;
};

TEST_F(DrmSeatRouting, ThePointerCrossesToTheViewOnTheRight) {
  seat_.AddViewInput(Extra(1));
  Commit();
  auto e = Send({Move(10, 0)});
  ASSERT_EQ(e.size(), 2u);
  Expect(e[0], 0, kAdd, 510, 400);
  Expect(e[1], 0, kHover, 510, 400);

  e = Send({Move(600, -100)});
  ASSERT_EQ(e.size(), 3u);
  Expect(e[0], 0, kRemove, 1110, 300);
  Expect(e[1], 1, kAdd, 110, 300);
  Expect(e[2], 1, kHover, 110, 300);

  e = Send({Button(true), Button(false)});
  ASSERT_EQ(e.size(), 2u);
  Expect(e[0], 1, kDown, 110, 300);
  Expect(e[1], 1, kUp, 110, 300);
}

TEST_F(DrmSeatRouting, OutputsNotPlacedFollowOneAnother) {
  seat_.AddViewInput(Extra(1));
  seat_.AddViewInput(Extra(2));
  Commit();
  const auto e = Send({Move(1200, -100)});  // x = 1700: 100 into the third
  ASSERT_FALSE(e.empty());
  Expect(e.back(), 2, kHover, 100, 300);
}

TEST_F(DrmSeatRouting, ThePointerStopsWhereTheNextOutputIsShorter) {
  seat_.AddViewInput(Extra(1));
  Commit();
  const auto e = Send({Move(600, 100)});  // y = 500, below view 1's 400 rows
  ASSERT_FALSE(e.empty());
  Expect(e.back(), 0, kHover, 999, 500);
}

TEST_F(DrmSeatRouting, APlacedOutputIsWhereTheConfigPutsIt) {
  auto left = Extra(1);
  left.layout_x = -600;
  left.layout_y = 100;
  seat_.AddViewInput(std::move(left));
  Commit();
  const auto e = Send({Move(-600, 0)});
  ASSERT_FALSE(e.empty());
  Expect(e.back(), 1, kHover, 500, 300);
}

TEST_F(DrmSeatRouting, ExactlyTheOutputUnderThePointerShowsTheCursor) {
  seat_.AddViewInput(Extra(1));
  Commit();
  Send({Move(1, 0)});
  EXPECT_TRUE(cursor_[0].shown);
  EXPECT_FALSE(cursor_[1].shown);
  Send({Move(549, -200)});
  EXPECT_FALSE(cursor_[0].shown);
  EXPECT_TRUE(cursor_[1].shown);
  EXPECT_EQ(cursor_[1].at, (std::pair<int32_t, int32_t>{50, 200}));
  Send({Move(-100, 0)});
  EXPECT_TRUE(cursor_[0].shown);
  EXPECT_FALSE(cursor_[1].shown);
}

TEST_F(DrmSeatRouting, ADragStaysWithTheViewItStartedIn) {
  seat_.AddViewInput(Extra(1));
  Commit();
  Send({Move(0, 0), Button(true)});
  auto e = Send({Move(600, -100)});
  ASSERT_EQ(e.size(), 1u);
  Expect(e[0], 0, kMove, 1100, 300);
  EXPECT_TRUE(cursor_[1].shown);
  e = Send({Button(false), Move(1, 0)});
  ASSERT_EQ(e.size(), 4u);
  Expect(e[0], 0, kUp, 1100, 300);
  Expect(e[1], 0, kRemove, 1100, 300);
  Expect(e[2], 1, kAdd, 101, 300);
  Expect(e[3], 1, kHover, 101, 300);
}

TEST_F(DrmSeatRouting, ATouchReachesItsPanelsViewTurned) {
  struct Case {
    int32_t rotation;
    double x;
    double y;
  };
  // A finger a quarter across and a tenth down the panel, on a 400x600 or
  // 600x400 view.
  for (const Case c : {Case{0, 150, 40}, Case{90, 360, 150},
                       Case{180, 450, 360}, Case{270, 40, 450}}) {
    DrmSeat seat(1000, 800);
    std::vector<FlutterPointerEvent> got;
    seat.SetPointerSinkForTest(
        [&got](const FlutterPointerEvent* e, const size_t n) {
          got.insert(got.end(), e, e + n);
        });
    const bool swap = c.rotation % 180 != 0;
    auto in = Extra(1, swap ? 400 : 600, swap ? 600 : 400);
    in.rotation = c.rotation;
    in.touch_device = "panel-b";
    seat.AddViewInput(std::move(in));
    seat.SetViewControllerState(&state_);
    seat.InjectForTest(
        {Touch(TouchEvent::Type::Down, "ACME panel-b", 0, 0.25, 0.1),
         TouchFrame("ACME panel-b")});
    ASSERT_EQ(got.size(), 1u) << c.rotation;
    Expect(got[0], 1, kDown, c.x, c.y);
  }
}

TEST_F(DrmSeatRouting, TwoPanelsFirstFingersAreTwoDevices) {
  auto in = Extra(1);
  in.touch_device = "panel-b";
  seat_.AddViewInput(std::move(in));
  Commit();
  const auto down = Send({Touch(TouchEvent::Type::Down, "panel-a", 0, 0.5, 0.5),
                          TouchFrame("panel-a"),
                          Touch(TouchEvent::Type::Down, "panel-b", 0, 0.5, 0.5),
                          TouchFrame("panel-b")});
  ASSERT_EQ(down.size(), 2u);
  Expect(down[0], 0, kDown, 500, 400);
  Expect(down[1], 1, kDown, 300, 200);
  EXPECT_EQ(down[0].device, 0);
  EXPECT_NE(down[1].device, down[0].device);
  // An up has no position: each lifts where its own finger was.
  const auto up =
      Send({Touch(TouchEvent::Type::Up, "panel-a"), TouchFrame("panel-a"),
            Touch(TouchEvent::Type::Up, "panel-b"), TouchFrame("panel-b")});
  ASSERT_EQ(up.size(), 2u);
  Expect(up[0], 0, kUp, 500, 400);
  Expect(up[1], 1, kUp, 300, 200);
  EXPECT_EQ(up[1].device, down[1].device);
}

TEST_F(DrmSeatRouting, AnUnmatchedPanelReachesTheFirstView) {
  seat_.AddViewInput(Extra(1));
  Commit();
  const auto e = Send({Touch(TouchEvent::Type::Down, "other", 0, 0.5, 0.5),
                       TouchFrame("other")});
  ASSERT_EQ(e.size(), 1u);
  Expect(e[0], 0, kDown, 500, 400);
}

TEST_F(DrmSeatRouting, AnUnpluggedOutputLetsGoOfThePointer) {
  seat_.AddViewInput(Extra(1));
  Commit();
  Send({Move(700, -200), Button(true)});
  seat_.OnViewOutputChanged(&state_, 1, std::nullopt);
  auto e = Send({});
  ASSERT_EQ(e.size(), 2u);
  Expect(e[0], 1, kCancel, 200, 200);
  Expect(e[1], 1, kRemove, 200, 200);
  EXPECT_TRUE(cursor_[0].shown);
  EXPECT_FALSE(cursor_[1].shown);
  // The button is let go of on an output that never saw it pressed.
  EXPECT_TRUE(Send({Button(false)}).empty());
  // And there is nowhere to the right to go.
  e = Send({Move(300, 0)});
  ASSERT_FALSE(e.empty());
  Expect(e.back(), 0, kHover, 999, 200);

  seat_.OnViewOutputChanged(&state_, 1, std::make_pair(600, 400));
  e = Send({Move(51, 0)});
  ASSERT_FALSE(e.empty());
  Expect(e.back(), 1, kHover, 50, 200);
}

TEST_F(DrmSeatRouting, AnUnpluggedOutputCancelsItsTouches) {
  auto in = Extra(1);
  in.touch_device = "panel-b";
  seat_.AddViewInput(std::move(in));
  Commit();
  Send({Touch(TouchEvent::Type::Down, "panel-b", 2, 0.5, 0.5),
        TouchFrame("panel-b")});
  seat_.OnViewOutputChanged(&state_, 1, std::nullopt);
  const auto e = Send({});
  ASSERT_EQ(e.size(), 1u);
  Expect(e[0], 1, kCancel, 300, 200);
  EXPECT_TRUE(Send({Touch(TouchEvent::Type::Down, "panel-b", 0, 0.1, 0.1),
                    TouchFrame("panel-b")})
                  .empty());
  // A finger held since before it went is not down again when it is back.
  seat_.OnViewOutputChanged(&state_, 1, std::make_pair(600, 400));
  EXPECT_TRUE(Send({Touch(TouchEvent::Type::Motion, "panel-b", 2, 0.6, 0.5),
                    TouchFrame("panel-b")})
                  .empty());
}

TEST_F(DrmSeatRouting, TheOutputsAfterAnUnpluggedOneCloseUp) {
  seat_.AddViewInput(Extra(1));
  seat_.AddViewInput(Extra(2));
  Commit();
  Send({Move(1300, -200)});  // 200 into the third
  seat_.OnViewOutputChanged(&state_, 1, std::nullopt);
  Send({});
  EXPECT_EQ(cursor_[2].at, (std::pair<int32_t, int32_t>{200, 200}));
  auto e = Send({Move(1, 0)});
  ASSERT_FALSE(e.empty());
  Expect(e.back(), 2, kHover, 201, 200);
  e = Send({Move(-202, 0)});
  ASSERT_FALSE(e.empty());
  Expect(e.back(), 0, kHover, 999, 200);
}

TEST_F(DrmSeatRouting, AResizedOutputIsClampedToItsNewExtent) {
  seat_.AddViewInput(Extra(1));
  Commit();
  seat_.OnViewOutputChanged(&state_, 1, std::make_pair(300, 400));
  const auto e = Send({Move(5000, -200)});
  ASSERT_FALSE(e.empty());
  Expect(e.back(), 1, kHover, 299, 200);
}

TEST_F(DrmSeatRouting, AClickFocusesItsViewBeforeThePressReachesIt) {
  seat_.AddViewInput(Extra(1));
  Commit();
  Send({Move(600, -100)});
  EXPECT_TRUE(focus_.empty()) << "hovering is not focus";
  Send({Button(true), Button(false)});
  EXPECT_EQ(focus_, (std::vector<Focus>{{1, true, 0}}));
  focus_.clear();
  Send({Button(true), Button(false)});
  EXPECT_TRUE(focus_.empty()) << "it had focus already";
  Send({Move(-600, 0)});
  Send({Button(true), Button(false)});
  EXPECT_EQ(focus_, (std::vector<Focus>{{1, false, 0}, {0, true, 0}}));
}

TEST_F(DrmSeatRouting, ATouchFocusesItsPanelsView) {
  auto in = Extra(1);
  in.touch_device = "panel-b";
  seat_.AddViewInput(std::move(in));
  Commit();
  Send({Touch(TouchEvent::Type::Down, "panel-a", 0, 0.5, 0.5),
        TouchFrame("panel-a")});
  Send({Touch(TouchEvent::Type::Down, "panel-b", 0, 0.5, 0.5),
        TouchFrame("panel-b"),
        Touch(TouchEvent::Type::Motion, "panel-a", 0, 0.6, 0.5),
        TouchFrame("panel-a")});
  EXPECT_EQ(focus_,
            (std::vector<Focus>{{0, true, 0}, {0, false, 0}, {1, true, 0}}))
      << "a finger that only moves takes no focus";
}

TEST_F(DrmSeatRouting, AnEngineWithOneViewIsToldNothing) {
  Commit();
  Send({Button(true), Button(false)});
  EXPECT_TRUE(focus_.empty());
}

TEST_F(DrmSeatRouting, FocusLeavesAnOutputThatIsUnplugged) {
  seat_.AddViewInput(Extra(1));
  Commit();
  Send({Move(600, -100), Button(true), Button(false)});
  focus_.clear();
  seat_.OnViewOutputChanged(&state_, 1, std::nullopt);
  Send({});
  ASSERT_EQ(focus_.size(), 2u);
  EXPECT_EQ(std::get<0>(focus_[0]), 1);
  EXPECT_FALSE(std::get<1>(focus_[0]));
  EXPECT_EQ(std::get<0>(focus_[1]), 0);
  EXPECT_TRUE(std::get<1>(focus_[1]));
  focus_.clear();
  seat_.OnViewOutputChanged(&state_, 0, std::nullopt);
  Send({});
  ASSERT_EQ(focus_.size(), 1u) << "none left to have it";
  EXPECT_EQ(std::get<0>(focus_[0]), 0);
  EXPECT_FALSE(std::get<1>(focus_[0]));
}

}  // namespace
