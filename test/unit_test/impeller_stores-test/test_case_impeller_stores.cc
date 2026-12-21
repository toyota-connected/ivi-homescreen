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

#include "backend/vulkan/impeller_stores.h"

#include <cstdio>
#include <memory>
#include <string>
#include <thread>

#include <gtest/gtest.h>

namespace {

using ihs::vulkan::EngineRendersImpellerIntoStores;
using ihs::vulkan::ObjectContains;
using ihs::vulkan::StoreDestructionGate;

// Something of this executable's own to take an address from.
void Here() {}

const void* InThisBinary() {
  return reinterpret_cast<const void*>(&Here);
}

// A string that is in this binary only in two halves.
std::string Absent() {
  std::string text = "ihs-impeller-stores ";
  text += "not-in-one-piece 5d1c";
  return text;
}

TEST(ObjectContains, FindsAConstantOfTheSameBinary) {
  // The literal is in this executable's constants by being written here.
  EXPECT_TRUE(
      ObjectContains(InThisBinary(), "ihs-impeller-stores marker 7f3a"));
}

TEST(ObjectContains, DoesNotFindWhatIsNotThere) {
  EXPECT_FALSE(ObjectContains(InThisBinary(), Absent()));
}

// Another object of this process: the C library, or a sanitizer's runtime
// standing in front of it.  Neither holds this test's literal.
const void* InAnotherObject() {
  return reinterpret_cast<const void*>(&std::fopen);
}

TEST(ObjectContains, LooksOnlyInTheObjectOfTheAddress) {
  EXPECT_FALSE(
      ObjectContains(InAnotherObject(), "ihs-impeller-stores marker 7f3a"));
}

TEST(ObjectContains, NothingForNoAddressOrNoMarker) {
  EXPECT_FALSE(ObjectContains(nullptr, "anything"));
  EXPECT_FALSE(ObjectContains(InThisBinary(), ""));
  int on_the_stack = 0;
  EXPECT_FALSE(
      ObjectContains(&on_the_stack, "ihs-impeller-stores marker 7f3a"));
}

// The engine's message, as a constant of this binary: what an engine with
// the code holds.
[[maybe_unused]] const char* const kAsAnEngineHoldsIt =
    "Could not wrap embedder supplied Vulkan image.";

TEST(EngineRendersImpellerIntoStores, TrueForABinaryThatHoldsTheMessage) {
  ASSERT_NE(kAsAnEngineHoldsIt, nullptr);
  EXPECT_TRUE(EngineRendersImpellerIntoStores(InThisBinary()));
}

// The header alone must not put the message into a binary: another object
// stands in for an engine without it, and the header's own pieces are apart.
TEST(EngineRendersImpellerIntoStores, FalseWithoutIt) {
  EXPECT_FALSE(EngineRendersImpellerIntoStores(InAnotherObject()));
  EXPECT_EQ(ihs::vulkan::ImpellerStoreMarker(),
            "Could not wrap embedder supplied Vulkan image");
}

TEST(StoreDestructionGate, PendingUntilTheEngineDestroysTheStore) {
  StoreDestructionGate gate;
  const int store = 0;
  FlutterVulkanBackingStore out{};
  EXPECT_FALSE(gate.Pending(&store));
  gate.Arm(&store, out);
  EXPECT_TRUE(gate.Pending(&store));
  ASSERT_NE(out.destruction_callback, nullptr);
  out.destruction_callback(out.user_data);
  EXPECT_FALSE(gate.Pending(&store));
}

TEST(StoreDestructionGate, CountsEachHandover) {
  StoreDestructionGate gate;
  const int store = 0;
  const int other = 0;
  FlutterVulkanBackingStore first{};
  FlutterVulkanBackingStore second{};
  gate.Arm(&store, first);
  gate.Arm(&store, second);
  EXPECT_FALSE(gate.Pending(&other));
  first.destruction_callback(first.user_data);
  EXPECT_TRUE(gate.Pending(&store));
  second.destruction_callback(second.user_data);
  EXPECT_FALSE(gate.Pending(&store));
}

// The engine calls from a thread of its own, and may call after the backend
// has gone.
TEST(StoreDestructionGate, TakesALateCallFromAnotherThread) {
  const int store = 0;
  FlutterVulkanBackingStore out{};
  auto gate = std::make_unique<StoreDestructionGate>();
  gate->Arm(&store, out);
  EXPECT_TRUE(gate->Pending(&store));
  gate.reset();
  std::thread engine([&out] { out.destruction_callback(out.user_data); });
  engine.join();
}

}  // namespace
