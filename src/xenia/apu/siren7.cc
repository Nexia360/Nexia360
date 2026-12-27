/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/apu/siren7.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

#include "xenia/apu/siren7_tables.h"

namespace xe {
namespace apu {

namespace {

constexpr int kSamples = static_cast<int>(kSiren7FrameSamples);
constexpr int kFrameBits = static_cast<int>(kSiren7FrameBytes) * 8;
constexpr int kRegions = 14;
constexpr int kRegionSize = 20;
constexpr int kRateBits = 2;
constexpr int kRateCode = 1;
constexpr int kChecksumBits = 4;
constexpr int kPayloadBits = kFrameBits - kChecksumBits;
constexpr int kControls = 16;
constexpr int kPowerOffset = 2;
constexpr double kPi = 3.14159265358979323846;

constexpr int kIndexBits[8] = {4, 4, 3, 3, 2, 2, 1, 0};
constexpr int kDimension[8] = {2, 2, 2, 4, 4, 5, 5, 1};
constexpr int kVectors[8] = {10, 10, 10, 5, 5, 4, 4, 20};
constexpr int kExpectedBits[8] = {52, 47, 43, 37, 29, 22, 16, 0};
constexpr int kMaxBin[7] = {13, 9, 6, 4, 3, 2, 1};
constexpr float kStep[7] = {0.35355339f, 0.5f, 0.70710678f, 1.0f,
                            1.4142136f,  2.0f, 2.8284271f};
constexpr float kRounding[7] = {0.30f, 0.33f, 0.36f, 0.39f, 0.42f, 0.45f, 0.5f};

struct VectorTree {
  const uint16_t* nodes;
  int size;
};
constexpr VectorTree kVectorTrees[7] = {
    {siren7::kVectorTree0, 360}, {siren7::kVectorTree1, 188},
    {siren7::kVectorTree2, 96},  {siren7::kVectorTree3, 1040},
    {siren7::kVectorTree4, 416}, {siren7::kVectorTree5, 384},
    {siren7::kVectorTree6, 62}};

struct Code {
  uint32_t bits = 0;
  uint8_t length = 0;
};

struct Tables {
  float window[kSamples * 2];
  float cosine[kSamples][kSamples];
  float deviation[64];
  Code envelope[kRegions - 1][24];
  std::vector<Code> vectors[7];

  Tables() {
    for (int i = 0; i < kSamples * 2; ++i) {
      window[i] =
          static_cast<float>(std::sin((i + 0.5) * kPi / (kSamples * 2)));
    }
    for (int k = 0; k < kSamples; ++k) {
      for (int n = 0; n < kSamples; ++n) {
        cosine[k][n] = static_cast<float>(
            std::cos(kPi / kSamples * (n + 0.5) * (k + 0.5)));
      }
    }
    for (int i = 0; i < 64; ++i) {
      deviation[i] = static_cast<float>(std::pow(2.0, (i - 24) * 0.5));
    }
    for (int region = 0; region < kRegions - 1; ++region) {
      WalkEnvelope(region, 0, 0, 0);
    }
    for (int category = 0; category < 7; ++category) {
      vectors[category].resize(
          size_t(1) << (kIndexBits[category] * kDimension[category]));
      WalkVectors(category, 0, 0, 0);
    }
  }

  void WalkEnvelope(int region, int node, uint32_t bits, uint8_t length) {
    for (uint32_t bit = 0; bit < 2; ++bit) {
      const int next = siren7::kEnvelopeTree[region][node][bit];
      const uint32_t code = bits << 1 | bit;
      if (next > 0) {
        WalkEnvelope(region, next, code, length + 1);
      } else if (next > -24) {
        envelope[region][-next] = {code, static_cast<uint8_t>(length + 1)};
      }
    }
  }

