/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <map>
#include <mutex>

#include "xenia/base/math.h"
#include "xenia/base/string_util.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/nexia_party.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xam_state.h"

namespace xe {
namespace kernel {
namespace xam {

static std::mutex party_custom_data_mutex;
static std::map<uint64_t, X_PARTY_CUSTOM_DATA> party_custom_data;

template <typename T>
static X_HRESULT FillPartyUserList(T* list) {
  const auto members = NexiaParty::Get().Members();
  if (members.empty()) {
    // 5345085D, 45410923
    return X_PARTY_E_NOT_IN_PARTY;
  }
  if (!list) {
    return X_E_INVALIDARG;
  }

  const auto* xam_state = kernel_state()->xam_state();
  uint32_t count = 0;
  std::lock_guard<std::mutex> lock(party_custom_data_mutex);
  for (const auto& member : members) {
    if (count >= X_PARTY_MAX_USERS) {
      break;
    }
    auto& user = list->users[count++];
    user.xuid = member.xuid;
    xe::string_util::copy_truncating(user.gamertag, member.gamertag,
                                     xe::countof(user.gamertag));
    user.user_index = XUserIndexNone;
    user.nat_type = X_NAT_TYPE::NAT_OPEN;
    user.title_id = member.title_id;

    uint32_t flags = 0;
    if (xam_state->IsUserSignedIn(member.xuid)) {
      flags |= X_PARTY_USER_ISLOCAL;
      user.user_index =
          xam_state->GetUserIndexAssignedToProfileFromXUID(member.xuid);
      user.title_id = kernel_state()->title_id();
      const auto custom_data = party_custom_data.find(member.xuid);
      if (custom_data != party_custom_data.end()) {
        user.custom_data = custom_data->second;
      }
    }
    if (member.in_voice) {
      flags |= X_PARTY_USER_ISINPARTYVOICE;
    }
    if (member.talking) {
      flags |= X_PARTY_USER_ISTALKING;
    }
    user.flags = flags;
  }
  list->user_count = count;
  return X_E_SUCCESS;
}

dword_result_t XamPartyGetUserList_entry(
    dword_t caller, pointer_t<X_PARTY_USER_LIST> party_list_ptr) {
  if (party_list_ptr) {
    party_list_ptr.Zero();
  }
  return FillPartyUserList<X_PARTY_USER_LIST>(party_list_ptr);
}
DECLARE_XAM_EXPORT1(XamPartyGetUserList, kNone, kImplemented);

// Show UI to invite party members to a multiplayer session?
dword_result_t XamPartySendGameInvites_entry(
    dword_t caller, dword_t user_index, dword_t unknown,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  auto run = [=](uint32_t& extended_error, uint32_t& length) -> X_RESULT {
    extended_error = X_ERROR_SUCCESS;
    length = 0;

    const auto others = NexiaParty::Get().Others();
    auto* profile = kernel_state()->xam_state()->GetUserProfile(
        static_cast<uint32_t>(user_index));
    if (others.empty() || !profile) {
      return X_ERROR_SUCCESS;
    }

    const auto session = profile->FindValidInviteSession();
    if (!session.has_value() ||
        !kernel_state()->GetXboxLiveAPI()->InviteSend(
            profile->GetOnlineXUID(), {others.begin(), others.end()},
            session.value()->GetSessionID())) {
      extended_error = X_E_FAIL;
      return X_ERROR_FUNCTION_FAILED;
    }
    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    X_RESULT result = run(extended_error, length);

    return result;
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamPartySendGameInvites, kNone, kImplemented);

dword_result_t XamPartySetCustomData_entry(
    dword_t caller, dword_t user_index,
    pointer_t<X_PARTY_CUSTOM_DATA> custom_data_ptr) {
  const auto* profile = kernel_state()->xam_state()->GetUserProfile(
      static_cast<uint32_t>(user_index));
  if (profile && custom_data_ptr) {
    std::lock_guard<std::mutex> lock(party_custom_data_mutex);
    party_custom_data[profile->GetOnlineXUID()] = *custom_data_ptr;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamPartySetCustomData, kNone, kStub);

dword_result_t XamPartyGetBandwidth_entry(dword_t bandwidth_type,
                                          lpqword_t bandwidth_statstic) {
  *bandwidth_statstic = 0;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamPartyGetBandwidth, kNone, kStub);

dword_result_t XamPartyGetUserListInternal_entry(
    pointer_t<X_PARTY_USER_LIST_INTERNAL> party_list_ptr) {
  if (party_list_ptr) {
    party_list_ptr.Zero();
  }
  return FillPartyUserList<X_PARTY_USER_LIST_INTERNAL>(party_list_ptr);
}
DECLARE_XAM_EXPORT1(XamPartyGetUserListInternal, kNone, kImplemented);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(Party);
