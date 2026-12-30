/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_BASE_STALL_METER_H_
#define XENIA_BASE_STALL_METER_H_

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

#include "third_party/fmt/include/fmt/format.h"

#include "xenia/base/logging.h"

namespace xe {
namespace stall_meter {

enum Kind : uint32_t {
  kTranslate,
  kTranslateWait,
  kSweep,
  kDropJump,
  kDropCall,
  kDropOther,
  kFault,
  kShader,
  kPipeline,
  kFileRead,
  kGpuWaitPacket,
  kGpuNoCommands,
  kGpuAwaitHost,
  kGpuSwap,
  kGpuInterrupt,
  kTextureCreate,
  kTextureDestroy,
  kTextureLoad,
  kQueryWait,
  kKindCount,
};

inline constexpr std::array<const char*, kKindCount> kNames = {
    "translated",
    "waited for translation",
    "swept",
    "dropped by jumps",
    "dropped by calls",
    "dropped otherwise",
    "access faults",
    "shaders",
    "pipelines",
    "file reads",
    "gpu wait packets",
    "gpu out of commands",
    "gpu awaiting host",
    "gpu swaps",
    "gpu interrupts",
    "textures created",
    "textures destroyed",
    "texture loads",
    "occlusion query waits",
};

struct Total {
  std::atomic<uint64_t> count{0};
  std::atomic<uint64_t> micros{0};
  std::atomic<uint64_t> longest{0};
};

inline std::array<Total, kKindCount> totals;
inline std::array<Total, kKindCount> lifetime;

inline uint64_t NowMicros() {
  return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

inline void Add(Kind kind, uint64_t micros = 0) {
  Total& total = totals[kind];
  total.count.fetch_add(1, std::memory_order_relaxed);
  total.micros.fetch_add(micros, std::memory_order_relaxed);
  lifetime[kind].count.fetch_add(1, std::memory_order_relaxed);
  lifetime[kind].micros.fetch_add(micros, std::memory_order_relaxed);
  uint64_t longest = total.longest.load(std::memory_order_relaxed);
  while (micros > longest && !total.longest.compare_exchange_weak(
                                 longest, micros, std::memory_order_relaxed)) {
  }
}

class Timer {
 public:
  explicit Timer(Kind kind) : kind_(kind), start_(NowMicros()) {}
  ~Timer() { Add(kind_, NowMicros() - start_); }

  Timer(const Timer&) = delete;
  Timer& operator=(const Timer&) = delete;

 private:
  Kind kind_;
  uint64_t start_;
};

inline std::string TakeSecond(uint64_t* out_elapsed, uint32_t* out_frames) {
  constexpr uint64_t kSecondMicros = 1000000;
  static std::array<std::array<uint64_t, 2>, kKindCount> before{};
  static uint64_t start = 0;
  static uint32_t frames = 0;
  const uint64_t now = NowMicros();
  ++frames;
  *out_elapsed = now - start;
  if (*out_elapsed < kSecondMicros) {
    return {};
  }
  std::string spent;
  for (uint32_t i = 0; i < kKindCount; ++i) {
    const uint64_t count = lifetime[i].count.load();
    const uint64_t micros = lifetime[i].micros.load();
    if (count != before[i][0]) {
      spent +=
          fmt::format(" | {} {}: {:.1f} ms", kNames[i], count - before[i][0],
                      (micros - before[i][1]) / 1000.0);
    }
    before[i] = {count, micros};
  }
  *out_frames = frames;
  const bool first = !start;
  start = now;
  frames = 0;
  return first ? std::string() : spent + " ";
}

inline void OnFrame() {
  constexpr uint64_t kStallMicros = 50000;
  static std::atomic<uint64_t> last_frame{0};
  const uint64_t now = NowMicros();
  const uint64_t last = last_frame.exchange(now);
  std::string spent;
  for (uint32_t i = 0; i < kKindCount; ++i) {
    const uint64_t count = totals[i].count.exchange(0);
    const uint64_t micros = totals[i].micros.exchange(0);
    const uint64_t longest = totals[i].longest.exchange(0);
    if (count) {
      spent += fmt::format(" | {} {}: {:.1f} ms, longest {:.1f}", kNames[i],
                           count, micros / 1000.0, longest / 1000.0);
    }
  }
  if (last && now - last >= kStallMicros) {
    XELOGD("[stall] {:.0f} ms at {:.1f} s{}", (now - last) / 1000.0,
           now / 1000000.0, spent);
  }
}

}  // namespace stall_meter
}  // namespace xe

#endif  // XENIA_BASE_STALL_METER_H_
