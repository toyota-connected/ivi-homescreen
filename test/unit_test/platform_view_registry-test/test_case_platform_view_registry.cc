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

// Exercises PlatformViewRegistry: the legacy callback-table lifecycle, the
// runtime factory path, and registry-owned instance destruction on dispose.
// No engine state is needed — a null state disables only the compositor-surface
// safety nets, which are guarded.

#include <memory>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <vector>

#include "gtest/gtest.h"
#include "platform/homescreen/platform_views/platform_view.h"
#include "platform/homescreen/platform_views/platform_view_listener.h"
#include "platform/homescreen/platform_views/platform_view_registry.h"
#include "platform/homescreen/platform_views/platform_views_handler.h"

#include "ihs/platform_view.h"

namespace {

// Captured through the listener context so callbacks are observable.
struct Probe {
  int resize = 0;
  int dispose = 0;
  double last_w = 0;
  double last_h = 0;
  int accept = 0;
  int reject = 0;
  int renegotiate = 0;
  int suspend_calls = 0;
  int last_suspended = -1;
  int32_t last_gesture_id = -1;
  void* last_gesture_data = nullptr;
};

void ProbeResize(double w, double h, void* data) {
  auto* p = static_cast<Probe*>(data);
  ++p->resize;
  p->last_w = w;
  p->last_h = h;
}

void ProbeDispose(bool /* hybrid */, void* data) {
  ++static_cast<Probe*>(data)->dispose;
}

void ProbeAcceptGesture(int32_t id, void* data) {
  auto* p = static_cast<Probe*>(data);
  ++p->accept;
  p->last_gesture_id = id;
  p->last_gesture_data = data;
}

void ProbeRenegotiate(int32_t id, void* data) {
  auto* p = static_cast<Probe*>(data);
  ++p->renegotiate;
  p->last_gesture_id = id;
  p->last_gesture_data = data;
}

void ProbeRejectGesture(int32_t id, void* data) {
  auto* p = static_cast<Probe*>(data);
  ++p->reject;
  p->last_gesture_id = id;
  p->last_gesture_data = data;
}

void ProbeSetSuspended(int32_t /* id */, uint8_t suspended, void* data) {
  auto* p = static_cast<Probe*>(data);
  ++p->suspend_calls;
  p->last_suspended = suspended;
}

constexpr platform_view_listener kListener = {
    ProbeResize,         // resize
    nullptr,             // set_direction
    nullptr,             // set_offset
    nullptr,             // on_touch
    ProbeDispose,        // dispose
    ProbeAcceptGesture,  // accept_gesture
    ProbeRejectGesture,  // reject_gesture
    ProbeSetSuspended,   // set_suspended
    ProbeRenegotiate,    // renegotiate
};

// A factory-created instance that flips a flag when destroyed, so the test can
// prove the registry owns and releases it on dispose.
//
// (kListener above now fills accept_gesture/reject_gesture; the arbitration
// test below is what those are for.)
class FakeView : public PlatformView {
 public:
  FakeView(const PlatformViewRegistry::CreateRequest& r, bool* destroyed)
      : PlatformView(r.id,
                     r.view_type,
                     r.direction,
                     r.left,
                     r.top,
                     r.width,
                     r.height),
        destroyed_(destroyed) {}
  ~FakeView() override {
    if (destroyed_ != nullptr) {
      *destroyed_ = true;
    }
  }