  void WalkVectors(int category, int node, uint32_t bits, uint8_t length) {
    for (uint32_t bit = 0; bit < 2; ++bit) {
      const int at = node + static_cast<int>(bit);
      if (at >= kVectorTrees[category].size || length >= 31) {
        continue;
      }
      const int next = kVectorTrees[category].nodes[at];
      const uint32_t code = bits << 1 | bit;
      if (next & 1) {
        const size_t index = static_cast<size_t>(next >> 1);
        if (index < vectors[category].size()) {
          vectors[category][index] = {code, static_cast<uint8_t>(length + 1)};
        }
      } else if (next > at) {
        WalkVectors(category, next, code, length + 1);
      }
    }
  }
};

const Tables& GetTables() {
  static const std::unique_ptr<const Tables> tables =
      std::make_unique<const Tables>();
  return *tables;
}

class BitWriter {
 public:
  BitWriter(uint8_t* data, int limit) : data_(data), limit_(limit) {}

  void Put(uint32_t bits, int length) {
    for (int i = length - 1; i >= 0 && position_ < limit_; --i, ++position_) {
      if (bits >> i & 1) {
        data_[position_ >> 3] |= static_cast<uint8_t>(0x80 >> (position_ & 7));
      }
    }
  }
  int position() const { return position_; }

 private:
  uint8_t* data_;
  int limit_;
  int position_ = 0;
};

class BitReader {
 public:
  BitReader(const uint8_t* data, int limit) : data_(data), limit_(limit) {}

  int left() const { return limit_ - position_; }
  uint32_t Bit() {
    if (position_ >= limit_) {
      return 0;
    }
    const uint32_t bit = data_[position_ >> 3] >> (7 - (position_ & 7)) & 1;
    ++position_;
    return bit;
  }
  uint32_t Get(int length) {
    uint32_t value = 0;
    while (length--) {
      value = value << 1 | Bit();
    }
    return value;
  }

