/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_APU_SIREN7_H_
#define XENIA_APU_SIREN7_H_

#include <array>
#include <cstddef>
#include <cstdint>

namespace xe {
namespace apu {

inline constexpr size_t kSiren7FrameSamples = 320;
inline constexpr size_t kSiren7FrameBytes = 40;

class Siren7Encoder {
 public:
  void Encode(const int16_t* pcm, uint8_t* frame);
  void Reset() { history_.fill(0.0f); }

 private:
  std::array<float, kSiren7FrameSamples> history_ = {};
};

class Siren7Decoder {
 public:
  bool Decode(const uint8_t* frame, int16_t* pcm);
  void Reset();

 private:
  uint32_t Noise();

  std::array<float, kSiren7FrameSamples> overlap_ = {};
  std::array<float, kSiren7FrameSamples> backup_ = {};
  uint32_t noise_[4] = {1, 1, 1, 1};
};

}  // namespace apu
}  // namespace xe

#endif  // XENIA_APU_SIREN7_H_
