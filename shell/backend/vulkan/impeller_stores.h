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

// Impeller and Vulkan backing stores, for both Vulkan backends: whether the
// engine in use can render into them, and when it is done with one.

#pragma once

#include <link.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include <shell/platform/embedder/embedder.h>

namespace ihs::vulkan {

/// Whether |marker| occurs in the |size| bytes at |data|.  Its own loop, and
/// not instrumented: memmem under AddressSanitizer stops at the red zones a
/// sanitized binary has between its constants.
#if defined(__clang__) || defined(__GNUC__)
__attribute__((no_sanitize("address")))
#endif
inline bool
Holds(const char* data, const size_t size, const std::string_view marker) {
  if (marker.empty() || size < marker.size()) {
    return false;
  }
  const char first = marker.front();
  const size_t last = size - marker.size();
  for (size_t i = 0; i <= last; ++i) {
    if (data[i] != first) {
      continue;
    }
    size_t n = 1;
    while (n < marker.size() && data[i + n] == marker[n]) {
      ++n;
    }
    if (n == marker.size()) {
      return true;
    }
  }
  return false;
}

/// Whether |marker| occurs in the read-only data of the shared object (or
/// executable) that holds |address|, as it is mapped in this process.
inline bool ObjectContains(const void* address, const std::string_view marker) {
  struct Query {
    uintptr_t address;
    std::string_view marker;
    bool found;
  };
  Query query{reinterpret_cast<uintptr_t>(address), marker, false};
  if (address == nullptr || marker.empty()) {
    return false;
  }
  dl_iterate_phdr(
      [](dl_phdr_info* info, size_t /*size*/, void* data) -> int {
        auto* q = static_cast<Query*>(data);
        const auto start = [info](const ElfW(Phdr) & ph) {
          return static_cast<uintptr_t>(info->dlpi_addr + ph.p_vaddr);
        };
        bool holds = false;
        for (size_t i = 0; i < info->dlpi_phnum; ++i) {
          const ElfW(Phdr)& ph = info->dlpi_phdr[i];
          holds = holds || (ph.p_type == PT_LOAD && q->address >= start(ph) &&
                            q->address - start(ph) < ph.p_memsz);
        }
        if (!holds) {
          return 0;  // another object: go on
        }
        for (size_t i = 0; i < info->dlpi_phnum && !q->found; ++i) {
          const ElfW(Phdr)& ph = info->dlpi_phdr[i];
          // Readable and not writable: constants, and code where a linker
          // put them together.  What the file backs, not the zero fill.
          if (ph.p_type != PT_LOAD || (ph.p_flags & PF_R) == 0 ||
              (ph.p_flags & PF_W) != 0) {
            continue;
          }
          const size_t size =
              ph.p_filesz < ph.p_memsz ? ph.p_filesz : ph.p_memsz;
          q->found =
              Holds(reinterpret_cast<const char*>(start(ph)), size, q->marker);
        }
        return 1;  // the object was found: stop
      },
      &query);
  return query.found;
}

/// A message of the code that wraps an embedder's Vulkan image as an Impeller
/// render target (flutter/flutter#193003, first in 3.52.0-0.1.pre).  Engines
/// before it log "Unimplemented" there and draw nothing.
///
/// Put together when asked for, the space read through a volatile so that no
/// compiler joins the halves: a binary that includes this header must not
/// hold the message itself, or an engine linked into it would always pass.
inline std::string ImpellerStoreMarker() {
  static const volatile char space = ' ';
  std::string marker = "Could not wrap embedder";
  marker += space;
  marker += "supplied Vulkan image";
  return marker;
}

/// Whether the engine that holds |engine_address| (one of its functions) can
/// render Impeller into a Vulkan backing store.
///
/// The embedder API has no version and no way to ask, and the compositor
/// cannot be taken back once the engine runs.  So this looks for the message
/// above in the engine's own constants: present in every build that has the
/// code, release builds too.  An engine that rewords it reads as unable, which
/// costs platform-view layers under Impeller, not the picture; the backends'
/// options still force either answer.
inline bool EngineRendersImpellerIntoStores(const void* engine_address) {
  return ObjectContains(engine_address, ImpellerStoreMarker());
}

/// Tracks backing stores the engine may still be rendering into.
///
/// Under Impeller the engine collects a store as soon as it has submitted the
/// frame, with the GPU still at work on it, and calls the store's destruction
/// callback when that work is done, from a thread of its own.  The image may
/// be reused or freed only then (flutter_embedder.h,
/// FlutterVulkanBackingStore). Under Skia the engine waits itself, and this is
/// not needed.
class StoreDestructionGate {
 public:
  /// Marks |key| as handed to the engine and makes |out|'s destruction callback
  /// clear it again.  |out|'s own user_data is taken for that.
  void Arm(const void* key, FlutterVulkanBackingStore& out) {
    {
      std::lock_guard lock(state_->mutex);
      ++state_->pending[key];
    }
    out.user_data = new Baton{state_, key};
    out.destruction_callback = [](void* user_data) {
      const std::unique_ptr<Baton> baton(static_cast<Baton*>(user_data));
      std::lock_guard lock(baton->state->mutex);
      const auto it = baton->state->pending.find(baton->key);
      if (it != baton->state->pending.end() && --it->second == 0) {
        baton->state->pending.erase(it);
      }
    };
  }

  /// Whether the engine has yet to say it is done with |key|.
  [[nodiscard]] bool Pending(const void* key) const {
    std::lock_guard lock(state_->mutex);
    return state_->pending.find(key) != state_->pending.end();
  }

 private:
  struct State {
    std::mutex mutex;
    std::unordered_map<const void*, uint32_t> pending;
  };
  struct Baton {
    std::shared_ptr<State> state;  // outlives the gate: the engine calls late
    const void* key;
  };
  std::shared_ptr<State> state_{std::make_shared<State>()};
};

}  // namespace ihs::vulkan
