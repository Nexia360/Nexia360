/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/ui/notification_sound.h"

#include <cstring>
#include <mutex>

#include "xenia/base/platform.h"

#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"

#include <playsoundapi.h>
#endif

namespace xe {
namespace ui {

bool PlayNotificationSound(const std::vector<int16_t>& samples,
                           uint32_t sample_rate) {
#if XE_PLATFORM_WIN32
  static std::mutex mutex;
  static std::vector<uint8_t> wave;

  const uint32_t data_size =
      static_cast<uint32_t>(samples.size() * sizeof(int16_t));
  std::vector<uint8_t> built;
  const auto text = [&built](const char* value) {
    built.insert(built.end(), value, value + 4);
  };
  const auto number = [&built](uint32_t value, size_t size) {
    for (size_t i = 0; i < size; ++i) {
      built.push_back(static_cast<uint8_t>(value >> (i * 8)));
    }
  };
  text("RIFF");
  number(36 + data_size, 4);
  text("WAVE");
  text("fmt ");
  number(16, 4);
  number(1, 2);
  number(1, 2);
  number(sample_rate, 4);
  number(sample_rate * 2, 4);
  number(2, 2);
  number(16, 2);
  text("data");
  number(data_size, 4);
  built.resize(built.size() + data_size);
  std::memcpy(built.data() + built.size() - data_size, samples.data(),
              data_size);

  std::lock_guard<std::mutex> lock(mutex);
  PlaySoundW(nullptr, nullptr, 0);
  wave = std::move(built);
  return PlaySoundW(reinterpret_cast<LPCWSTR>(wave.data()), nullptr,
                    SND_MEMORY | SND_ASYNC | SND_NODEFAULT) != FALSE;
#else
  return false;
#endif
}

}  // namespace ui
}  // namespace xe
