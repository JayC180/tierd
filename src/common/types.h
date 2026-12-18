// Shared basic types. See docs/architecture.md section 3.
#pragma once

#include <cstddef>
#include <cstdint>

namespace tierd {

constexpr uint64_t kPageShift = 12;
constexpr uint64_t kPageSize = uint64_t(1) << kPageShift;

using PageIdx = uint32_t;  // index into the dense PageTable
constexpr PageIdx kNoPage = 0xFFFFFFFFu;

enum class Tier : uint8_t { Fast = 0, Slow = 1, Unknown = 2 };

enum class AccessKind : uint8_t { Load = 0, Store = 1, IdleBit = 2 };

// One observation of a page being accessed. `weight` is the load latency in
// cycles for PEBS loads, otherwise a neutral value chosen by the source.
struct AccessEvent {
  uint64_t t_ns;  // ns since daemon start (live) or since trace start (replay)
  uint64_t vaddr;
  uint32_t weight;
  AccessKind kind;
};

}  // namespace tierd