 private:
  const uint8_t* data_;
  int limit_;
  int position_ = 0;
};

uint8_t Checksum(const uint8_t* frame) {
  constexpr uint16_t kMasks[4] = {0x7F80, 0x7878, 0x6666, 0x5555};
  constexpr int kWords = kFrameBits / 16;
  uint32_t sum = 0;
  for (int i = 0; i < kWords; ++i) {
    uint32_t word = uint32_t(frame[i * 2]) << 8 | frame[i * 2 + 1];
    if (i == kWords - 1) {
      word &= ~uint32_t(0xF);
    }
    sum ^= word << (i % 15);
  }
  sum = (sum >> 15) ^ (sum & 0x7FFF);
  uint8_t checksum = 0;
  for (const uint16_t mask : kMasks) {
    uint32_t parity = mask & sum;
    for (int shift = 8; shift; shift >>= 1) {
      parity ^= parity >> shift;
    }
    checksum = static_cast<uint8_t>(checksum << 1 | (parity & 1));
  }
  return checksum;
}

int CategoryFor(int offset, int power) {
  return std::clamp((offset - power) >> 1, 0, 7);
}

bool Categorize(int available, const int* power, int* categories,
                int* balance) {
  int offset = -32;
  for (int delta = 32; delta > 0; delta /= 2) {
    int bits = 0;
    for (int region = 0; region < kRegions; ++region) {
      bits += kExpectedBits[CategoryFor(delta + offset, power[region])];
    }
    if (bits >= available - 32) {
      offset += delta;
    }
  }

  int most[kRegions];
  int least[kRegions];
  int expected = 0;
  for (int region = 0; region < kRegions; ++region) {
    most[region] = least[region] = CategoryFor(offset, power[region]);
    expected += kExpectedBits[most[region]];
  }

  int lower = expected;
  int upper = expected;
  int order[kControls * 2] = {};
  int* first = order + kControls;
  int* last = order + kControls;
  for (int i = 0; i < kControls - 1; ++i) {
    int chosen = -1;
    if (lower + upper > available * 2) {
      int best = -99;
      for (int region = kRegions - 1; region >= 0; --region) {
        const int value = offset - power[region] - 2 * least[region];
        if (least[region] < 7 && value > best) {
          best = value;
          chosen = region;
        }
      }
      if (chosen < 0) {
        return false;
      }
      *last++ = chosen;
      lower += kExpectedBits[least[chosen] + 1] - kExpectedBits[least[chosen]];
      ++least[chosen];
    } else {
      int best = 99;
      for (int region = 0; region < kRegions; ++region) {
        const int value = offset - power[region] - 2 * most[region];
        if (most[region] > 0 && value < best) {
          best = value;
          chosen = region;
        }
      }
      if (chosen < 0) {
        return false;
      }
      *--first = chosen;
      upper += kExpectedBits[most[chosen] - 1] - kExpectedBits[most[chosen]];
      --most[chosen];
    }
  }
  std::copy(most, most + kRegions, categories);
  std::copy(first, first + kControls - 1, balance);
  return true;
}

void Transform(const float* input, float* output) {
  const Tables& tables = GetTables();
  for (int k = 0; k < kSamples; ++k) {
    const float* row = tables.cosine[k];
    float sum = 0.0f;
    for (int n = 0; n < kSamples; ++n) {
      sum += input[n] * row[n];
    }
    output[k] = sum;
  }
}

struct RegionCodes {
  Code codes[10];
  uint32_t signs[10];
  int sign_counts[10];
  int bits = 0;
};

RegionCodes QuantizeRegion(const float* coefficients, float deviation,
                           int category) {
  const Tables& tables = GetTables();
  RegionCodes result = {};
  if (category >= 7) {
    return result;
  }
  const float scale = 1.0f / (deviation * kStep[category]);
  for (int vector = 0; vector < kVectors[category]; ++vector) {
    const int dimension = kDimension[category];
    int bins[5] = {};
    for (int i = 0; i < dimension; ++i) {
      bins[i] = std::min(static_cast<int>(std::fabs(coefficients[i]) * scale +
                                          kRounding[category]),
                         kMaxBin[category]);
    }
    for (;;) {
      uint32_t index = 0;
      for (int i = 0; i < dimension; ++i) {
        index |= static_cast<uint32_t>(bins[i]) << (i * kIndexBits[category]);
      }
      result.codes[vector] = tables.vectors[category][index];
      if (result.codes[vector].length || !index) {
        break;
      }
      --*std::max_element(bins, bins + dimension);
    }
    for (int i = 0; i < dimension; ++i) {
      if (bins[i]) {
        result.signs[vector] =
            result.signs[vector] << 1 | (coefficients[i] > 0.0f ? 1u : 0u);
        ++result.sign_counts[vector];
      }
    }
    coefficients += dimension;
    result.bits += result.codes[vector].length + result.sign_counts[vector];
  }
  return result;
}

}  // namespace

void Siren7Encoder::Encode(const int16_t* pcm, uint8_t* frame) {
  const Tables& tables = GetTables();
  constexpr int kHalf = kSamples / 2;

  float current[kSamples];
  for (int i = 0; i < kSamples; ++i) {
    current[i] = static_cast<float>(pcm[i]);
  }
  float folded[kSamples];
  for (int i = 0; i < kHalf; ++i) {
    folded[i] =
        -current[kHalf - 1 - i] * tables.window[kSamples + kHalf - 1 - i] -
        current[kHalf + i] * tables.window[kSamples + kHalf + i];
    folded[kHalf + i] =
        history_[i] * tables.window[i] -
        history_[kSamples - 1 - i] * tables.window[kSamples - 1 - i];
  }
  std::copy(current, current + kSamples, history_.begin());

  float coefficients[kSamples];
  Transform(folded, coefficients);
  constexpr float kEncodeScale = -22.0f / kSamples;
  for (int k = 0; k < kSamples; ++k) {
    coefficients[k] *= k & 1 ? kEncodeScale : -kEncodeScale;
  }

  int power[kRegions];
  for (int region = 0; region < kRegions; ++region) {
    float energy = 0.0f;
    for (int i = 0; i < kRegionSize; ++i) {
      const float value = coefficients[region * kRegionSize + i];
      energy += value * value;
    }
    energy /= kRegionSize;
    power[region] =
        energy > 1e-7f
            ? std::clamp(static_cast<int>(std::lround(std::log2(energy))), -24,
                         33)
            : -24;
  }
  for (int region = kRegions - 2; region >= 0; --region) {
    power[region] = std::max(power[region], power[region + 1] - 11);
  }
  power[0] = std::clamp(power[0], kPowerOffset, 31 + kPowerOffset);
  for (int region = 1; region < kRegions; ++region) {
    power[region] = std::clamp(power[region], power[region - 1] - 12,
                               std::min(power[region - 1] + 11, 33));
  }

  std::memset(frame, 0, kSiren7FrameBytes);
  BitWriter writer(frame, kPayloadBits);
  writer.Put(kRateCode, kRateBits);
  writer.Put(static_cast<uint32_t>(power[0] - kPowerOffset), 5);
  for (int region = 1; region < kRegions; ++region) {
    const Code& code =
        tables.envelope[region - 1][power[region] - power[region - 1] + 12];
    writer.Put(code.bits, code.length);
  }

  const int available = kPayloadBits - writer.position() - 4;
  int categories[kRegions];
  int balance[kControls - 1];
  if (!Categorize(available, power, categories, balance)) {
    std::fill(categories, categories + kRegions, 7);
    std::fill(balance, balance + kControls - 1, 0);
  }

  RegionCodes regions[kRegions];
  int used = 0;
  for (int region = 0; region < kRegions; ++region) {
    regions[region] = QuantizeRegion(coefficients + region * kRegionSize,
                                     tables.deviation[power[region] + 24],
                                     categories[region]);
    used += regions[region].bits;
  }
  int control = 0;
  while (used > available && control < kControls - 1) {
    const int region = balance[control++];
    used -= regions[region].bits;
    categories[region] = std::min(categories[region] + 1, 7);
    regions[region] = QuantizeRegion(coefficients + region * kRegionSize,
                                     tables.deviation[power[region] + 24],
                                     categories[region]);
    used += regions[region].bits;
  }

  writer.Put(static_cast<uint32_t>(control), 4);
  for (int region = 0; region < kRegions; ++region) {
    if (categories[region] >= 7) {
      continue;
    }
    for (int vector = 0; vector < kVectors[categories[region]]; ++vector) {
      writer.Put(regions[region].codes[vector].bits,
                 regions[region].codes[vector].length);
      writer.Put(regions[region].signs[vector],
                 regions[region].sign_counts[vector]);
    }
  }
  while (writer.position() < kPayloadBits) {
    writer.Put(1, 1);
  }
  frame[kSiren7FrameBytes - 1] |= Checksum(frame);
}

void Siren7Decoder::Reset() {
  overlap_.fill(0.0f);
  backup_.fill(0.0f);
  std::fill(noise_, noise_ + 4, 1u);
}

uint32_t Siren7Decoder::Noise() {
  uint32_t value = noise_[0] + noise_[3];
  if (value & 0x8000) {
    ++value;
  }
  noise_[0] = noise_[1];
  noise_[1] = noise_[2];
  noise_[2] = noise_[3];
  noise_[3] = value;
  return value;
}

bool Siren7Decoder::Decode(const uint8_t* frame, int16_t* pcm) {
  const Tables& tables = GetTables();
  constexpr int kHalf = kSamples / 2;

  bool valid = (frame[kSiren7FrameBytes - 1] & 0xF) == Checksum(frame);
  BitReader reader(frame, kPayloadBits);
  valid &= reader.Get(kRateBits) == kRateCode;

  int power[kRegions];
  power[0] = static_cast<int>(reader.Get(5)) + kPowerOffset;
  for (int region = 1; region < kRegions; ++region) {
    int node = 0;
    do {
      node = siren7::kEnvelopeTree[region - 1][node][reader.Bit()];
    } while (node > 0 && reader.left() > 0);
    power[region] = std::clamp(power[region - 1] - node - 12, -24, 39);
  }
  const int control = static_cast<int>(reader.Get(4));

  int categories[kRegions];
  int balance[kControls - 1];
  float coefficients[kSamples] = {};
  valid = valid && Categorize(reader.left(), power, categories, balance);
  if (valid) {
    for (int i = 0; i < control; ++i) {
      categories[balance[i]] = std::min(categories[balance[i]] + 1, 7);
    }
  }

  bool ended = false;
  for (int region = 0; valid && region < kRegions; ++region) {
    int category = ended ? 7 : categories[region];
    const float deviation = tables.deviation[power[region] + 24];
    float* values = coefficients + region * kRegionSize;
    int filled = 0;
    if (category < 7) {
      const VectorTree& tree = kVectorTrees[category];
      float* value = values;
      for (int vector = 0; !ended && vector < kVectors[category]; ++vector) {
        int node = 0;
        while (!(node & 1)) {
          const int at = node + static_cast<int>(reader.left() > 0);
          if (reader.left() <= 0 || at >= tree.size) {
            ended = true;
            break;
          }
          node = tree.nodes[node + static_cast<int>(reader.Bit())];
        }
        node >>= 1;
        for (int i = 0; !ended && i < kDimension[category]; ++i, ++value) {
          const float centroid =
              siren7::kCentroid[category]
                               [node & ((1 << kIndexBits[category]) - 1)];
          node >>= kIndexBits[category];
          if (centroid != 0.0f) {
            if (reader.left() <= 0) {
              ended = true;
              break;
            }
            *value =
                reader.Bit() ? centroid * deviation : -centroid * deviation;
            filled += category == 5 && centroid > 2.0f ? 4 : 1;
          }
        }
      }
      if (ended) {
        category = 7;
        std::fill(values, values + kRegionSize, 0.0f);
      }
    }
    if (category < 5) {
      continue;
    }
    const float level =
        deviation * (category == 5   ? siren7::kNoise5[std::min(filled, 20)]
                     : category == 6 ? siren7::kNoise6[std::min(filled, 20)]
                                     : 0.70711f);
    uint32_t odd = Noise();
    uint32_t even = Noise();
    for (int i = 0; i < kRegionSize; i += 2, odd >>= 1, even >>= 1) {
      if (values[i] == 0.0f) {
        values[i] = odd & 1 ? level : -level;
      }
      if (values[i + 1] == 0.0f) {
        values[i + 1] = even & 1 ? level : -level;
      }
    }
  }

  while (valid && reader.left() > 0) {
    valid = reader.Bit() != 0;
  }
  if (valid) {
    std::copy(coefficients, coefficients + kSamples, backup_.begin());
  } else {
    std::copy(backup_.begin(), backup_.end(), coefficients);
    backup_.fill(0.0f);
  }

  for (int k = 0; k < kSamples; k += 2) {
    coefficients[k] = -coefficients[k];
  }
  float folded[kSamples];
  Transform(coefficients, folded);

  constexpr float kDecodeScale = -2.0f / 22.0f;
  for (int i = 0; i < kSamples; ++i) {
    const float rising =
        i < kHalf ? folded[kHalf + i] : -folded[kSamples + kHalf - 1 - i];
    const float falling =
        i < kHalf ? -folded[kHalf - 1 - i] : -folded[i - kHalf];
    const float sample =
        (overlap_[i] + rising * tables.window[i]) * kDecodeScale;
    overlap_[i] = falling * tables.window[kSamples + i];
    pcm[i] = static_cast<int16_t>(std::clamp(sample, -32768.0f, 32767.0f));
  }
  return valid;
}

}  // namespace apu
}  // namespace xe