 private:
  bool* destroyed_;
};

// P1.1: the registry dispatches the callback table and drops it on dispose.
TEST(PlatformViewRegistry, LegacyListenerLifecycle) {
  PlatformViewRegistry registry(nullptr);
  Probe probe;

  registry.RegisterListener(3, &kListener, &probe);
  registry.Resize(3, 100.0, 200.0);
  EXPECT_EQ(probe.resize, 1);
  EXPECT_DOUBLE_EQ(probe.last_w, 100.0);
  EXPECT_DOUBLE_EQ(probe.last_h, 200.0);

  EXPECT_TRUE(registry.Dispose(3, false));
  EXPECT_EQ(probe.dispose, 1);

  // After dispose the instance is gone: further dispatch is a no-op.
  registry.Resize(3, 5.0, 5.0);
  EXPECT_EQ(probe.resize, 1);
  EXPECT_FALSE(registry.Dispose(3, false));
}

// A repeated registration for a live id no longer toggles the entry off; the
// new view wins. The old owned instance is dropped and the callback table is
// replaced in place, so the id stays live and dispatch reaches the listener.
// (The old toggle erased the entry, which CreateViaFactory then resurrected
// with a null listener -> a later Resize dereferenced it and crashed.)
// The gesture callbacks are handed the listener's context, so a host can reach
// the view a decision concerns. Before they took a bare id, which is why the
// ihs_pv host could not implement them at all.
TEST(PlatformViewRegistry, GestureArbitrationCarriesListenerContext) {
  PlatformViewRegistry registry(nullptr);
  Probe probe;
  registry.RegisterListener(7, &kListener, &probe);

  registry.AcceptGesture(7);
  EXPECT_EQ(probe.accept, 1);
  EXPECT_EQ(probe.reject, 0);
  EXPECT_EQ(probe.last_gesture_id, 7);
  EXPECT_EQ(probe.last_gesture_data, &probe);

  registry.RejectGesture(7);
  EXPECT_EQ(probe.reject, 1);
  EXPECT_EQ(probe.last_gesture_id, 7);
  EXPECT_EQ(probe.last_gesture_data, &probe);

  // An id with no listener is a no-op, not a crash.
  registry.AcceptGesture(99);
  registry.RejectGesture(99);
  EXPECT_EQ(probe.accept, 1);
  EXPECT_EQ(probe.reject, 1);

  // After dispose the listener is gone and arbitration stops reaching it.
  EXPECT_TRUE(registry.Dispose(7, false));
  registry.AcceptGesture(7);
  EXPECT_EQ(probe.accept, 1);
}

// Renegotiation is per view: the output layer notifies only the views bound to
// the output that changed, so the registry must be able to address one, and to
// report whether anyone was listening.
TEST(PlatformViewRegistry, RenegotiateAddressesOneView) {
  PlatformViewRegistry registry(nullptr);
  Probe a;
  Probe b;
  registry.RegisterListener(1, &kListener, &a);
  registry.RegisterListener(2, &kListener, &b);

  EXPECT_TRUE(registry.Renegotiate(1));
  EXPECT_EQ(a.renegotiate, 1);
  EXPECT_EQ(b.renegotiate, 0);  // the other output's view is undisturbed
  EXPECT_EQ(a.last_gesture_data, &a);

  // An id nobody holds reports that, rather than pretending it notified.
  EXPECT_FALSE(registry.Renegotiate(42));

  registry.RenegotiateAll();
  EXPECT_EQ(a.renegotiate, 2);
  EXPECT_EQ(b.renegotiate, 1);

  auto ids = registry.InstanceIds();
  std::sort(ids.begin(), ids.end());
  EXPECT_EQ(ids, (std::vector<int32_t>{1, 2}));

  // A disposed view is not notified again.
  EXPECT_TRUE(registry.Dispose(1, false));
  registry.RenegotiateAll();
  EXPECT_EQ(a.renegotiate, 2);
  EXPECT_EQ(b.renegotiate, 2);
}

TEST(PlatformViewRegistry, RepeatedRegistrationReplacesInPlace) {
  PlatformViewRegistry registry(nullptr);
  Probe probe;

  registry.RegisterListener(1, &kListener, &probe);
  registry.RegisterListener(1, &kListener,
                            &probe);  // new view wins, still live
  registry.Resize(1, 10.0, 10.0);
  EXPECT_EQ(probe.resize, 1);
}

// P1.2: no factory for a type -> caller falls back (CreateViaFactory is false).
TEST(PlatformViewRegistry, CreateFallsBackWithoutFactory) {
  PlatformViewRegistry registry(nullptr);
  PlatformViewRegistry::CreateRequest req;
  req.id = 9;
  req.view_type = "unregistered";
  EXPECT_FALSE(registry.HasFactory("unregistered"));
  EXPECT_FALSE(registry.CreateViaFactory(req));
}

// A factory that makes no view still handled the type (no fallback to the
// generated dispatch), but says so through @created, which the handler turns
// into an error for the app.
TEST(PlatformViewRegistry, RefusedFactoryReportsNotCreated) {
  PlatformViewRegistry registry(nullptr);
  registry.RegisterFactory(
      "refuses",
      [](PlatformViewRegistry&, const PlatformViewRegistry::CreateRequest&) {
        return std::unique_ptr<PlatformView>();
      });
  PlatformViewRegistry::CreateRequest req;
  req.id = 11;
  req.view_type = "refuses";
  bool created = true;
  EXPECT_TRUE(registry.CreateViaFactory(req, &created));
  EXPECT_FALSE(created);
}

// P1.2 + P1.3: a factory creates an instance the registry owns, and dispose
// destroys it.
TEST(PlatformViewRegistry, FactoryOwnedInstanceDestroyedOnDispose) {
  PlatformViewRegistry registry(nullptr);
  Probe probe;
  bool destroyed = false;

  registry.RegisterFactory("fake",
                           [&](PlatformViewRegistry& reg,
                               const PlatformViewRegistry::CreateRequest& r) {
                             reg.RegisterListener(r.id, &kListener, &probe);
                             return std::make_unique<FakeView>(r, &destroyed);
                           });
  EXPECT_TRUE(registry.HasFactory("fake"));

  PlatformViewRegistry::CreateRequest req;
  req.id = 7;
  req.view_type = "fake";
  req.width = 320.0;
  req.height = 240.0;

  bool created = false;
  EXPECT_TRUE(registry.CreateViaFactory(req, &created));
  EXPECT_TRUE(created);
  EXPECT_FALSE(destroyed);

  // The registered table still dispatches to the live instance.
  registry.Resize(7, 42.0, 24.0);
  EXPECT_EQ(probe.resize, 1);

  EXPECT_TRUE(registry.Dispose(7, false));
  EXPECT_EQ(probe.dispose, 1);
  EXPECT_TRUE(destroyed);  // registry-owned instance released on dispose
}

}  // namespace

