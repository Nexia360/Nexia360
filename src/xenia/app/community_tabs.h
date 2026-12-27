/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_APP_COMMUNITY_TABS_H_
#define XENIA_APP_COMMUNITY_TABS_H_

#include <functional>
#include <memory>

#include "xenia/app/community_dialog.h"

namespace xe {
namespace app {

std::unique_ptr<CommunityTab> MakePartyTab();
std::unique_ptr<CommunityTab> MakeFriendsTab(
    std::function<void()> manage_friends);
std::unique_ptr<CommunityTab> MakeMessagesTab(
    std::function<void()> open_messages,
    std::function<void()> open_voice_messages);
std::unique_ptr<CommunityTab> MakeGamesTab();

}  // namespace app
}  // namespace xe

#endif  // XENIA_APP_COMMUNITY_TABS_H_
