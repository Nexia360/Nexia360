/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_APU_AUDIO_METER_H_
#define XENIA_APU_AUDIO_METER_H_

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>

#include "xenia/apu/audio_driver.h"
#include "xenia/base/byte_order.h"
#include "xenia/base/logging.h"
#include "xenia/base/stall_meter.h"

namespace xe {
namespace apu {
namespace audio_meter {

inline std::atomic<uint32_t> host_played{0};
inline std::atomic<uint32_t> host_empty{0};
inline std::atomic<uint32_t> pumps_skipped{0};

inline char LevelCharacter(float peak) {
  if (peak < 0.0001f) {
    return '_';
  }
  const int level = int(std::lround(9.0f + std::log2(std::min(peak, 1.0f))));
  return char('0' + std::clamp(level, 0, 9));
}

inline void OnFrameSubmitted(const float* samples) {
  constexpr uint32_t kFramesPerCharacter = 4;
  constexpr uint32_t kCharactersPerLine = 47;
  static std::string levels;
  static float peak = 0.0f;
  static uint32_t frames = 0;
  static uint64_t line_start = 0;
  if (!line_start) {
    line_start = stall_meter::NowMicros();
  }
  for (uint32_t i = 0; i < AudioDriver::kFrameSamplesMax; ++i) {
    const float sample = std::abs(xe::load_and_swap<float>(samples + i));
    if (sample > peak) {
      peak = sample;
    }
  }
  if (++frames < kFramesPerCharacter) {
    return;
  }
  frames = 0;
  levels += LevelCharacter(peak);
  peak = 0.0f;
  if (levels.size() < kCharactersPerLine) {
    return;
  }
  const uint64_t now = stall_meter::NowMicros();
  XELOGI(
      "[audio] {:.1f} s, {:.0f} ms | {} | host played {} empty {} | pumps "
      "skipped {}",
      now / 1000000.0, (now - line_start) / 1000.0, levels,
      host_played.exchange(0), host_empty.exchange(0),
      pumps_skipped.exchange(0));
  levels.clear();
  line_start = now;
}

}  // namespace audio_meter
}  // namespace apu
}  // namespace xe

#endif  // XENIA_APU_AUDIO_METER_H_