// set_suspended follows the same per-view addressing as renegotiate: parking
// one view must not silence a second one that is still on screen.
TEST(PlatformViewRegistry, SetSuspendedAddressesOneView) {
  PlatformViewRegistry registry(nullptr);
  Probe a;
  Probe b;
  registry.RegisterListener(1, &kListener, &a);
  registry.RegisterListener(2, &kListener, &b);

  EXPECT_TRUE(registry.SetSuspended(1, true));
  EXPECT_EQ(a.suspend_calls, 1);
  EXPECT_EQ(a.last_suspended, 1);
  EXPECT_EQ(b.suspend_calls, 0) << "the other view is still visible";

  // Resuming is the same call with the flag cleared, not a separate entry --
  // a plugin that only ever saw 1 would never restart its producer.
  EXPECT_TRUE(registry.SetSuspended(1, false));
  EXPECT_EQ(a.suspend_calls, 2);
  EXPECT_EQ(a.last_suspended, 0);

  // Unknown id: nothing to notify, reported as such.
  EXPECT_FALSE(registry.SetSuspended(42, true));
}

// #979: the view a create names, from the call's "viewId".
TEST(PlatformViewsHandlerCreate, ReadsTheViewItNames) {
  EXPECT_EQ(CreateViewIdArg(flutter::EncodableValue(int32_t{2})),
            std::optional<int64_t>(2));
  EXPECT_EQ(CreateViewIdArg(flutter::EncodableValue(int64_t{1} << 40)),
            std::optional<int64_t>(int64_t{1} << 40));
}

// One that is not a view id is ignored rather than passed on.
TEST(PlatformViewsHandlerCreate, NoUsableViewIdIsNone) {
  EXPECT_FALSE(CreateViewIdArg(flutter::EncodableValue(int32_t{-1})));
  EXPECT_FALSE(CreateViewIdArg(flutter::EncodableValue("0")));
  EXPECT_FALSE(CreateViewIdArg(flutter::EncodableValue(2.0)));
}

TEST(PlatformViewRegistryViewHint, ANamedViewWins) {
  PlatformViewRegistry::CreateRequest req;
  req.view_id = 3;
  EXPECT_EQ(PlatformViewRegistry::ViewHint(req, size_t{0}), 3);
  EXPECT_EQ(PlatformViewRegistry::ViewHint(req, size_t{2}), 3);
  EXPECT_EQ(PlatformViewRegistry::ViewHint(req, std::nullopt), 3);
}

TEST(PlatformViewRegistryViewHint, TheOnlyViewWhenThereIsOne) {
  const PlatformViewRegistry::CreateRequest req;
  EXPECT_EQ(PlatformViewRegistry::ViewHint(req, size_t{0}), 0);
}

// Not 0: that is the implicit view, which may not be the one.
TEST(PlatformViewRegistryViewHint, UnknownWithSeveralViewsOrNoEngine) {
  const PlatformViewRegistry::CreateRequest req;
  EXPECT_EQ(PlatformViewRegistry::ViewHint(req, size_t{1}),
            IHS_PV_VIEW_UNKNOWN);
  EXPECT_EQ(PlatformViewRegistry::ViewHint(req, std::nullopt),
            IHS_PV_VIEW_UNKNOWN);
}

// The field went on the end, so an older factory's reads are where they were.
TEST(PlatformViewRegistryViewHint, TheFieldIsAtTheEnd) {
  EXPECT_EQ(offsetof(IhsPvCreateInfo, view_id),
            offsetof(IhsPvCreateInfo, params_size) + sizeof(size_t));
  EXPECT_EQ(sizeof(IhsPvCreateInfo),
            offsetof(IhsPvCreateInfo, view_id) + sizeof(int64_t));
}
