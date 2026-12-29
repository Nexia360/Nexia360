#ifndef XENIA_XBE_INFO_H_
#define XENIA_XBE_INFO_H_

#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace xe {

struct XbeInfo {
  uint32_t title_id = 0;
  uint32_t version = 0;
  std::u16string title_name;
  uint32_t image_width = 0;
  uint32_t image_height = 0;
  std::vector<uint8_t> image_rgba;
};

using XbeReader = std::function<bool(size_t offset, std::span<uint8_t> buffer)>;

namespace xbe {

inline uint32_t Load32(std::span<const uint8_t> data, size_t offset) {
  return uint32_t(data[offset]) | uint32_t(data[offset + 1]) << 8 |
         uint32_t(data[offset + 2]) << 16 | uint32_t(data[offset + 3]) << 24;
}

inline uint16_t Load16(std::span<const uint8_t> data, size_t offset) {
  return uint16_t(data[offset] | data[offset + 1] << 8);
}

inline size_t MortonOffset(uint32_t x, uint32_t y, uint32_t width,
                           uint32_t height) {
  size_t offset = 0;
  uint32_t shift = 0;
  for (uint32_t bit = 1; bit < width || bit < height; bit <<= 1) {
    if (bit < width) {
      offset |= size_t((x & bit) != 0) << shift++;
    }
    if (bit < height) {
      offset |= size_t((y & bit) != 0) << shift++;
    }
  }
  return offset;
}

inline void DecodeColors(std::span<const uint8_t> block, bool punch_through,
                         uint8_t* out, size_t pitch) {
  uint32_t palette[4][4] = {};
  const uint16_t ends[2] = {Load16(block, 0), Load16(block, 2)};
  for (int i = 0; i < 2; ++i) {
    const uint32_t r = ends[i] >> 11;
    const uint32_t g = (ends[i] >> 5) & 0x3F;
    const uint32_t b = ends[i] & 0x1F;
    palette[i][0] = r << 3 | r >> 2;
    palette[i][1] = g << 2 | g >> 4;
    palette[i][2] = b << 3 | b >> 2;
    palette[i][3] = 255;
  }
  const bool four_colors = !punch_through || ends[0] > ends[1];
  for (int c = 0; c < 3; ++c) {
    const uint32_t a = palette[0][c];
    const uint32_t b = palette[1][c];
    palette[2][c] = four_colors ? (2 * a + b) / 3 : (a + b) / 2;
    palette[3][c] = four_colors ? (a + 2 * b) / 3 : 0;
  }
  palette[2][3] = 255;
  palette[3][3] = four_colors ? 255 : 0;
  const uint32_t indices = Load32(block, 4);
  for (uint32_t i = 0; i < 16; ++i) {
    const auto& color = palette[(indices >> (i * 2)) & 3];
    uint8_t* texel = out + (i / 4) * pitch + (i % 4) * 4;
    for (int c = 0; c < 4; ++c) {
      texel[c] = uint8_t(color[c]);
    }
  }
}

inline void DecodeAlpha(std::span<const uint8_t> block, bool interpolated,
                        uint8_t* out, size_t pitch) {
  uint64_t bits = 0;
  for (size_t i = interpolated ? 2 : 0; i < 8; ++i) {
    bits |= uint64_t(block[i]) << ((i - (interpolated ? 2 : 0)) * 8);
  }
  uint32_t palette[8] = {block[0], block[1], 0, 0, 0, 0, 0, 255};
  const uint32_t steps = palette[0] > palette[1] ? 7 : 5;
  for (uint32_t i = 1; i < steps; ++i) {
    palette[i + 1] = ((steps - i) * palette[0] + i * palette[1]) / steps;
  }
  for (uint32_t i = 0; i < 16; ++i) {
    out[(i / 4) * pitch + (i % 4) * 4 + 3] =
        interpolated ? uint8_t(palette[(bits >> (i * 3)) & 7])
                     : uint8_t(((bits >> (i * 4)) & 0xF) * 17);
  }
}

inline void DecodeTitleImage(std::span<const uint8_t> bundle, XbeInfo* info) {
  constexpr uint32_t kBundleMagic = 0x30525058;
  constexpr uint32_t kMaxSide = 1024;
  constexpr uint32_t kDxt1 = 0x0C, kDxt3 = 0x0E, kDxt5 = 0x0F;
  constexpr uint32_t kTiledArgb = 0x06, kTiledXrgb = 0x07;
  constexpr uint32_t kLinearArgb = 0x12, kLinearXrgb = 0x1E;
  if (bundle.size() < 32 || Load32(bundle, 0) != kBundleMagic) {
    return;
  }
  const uint64_t start = uint64_t(Load32(bundle, 8)) + Load32(bundle, 16);
  const uint32_t descriptor = Load32(bundle, 24);
  const uint32_t format = (descriptor >> 8) & 0xFF;
  const uint32_t width = 1u << ((descriptor >> 20) & 0xF);
  const uint32_t height = 1u << ((descriptor >> 24) & 0xF);
  if (width < 4 || height < 4 || width > kMaxSide || height > kMaxSide ||
      start > bundle.size()) {
    return;
  }
  const auto data = bundle.subspan(size_t(start));
  const size_t pitch = size_t(width) * 4;
  std::vector<uint8_t> rgba(pitch * height);
  if (format == kDxt1 || format == kDxt3 || format == kDxt5) {
    const size_t block_size = format == kDxt1 ? 8 : 16;
    if (data.size() < size_t(width / 4) * (height / 4) * block_size) {
      return;
    }
    size_t at = 0;
    for (uint32_t y = 0; y < height; y += 4) {
      for (uint32_t x = 0; x < width; x += 4, at += block_size) {
        const auto block = data.subspan(at, block_size);
        uint8_t* out = rgba.data() + y * pitch + size_t(x) * 4;
        DecodeColors(block.subspan(block_size - 8), format == kDxt1, out,
                     pitch);
        if (format != kDxt1) {
          DecodeAlpha(block, format == kDxt5, out, pitch);
        }
      }
    }
  } else if (format == kTiledArgb || format == kTiledXrgb ||
             format == kLinearArgb || format == kLinearXrgb) {
    if (data.size() < rgba.size()) {
      return;
    }
    const bool tiled = format == kTiledArgb || format == kTiledXrgb;
    const bool opaque = format == kTiledXrgb || format == kLinearXrgb;
    for (uint32_t y = 0; y < height; ++y) {
      for (uint32_t x = 0; x < width; ++x) {
        const size_t from = (tiled ? MortonOffset(x, y, width, height)
                                   : size_t(y) * width + x) *
                            4;
        uint8_t* out = rgba.data() + y * pitch + size_t(x) * 4;
        out[0] = data[from + 2];
        out[1] = data[from + 1];
        out[2] = data[from];
        out[3] = opaque ? 255 : data[from + 3];
      }
    }
  } else {
    return;
  }
  info->image_width = width;
  info->image_height = height;
  info->image_rgba = std::move(rgba);
}

}  // namespace xbe

