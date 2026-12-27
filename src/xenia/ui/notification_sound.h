/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_UI_NOTIFICATION_SOUND_H_
#define XENIA_UI_NOTIFICATION_SOUND_H_

#include <cstdint>
#include <vector>

namespace xe {
namespace ui {

bool PlayNotificationSound(const std::vector<int16_t>& samples,
                           uint32_t sample_rate);

}  // namespace ui
}  // namespace xe

#endif  // XENIA_UI_NOTIFICATION_SOUND_H_