inline std::optional<XbeInfo> ReadXbeInfo(const XbeReader& read) {
  constexpr uint32_t kMagic = 0x48454258;
  constexpr size_t kMinHeaders = 0x178;
  constexpr size_t kMaxHeaders = 0x100000;
  constexpr size_t kMaxImage = 0x400000;
  constexpr size_t kCertificateSize = 0xB0;
  constexpr size_t kSectionSize = 0x38;
  constexpr char kImageSection[] = "$$XTIMAGE";

  std::vector<uint8_t> headers(kMinHeaders);
  if (!read(0, headers) || xbe::Load32(headers, 0) != kMagic) {
    return std::nullopt;
  }
  const uint32_t base = xbe::Load32(headers, 0x104);
  const size_t headers_size = xbe::Load32(headers, 0x108);
  if (headers_size < kMinHeaders || headers_size > kMaxHeaders) {
    return std::nullopt;
  }
  headers.resize(headers_size);
  if (!read(0, headers)) {
    return std::nullopt;
  }
  const auto locate = [&](uint32_t address,
                          size_t size) -> std::optional<size_t> {
    const size_t offset = size_t(address) - base;
    if (address < base || offset > headers_size ||
        headers_size - offset < size) {
      return std::nullopt;
    }
    return offset;
  };

  const auto certificate =
      locate(xbe::Load32(headers, 0x118), kCertificateSize);
  if (!certificate) {
    return std::nullopt;
  }
  XbeInfo info;
  info.title_id = xbe::Load32(headers, *certificate + 0x8);
  info.version = xbe::Load32(headers, *certificate + 0xAC);
  for (size_t i = 0; i < 40; ++i) {
    const char16_t c =
        char16_t(xbe::Load16(headers, *certificate + 0xC + i * 2));
    if (!c) {
      break;
    }
    if (c < 0xD800 || c > 0xDFFF) {
      info.title_name.push_back(c);
    }
  }

  const size_t section_count = xbe::Load32(headers, 0x11C);
  if (section_count > headers_size / kSectionSize) {
    return info;
  }
  const auto sections =
      locate(xbe::Load32(headers, 0x120), section_count * kSectionSize);
  if (!sections) {
    return info;
  }
  for (size_t i = 0; i < section_count; ++i) {
    const size_t section = *sections + i * kSectionSize;
    const auto name =
        locate(xbe::Load32(headers, section + 0x14), sizeof(kImageSection));
    if (!name || std::memcmp(headers.data() + *name, kImageSection,
                             sizeof(kImageSection))) {
      continue;
    }
    const size_t size = xbe::Load32(headers, section + 0x10);
    std::vector<uint8_t> image(size <= kMaxImage ? size : 0);
    if (!image.empty() && read(xbe::Load32(headers, section + 0xC), image)) {
      xbe::DecodeTitleImage(image, &info);
    }
    break;
  }
  return info;
}

}  // namespace xe

#endif  // XENIA_XBE_INFO_H_
