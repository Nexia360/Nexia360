/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <ranges>

#include "xenia/base/logging.h"
#include "xenia/base/utf8.h"
#include "xenia/emulator.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/played_db.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/util/title_update_manager.h"
#include "xenia/kernel/xam/content_manager.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/user_settings.h"
#include "xenia/kernel/xam/xam_content_device.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xcontent/xcontent_package_directory.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_modules.h"
#include "xenia/kernel/xenumerator.h"
#include "xenia/kernel/xna/xna_avatar.h"
#include "xenia/kernel/xna/xna_avatar_format.h"
#include "xenia/kernel/xsession.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/resources.h"
#include "xenia/xbox.h"

#include "third_party/stb/stb_image.h"
#include "third_party/stb/stb_image_write.h"

DECLARE_int32(user_language);
DECLARE_int32(user_country);

DECLARE_bool(offline_mode);

namespace xe {
namespace kernel {
namespace xam {

// XUserGetXUID = XamUserGetXUID(user_index, X_USER_XUID_OFFLINE |
// X_USER_XUID_ONLINE | X_USER_XUID_GUEST, xuid_ptr)
X_HRESULT_result_t XamUserGetXUID_entry(dword_t user_index, dword_t type_mask,
                                        lpqword_t xuid_ptr) {
  assert_true(type_mask == 1 || type_mask == 2 || type_mask == 3 ||
              type_mask == 4 || type_mask == 7);
  if (!xuid_ptr) {
    return X_E_INVALIDARG;
  }

  *xuid_ptr = 0;

  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  uint32_t result = X_E_NO_SUCH_USER;
  uint64_t xuid = 0;

  if ((type_mask & X_USER_XUID_ONLINE)) {
    xuid = user_profile->GetLogonXUID();
    result = X_E_SUCCESS;
  } else if ((type_mask & X_USER_XUID_OFFLINE)) {
    xuid = user_profile->xuid();
    result = X_E_SUCCESS;
  }

  if (type_mask == X_USER_XUID_GUEST) {
    result = X_E_NO_SUCH_USER;
  }

  *xuid_ptr = xuid;
  return result;
}
DECLARE_XAM_EXPORT1(XamUserGetXUID, kUserProfiles, kImplemented);

dword_result_t XamUserGetIndexFromXUID_entry(qword_t xuid, dword_t flags,
                                             lpdword_t index) {
  if (!index) {
    return X_E_INVALIDARG;
  }

  const uint8_t user_index =
      kernel_state()->xam_state()->GetUserIndexAssignedToProfileFromXUID(xuid);

  if (user_index == XUserIndexAny) {
    return X_E_NO_SUCH_USER;
  }

  *index = user_index;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetIndexFromXUID, kUserProfiles, kImplemented);

dword_result_t XamUserGetSigninState_entry(dword_t user_index) {
  X_USER_SIGNIN_STATE signin_state = X_USER_SIGNIN_STATE::NotSignedIn;
  if (user_index >= XUserMaxUserCount) {
    return static_cast<uint32_t>(signin_state);
  }

  if (kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    const auto& user_profile =
        kernel_state()->xam_state()->GetUserProfile(user_index);
    signin_state = user_profile->signin_state();
  }

  return static_cast<uint32_t>(signin_state);
}
DECLARE_XAM_EXPORT2(XamUserGetSigninState, kUserProfiles, kImplemented,
                    kHighFrequency);

X_HRESULT_result_t XamUserGetSigninInfo_entry(
    dword_t user_index, dword_t flags, pointer_t<X_USER_SIGNIN_INFO> info_ptr) {
  if (!info_ptr) {
    return X_E_INVALIDARG;
  }

  info_ptr.Zero();

  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  xe::string_util::copy_truncating(info_ptr->name, user_profile->name(),
                                   xe::countof(info_ptr->name));

  if (user_profile->IsLiveEnabled()) {
    info_ptr->flags |= X_USER_INFO_FLAG_LIVE_ENABLED;
  }

  // Online XUID if connected to Xbox Live, otherwise offline XUID
  // 434D0849, 4D5308AB pass XUID to XUserReadStats and XShowGamerCardUI
  if (!flags) {
    info_ptr->xuid = user_profile->GetLogonXUID();
  }

  // 415608CB joins systemlink session twice
  if (flags & X_USER_GET_SIGNIN_INFO_OFFLINE_XUID_ONLY) {
    info_ptr->xuid = user_profile->xuid();
  }

  // If (X_USER_GET_SIGNIN_INFO_OFFLINE_XUID_ONLY |
  // X_USER_GET_SIGNIN_INFO_ONLINE_XUID_ONLY) are provided return online XUID
  if (flags & X_USER_GET_SIGNIN_INFO_ONLINE_XUID_ONLY) {
    info_ptr->xuid = user_profile->GetOnlineXUID();
  }

  info_ptr->signin_state = static_cast<uint32_t>(user_profile->signin_state());

  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetSigninInfo, kUserProfiles, kImplemented);

dword_result_t XamUserGetName_entry(dword_t user_index, dword_t buffer,
                                    dword_t buffer_len) {
  // Based on XAM only first byte is cleared on failure.
  if (user_index >= XUserMaxUserCount) {
    kernel_memory()->Zero(buffer, 1);
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    kernel_memory()->Zero(buffer, 1);
    return X_ERROR_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  // Because name is always limited to 15 characters we can assume length will
  // never exceed that limit.
  const auto& user_name = user_profile->name();

  // buffer_len includes null-terminator. user_name does not.
  const uint32_t bytes_to_copy = std::min(
      buffer_len.value(), static_cast<uint32_t>(user_name.length()) + 1);

  char* str_buffer = kernel_memory()->TranslateVirtual<char*>(buffer);
  xe::string_util::copy_truncating(str_buffer, user_name, bytes_to_copy);
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetName, kUserProfiles, kImplemented);

dword_result_t XamUserGetGamerTag_entry(dword_t user_index, dword_t buffer,
                                        dword_t buffer_len) {
  if (!buffer || buffer_len < 16) {
    return X_E_INVALIDARG;
  }

  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);
  auto user_name = xe::to_utf16(user_profile->name());

  char16_t* str_buffer = kernel_memory()->TranslateVirtual<char16_t*>(buffer);

  xe::string_util::copy_and_swap_truncating(
      str_buffer, user_name, std::min(buffer_len.value(), uint32_t(16)));
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetGamerTag, kUserProfiles, kImplemented);

// https://github.com/oukiar/freestyledash/blob/master/Freestyle/Tools/Generic/xboxtools.cpp
static std::optional<std::vector<UserSetting>> ReadSignedOutSettings(
    uint64_t xuid, const std::vector<UserSettingId>& setting_ids) {
  uint64_t offline_xuid = 0;
  auto gpd =
      kernel_state()->xam_state()->profile_manager()->ReadSignedOutProfile(
          xuid, &offline_xuid);
  if (!gpd) {
    return std::nullopt;
  }
  std::vector<UserSetting> settings;
  for (const UserSettingId id : setting_ids) {
    const uint32_t value = static_cast<uint32_t>(id);
    if (UserSetting::is_title_specific(value)) {
      continue;
    }
    const auto* stored = gpd->GetSetting(value);
    const auto data =
        stored ? gpd->GetSettingData(value) : std::span<const uint8_t>();
    if (id == UserSettingId::XPROFILE_GAMERCARD_AVATAR_INFO_1 &&
        !xna::avatar::HasManifestLayout(data.data(), data.size())) {
      const auto manifest = xna::XnaAvatarManifestForXuid(offline_xuid);
      settings.push_back(UserSetting(
          id, std::vector<uint8_t>(manifest.begin(), manifest.end())));
    } else if (stored) {
      settings.push_back(UserSetting(stored, data));
    } else if (const auto fallback = UserSetting::GetDefaultSetting(value)) {
      settings.push_back(*fallback);
    }
  }
  return settings;
}

uint32_t XamUserReadProfileSettingsEx(
    uint32_t title_id, uint32_t user_index, uint32_t xuid_count,
    be<uint64_t>* xuids, uint32_t setting_count, be<uint32_t>* setting_ids,
    uint32_t unused, be<uint32_t>* buffer_size_ptr, uint8_t* buffer,
    lpvoid_t overlapped_ptr) {
  // must have at least 1 to 32 settings
  if (setting_count < 1 || setting_count > 32) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // buffer size pointer must be valid
  if (!buffer_size_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // if buffer size is non-zero, buffer pointer must be valid
  auto buffer_size = static_cast<uint32_t>(*buffer_size_ptr);
  if (buffer_size && !buffer) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // Dashboard expects settings in order use vector to ensure insertion order
  // is maintained.
  const std::vector<uint32_t> settings_ids = {setting_ids,
                                              setting_ids + setting_count};

  // 454D07D2 reads settings from multiple XUIDs.
  const std::vector<uint64_t> profile_xuids = {xuids, xuids + xuid_count};

  uint32_t needed_header_size = 0;
  uint32_t needed_data_size = 0;
  for (const uint32_t setting_id : settings_ids) {
    if (!UserSetting::is_setting_valid(setting_id)) {
      if (!setting_id) {
        XELOGE("{} requested unknown setting {:08X}", __func__, setting_id);
        continue;
      }
    }

    needed_header_size += sizeof(X_USER_PROFILE_SETTING);
    AttributeKey setting_key = {.value = setting_id};
    switch (static_cast<X_USER_DATA_TYPE>(setting_key.type)) {
      case X_USER_DATA_TYPE::WSTRING:
      case X_USER_DATA_TYPE::BINARY:
        needed_data_size += setting_key.size;
        break;
      default:
        break;
    }
  }
  if (xuids) {
    needed_header_size *= xuid_count;
    needed_data_size *= xuid_count;
  }
  needed_header_size += sizeof(X_USER_READ_PROFILE_SETTINGS);

  uint32_t needed_size = needed_header_size + needed_data_size;
  if (!buffer || buffer_size < needed_size) {
    if (!buffer_size) {
      *buffer_size_ptr = needed_size;
    }
    return X_ERROR_INSUFFICIENT_BUFFER;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    extended_error = 0;
    length = 0;

    // An XUID array with no XUIDs or more than 16 fails after the buffer size
    // check.
    if (xuids && (!xuid_count || xuid_count > 16)) {
      extended_error = X_E_INVALIDARG;
      return X_ERROR_FUNCTION_FAILED;
    }

    auto user_profile = kernel_state()->xam_state()->GetUserProfile(user_index);

    if (!user_profile && !xuids) {
      extended_error = X_E_NO_SUCH_USER;
      return X_ERROR_FUNCTION_FAILED;
    }

    std::map<uint64_t, std::vector<UserSetting>> signed_out_settings;
    for (const uint64_t xuid : profile_xuids) {
      if (!xuid || kernel_state()->xam_state()->IsUserSignedIn(xuid)) {
        continue;
      }
      std::vector<UserSettingId> ids;
      for (const uint32_t id : settings_ids) {
        if (UserSetting::is_setting_valid(id)) {
          ids.push_back(static_cast<UserSettingId>(id));
        }
      }
      if (auto settings = ReadSignedOutSettings(xuid, ids)) {
        signed_out_settings[xuid] = std::move(*settings);
      }
    }

    if (xuids) {
      for (const auto xuid : profile_xuids) {
        if (IsOnlineXUID(xuid) && !signed_out_settings.contains(xuid) &&
            !kernel_state()->xam_state()->user_tracker()->LoggedInToLive()) {
          extended_error = X_ONLINE_E_USER_NOT_LOGGED_ON;
          return X_ERROR_FUNCTION_FAILED;
        }
      }
    }

    // 455607DB uses invalid setting IDs
    auto valid_requested_settings_view =
        settings_ids | std::views::filter([](uint32_t setting_id) {
          return UserSetting::is_setting_valid(setting_id);
        }) |
        std::views::transform(
            [](uint32_t id) { return static_cast<xam::UserSettingId>(id); });

    const std::vector<xam::UserSettingId> valid_requested_settings_ids(
        valid_requested_settings_view.begin(),
        valid_requested_settings_view.end());

    user_settings_map remote_user_settings = {};
    user_settings_map local_user_settings = {};

    const uint32_t titleId = title_id ? title_id : kernel_state()->title_id();

    std::vector<uint64_t> total_profile_xuids = profile_xuids;

    // We split the settings into their respective title ids for lookup,
    // therefore we lose the setting ids order!
    const auto GetLocalUserSettings = [valid_requested_settings_ids,
                                       titleId](UserProfile* user_profile) {
      std::map<uint32_t, std::vector<xam::UserSetting>> title_settings = {};

      if (!user_profile) {
        return title_settings;
      }

      for (const xam::UserSettingId setting_id : valid_requested_settings_ids) {
        const uint32_t setting_id_val = static_cast<uint32_t>(setting_id);
        uint32_t setting_title_id = titleId;

        // If setting is not title specific then assume it belongs to the
        // dashboard.
        if (!xam::UserSetting::is_title_specific(
                static_cast<uint32_t>(setting_id_val))) {
          setting_title_id = kDashboardID;
        }

        const auto user_setting =
            kernel_state()->xam_state()->user_tracker()->GetSetting(
                user_profile, setting_title_id,
                static_cast<uint32_t>(setting_id_val));

        if (user_setting.has_value()) {
          title_settings[setting_title_id].push_back(user_setting.value());
        }
      }

      return title_settings;
    };

    if (!profile_xuids.empty()) {
      user_settingids_map remote_user_setting_ids = {};

      for (const uint64_t xuid : profile_xuids) {
        if (signed_out_settings.contains(xuid)) {
          local_user_settings[xuid][kDashboardID] = signed_out_settings[xuid];
        } else if (!kernel_state()->xam_state()->IsUserSignedIn(xuid) &&
                   IsOnlineXUID(xuid)) {
          for (const xam::UserSettingId settings_id :
               valid_requested_settings_ids) {
            uint32_t setting_title_id = titleId;

            // If setting is not title specific then assume it belongs to the
            // dashboard.
            if (!xam::UserSetting::is_title_specific(
                    static_cast<uint32_t>(settings_id))) {
              setting_title_id = kDashboardID;
            }

            remote_user_setting_ids[xuid][setting_title_id].push_back(
                settings_id);
          }
        } else {
          const auto user_profile =
              kernel_state()->xam_state()->GetUserProfileAny(xuid);

          const auto settings = GetLocalUserSettings(user_profile);

          if (user_profile) {
            local_user_settings[xuid] = settings;
          }
        }
      }

      if (!remote_user_setting_ids.empty()) {
        remote_user_settings =
            kernel_state()->GetXboxLiveAPI()->GetUsersSettings(
                remote_user_setting_ids);
      }
    } else {
      const auto user_profile =
          kernel_state()->xam_state()->GetUserProfile(user_index);

      const auto settings = GetLocalUserSettings(user_profile);

      if (user_profile) {
        total_profile_xuids.push_back(user_profile->xuid());
        local_user_settings[user_profile->xuid()] = settings;
      }
    }

    // 58411442 expects the settings to be in contiguous memory.
    //
    // Memory Layout:
    // X_USER_READ_PROFILE_SETTINGS
    // X_USER_PROFILE_SETTING[valid_requested_settings_ids * xuid_count]
    // X_USER_PROFILE_SETTING::data[]

    // The order of xuids isn't preserved.
    user_settings_map users_settings = local_user_settings;
    users_settings.merge(remote_user_settings);

    std::memset(buffer, 0, buffer_size);

    X_USER_READ_PROFILE_SETTINGS* profile_settings_results_ptr =
        reinterpret_cast<X_USER_READ_PROFILE_SETTINGS*>(buffer);

    X_USER_PROFILE_SETTING* profile_settings_ptr =
        reinterpret_cast<X_USER_PROFILE_SETTING*>(profile_settings_results_ptr +
                                                  1);

    const uint32_t total_settings_count = static_cast<uint32_t>(
        total_profile_xuids.size() * valid_requested_settings_ids.size());

    uint8_t* additional_data_ptr =
        reinterpret_cast<uint8_t*>(profile_settings_ptr + total_settings_count);

    uint32_t additional_data_buffer_ptr =
        kernel_state()->memory()->HostToGuestVirtual(
            std::to_address(additional_data_ptr));

    profile_settings_results_ptr->setting_count =
        static_cast<uint32_t>(valid_requested_settings_ids.size());
    profile_settings_results_ptr->settings_ptr =
        kernel_state()->memory()->HostToGuestVirtual(
            std::to_address(profile_settings_ptr));

    uint32_t setting_index = 0;

    // Maintain XUIDs and setting ids order.
    for (const uint64_t xuid : total_profile_xuids) {
      // Maintain requested settings id order.
      for (const xam::UserSettingId setting_id : valid_requested_settings_ids) {
        X_USER_PROFILE_SETTING& profile_setting =
            profile_settings_ptr[setting_index];

        const uint32_t setting_id_val = static_cast<uint32_t>(setting_id);
        uint32_t setting_title_id = titleId;

        // If setting is not title specific then assume it belongs to the
        // dashboard.
        if (!xam::UserSetting::is_title_specific(
                static_cast<uint32_t>(setting_id_val))) {
          setting_title_id = kDashboardID;
        }

        std::vector<xam::UserSetting> settings = {};

        if (users_settings.contains(xuid)) {
          if (users_settings.at(xuid).contains(setting_title_id)) {
            settings = users_settings.at(xuid).at(setting_title_id);
          }
        }

        if (settings.empty()) {
          assert_always();

          XELOGI(fmt::format(
              "XamUserReadProfileSettingsEx: {:08X}: {:08X} not found!",
              setting_title_id, setting_id_val));
          continue;
        }

        auto it =
            std::find_if(settings.cbegin(), settings.cend(),
                         [&setting_id_val](xam::UserSetting setting) {
                           return setting_id_val == setting.get_setting_id();
                         });

        if (it == settings.cend()) {
          assert_always();

          XELOGI(fmt::format(
              "XamUserReadProfileSettingsEx: {:08X}: {:08X} not found!",
              setting_title_id, setting_id_val));
          continue;
        }

        xam::UserSetting setting = *it;

        profile_setting.setting_id = setting.get_setting_id();
        profile_setting.source = setting.get_setting_source();

        if (setting.requires_additional_data()) {
          profile_setting.data.data.binary.ptr =
              kernel_state()->memory()->HostToGuestVirtual(
                  std::addressof(additional_data_ptr));
        }

        setting.WriteToGuest(&profile_setting, additional_data_buffer_ptr);

        if (xuids) {
          profile_setting.xuid = xuid;
        } else {
          profile_setting.user_index = user_index;
        }

        setting_index++;
      }
    }

    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    X_RESULT result = run(extended_error, length);

    return result == X_ERROR_SUCCESS ? X_ERROR_SUCCESS
                                     : X_ERROR_FUNCTION_FAILED;
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}

dword_result_t XamUserReadProfileSettings_entry(
    dword_t title_id, dword_t user_index, dword_t xuid_count, lpqword_t xuids,
    dword_t setting_count, lpdword_t setting_ids, lpdword_t buffer_size_ptr,
    lpvoid_t buffer_ptr, lpvoid_t overlapped) {
  return XamUserReadProfileSettingsEx(title_id, user_index, xuid_count, xuids,
                                      setting_count, setting_ids, 0,
                                      buffer_size_ptr, buffer_ptr, overlapped);
}
DECLARE_XAM_EXPORT1(XamUserReadProfileSettings, kUserProfiles, kImplemented);

dword_result_t XamUserReadProfileSettingsEx_entry(
    dword_t title_id, dword_t user_index, dword_t xuid_count, lpqword_t xuids,
    dword_t setting_count, lpdword_t setting_ids, lpdword_t buffer_size_ptr,
    lpdword_t unkn_buffer_size_ptr, lpvoid_t buffer_ptr, lpvoid_t overlapped) {
  return XamUserReadProfileSettingsEx(
      title_id, user_index, xuid_count, xuids, setting_count, setting_ids, 0,
      buffer_size_ptr ? buffer_size_ptr : unkn_buffer_size_ptr, buffer_ptr,
      overlapped);
}
DECLARE_XAM_EXPORT1(XamUserReadProfileSettingsEx, kUserProfiles, kImplemented);

dword_result_t XamUserWriteProfileSettings_entry(
    dword_t title_id, dword_t user_index, dword_t setting_count,
    pointer_t<X_USER_PROFILE_SETTING> settings, lpvoid_t overlapped) {
  if (!setting_count || !settings) {
    return X_ERROR_INVALID_PARAMETER;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    bool was_avatar_setting_changed = false;
    const uint8_t user_index_bit = (1 << user_index) & 0xF;
    // Update and save settings.
    const auto& user_profile =
        kernel_state()->xam_state()->GetUserProfile(user_index);

    // Skip writing data about users with id != 0 they're not supported
    if (!user_profile) {
      extended_error = X_HRESULT_FROM_WIN32(X_ERROR_NO_SUCH_USER);
      length = 0;
      return X_ERROR_NO_SUCH_USER;
    }

    for (uint32_t n = 0; n < setting_count; ++n) {
      const UserSetting setting = UserSetting(&settings[n]);
      if (setting.get_setting_id() ==
          static_cast<uint32_t>(
              UserSettingId::XPROFILE_GAMERCARD_AVATAR_INFO_1)) {
        was_avatar_setting_changed = true;
      }

      if (!setting.is_valid_type()) {
        continue;
      }

      kernel_state()->xam_state()->user_tracker()->UpsertSetting(
          user_profile->xuid(), title_id, &setting);
    }

    kernel_state()->BroadcastNotification(
        kXNotificationSystemProfileSettingChanged, user_index_bit);
    if (was_avatar_setting_changed) {
      kernel_state()->BroadcastNotification(kXNotificationSystemAvatarChanged,
                                            user_index_bit);
    }

    extended_error = X_HRESULT_FROM_WIN32(X_STATUS_SUCCESS);
    length = 0;
    return X_STATUS_SUCCESS;
  };

  if (!overlapped) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamUserWriteProfileSettings, kUserProfiles, kImplemented);

dword_result_t XamUserCheckPrivilege_entry(dword_t user_index,
                                           dword_t privilege_type,
                                           lpdword_t out_value) {
  // 41560855 - XUserGetAccountInfoCheck

  bool is_granted = false;

  const X_RESULT result =
      kernel_state()->xam_state()->user_tracker()->CheckUserPrivilege(
          user_index, privilege_type, is_granted);

  *out_value = is_granted;

  return result;
}
DECLARE_XAM_EXPORT1(XamUserCheckPrivilege, kUserProfiles, kSketchy);

dword_result_t XamUserContentRestrictionGetFlags_entry(dword_t user_index,
                                                       lpdword_t out_flags) {
  if (user_index >= XUserMaxUserCount && user_index != XUserIndexAny) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_ERROR_NO_SUCH_USER;
  }

  // No restrictions?
  *out_flags = 0;
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserContentRestrictionGetFlags, kUserProfiles, kStub);

dword_result_t XamUserContentRestrictionGetRating_entry(dword_t user_index,
                                                        dword_t content_type,
                                                        lpdword_t out_unk2,
                                                        lpdword_t out_unk3) {
  // Content type 0 has no rating, even for an empty slot
  if (!content_type) {
    return X_ERROR_NOT_FOUND;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_ERROR_NO_SUCH_USER;
  }

  // Some games have special case paths for 3F that differ from the failure
  // path, so my guess is that's 'don't care'.
  *out_unk2 = 0x3F;
  *out_unk3 = 0;
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserContentRestrictionGetRating, kUserProfiles, kStub);

dword_result_t XamUserContentRestrictionCheckAccess_entry(
    dword_t user_index, dword_t unk1, dword_t content_type, dword_t unk3,
    dword_t unk4, lpdword_t out_unk5, dword_t overlapped_ptr) {
  *out_unk5 = 1;

  // Content type 0 completes synchronously even with an overlapped, which is
  // left untouched
  if (overlapped_ptr && content_type) {
    // TODO(benvanik): does this need the access arg on it?
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserContentRestrictionCheckAccess, kUserProfiles, kStub);

dword_result_t XamUserIsOnlineEnabled_entry(dword_t user_index) {
  if (user_index >= XUserMaxUserCount) {
    return 0;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return 0;
  }

  return kernel_state()
      ->xam_state()
      ->GetUserProfile(user_index)
      ->IsLiveEnabled();
}
DECLARE_XAM_EXPORT1(XamUserIsOnlineEnabled, kUserProfiles, kImplemented);

dword_result_t XamUserGetMembershipTier_entry(dword_t user_index) {
  if (user_index >= XUserMaxUserCount) {
    return X_XAMACCOUNTINFO::AccountSubscriptionTier::kSubscriptionTierNone;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_XAMACCOUNTINFO::AccountSubscriptionTier::kSubscriptionTierNone;
  }

  return kernel_state()
      ->xam_state()
      ->GetUserProfile(user_index)
      ->GetSubscriptionTier();
}
DECLARE_XAM_EXPORT1(XamUserGetMembershipTier, kUserProfiles, kImplemented);

dword_result_t XamUserGetMembershipTierFromXUID_entry(qword_t xuid) {
  const auto profile = kernel_state()->xam_state()->GetUserProfileAny(xuid);
  if (!profile) {
    return X_XAMACCOUNTINFO::AccountSubscriptionTier::kSubscriptionTierNone;
  }

  return profile->GetSubscriptionTier();
}
DECLARE_XAM_EXPORT1(XamUserGetMembershipTierFromXUID, kUserProfiles,
                    kImplemented);

dword_result_t XamUserAreUsersFriends_entry(
    dword_t user_index, lpqword_t xuids_ptr, dword_t xuids_count,
    lpdword_t are_friends_ptr, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  X_RESULT result = X_ERROR_SUCCESS;
  bool are_friends = false;

  // 415607D2 provides are_friends_ptr and overlapped_ptr possibly a bug?
  assert_true(!overlapped_ptr);

  if (are_friends_ptr) {
    *are_friends_ptr = 0;
  }

  if (user_index >= XUserMaxUserCount) {
    result = X_ERROR_INVALID_PARAMETER;
  } else {
    if (kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
      const auto& user_profile =
          kernel_state()->xam_state()->GetUserProfile(user_index);

      if (!user_profile->IsSignedInToLive()) {
        result = X_ERROR_NOT_LOGGED_ON;
      } else {
        uint32_t friends_count = 0;

        for (uint32_t i = 0; i < xuids_count; i++) {
          // xuid is 0 sometimes?
          uint64_t xuid = xuids_ptr[i];

          if (kernel_state()->friends_manager()->IsFriend(user_profile->xuid(),
                                                          xuid)) {
            friends_count++;
          }
        }

        are_friends = friends_count == xuids_count;
      }
    } else {
      result = X_ERROR_NO_SUCH_USER;
    }
  }

  if (overlapped_ptr) {
    assert_true(!are_friends_ptr);
    kernel_state()->CompleteOverlappedImmediateEx(
        overlapped_ptr,
        result == X_ERROR_SUCCESS ? X_ERROR_SUCCESS : X_ERROR_FUNCTION_FAILED,
        X_HRESULT_FROM_WIN32(result), are_friends);

    return X_ERROR_IO_PENDING;
  }

  if (!overlapped_ptr && are_friends_ptr) {
    *are_friends_ptr = are_friends;
  }

  return result;
}
DECLARE_XAM_EXPORT1(XamUserAreUsersFriends, kUserProfiles, kImplemented);

dword_result_t XamUserGetAgeGroup_entry(
    dword_t user_index, lpdword_t age_group_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  uint32_t result = X_ERROR_SUCCESS;

  if (!age_group_ptr) {
    result = X_ERROR_INVALID_PARAMETER;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    result = X_ERROR_NO_SUCH_USER;
  }

  if (result) {
    return X_ERROR_FUNCTION_FAILED;
  }

  auto run = [user_index, age_group_ptr](uint32_t& extended_error,
                                         uint32_t& length) -> X_RESULT {
    X_RESULT result = X_ERROR_SUCCESS;

    if (!kernel_state()->xam_state()->user_tracker()->LoggedInToLive()) {
      result = X_ERROR_NO_SUCH_USER;
    }

    if (!result) {
      *age_group_ptr = X_USER_AGE_GROUP::ADULT;
    }

    extended_error = X_HRESULT_FROM_WIN32(result);
    length = 0;

    return result;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    X_RESULT result = run(extended_error, length);

    return result == X_ERROR_SUCCESS ? X_ERROR_SUCCESS
                                     : X_ERROR_FUNCTION_FAILED;
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamUserGetAgeGroup, kUserProfiles, kImplemented);

// 454109D0
dword_result_t XamUserGetAge_entry(dword_t user_index, lpdword_t age_ptr,
                                   pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  uint32_t result = X_ERROR_SUCCESS;

  if (!age_ptr) {
    result = X_ERROR_INVALID_PARAMETER;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    result = X_ERROR_NO_SUCH_USER;
  }

  if (!xboxkrnl::XexCheckExecutablePrivilege(XEX_PRIVILEGE_PII_ACCESS)) {
    result = X_ONLINE_E_ACCESS_DENIED;
  }

  if (result) {
    result = X_ERROR_FUNCTION_FAILED;
  }

  auto run = [user_index, age_ptr](uint32_t& extended_error,
                                   uint32_t& length) -> X_RESULT {
    X_RESULT result = X_ERROR_SUCCESS;

    if (!kernel_state()->xam_state()->user_tracker()->LoggedInToLive()) {
      result = X_ERROR_NO_SUCH_USER;
    }

    if (!result) {
      *age_ptr = 0;
    }

    extended_error = X_HRESULT_FROM_WIN32(result);
    length = 0;

    return result;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    X_RESULT result = run(extended_error, length);

    return result == X_ERROR_SUCCESS ? X_ERROR_SUCCESS
                                     : X_ERROR_FUNCTION_FAILED;
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamUserGetAge, kUserProfiles, kImplemented);

dword_result_t XamUserCreateAchievementEnumerator_entry(
    dword_t title_id, dword_t user_index, qword_t xuid, dword_t flags,
    dword_t offset, dword_t count, lpdword_t buffer_size_ptr,
    lpdword_t handle_ptr) {
  if (!count || !buffer_size_ptr || !handle_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (user_index >= XUserMaxUserCount) {
    return X_ERROR_INVALID_PARAMETER;
  }

  size_t entry_size = sizeof(X_ACHIEVEMENT_DETAILS);
  if (flags & 7) {
    entry_size += X_ACHIEVEMENT_DETAILS::kStringBufferSize;
  }

  *buffer_size_ptr = static_cast<uint32_t>(entry_size * count);

  auto e = object_ref<XAchievementEnumerator>(
      new XAchievementEnumerator(kernel_state(), count, offset, flags));
  auto result = e->Initialize(user_index, 0xFB, 0xB000A, 0xB000B, 0);
  if (XFAILED(result)) {
    return result;
  }

  // 4D530860 and 534507F0 use online XUIDs.
  uint64_t requester_xuid = xuid;

  // Local enumertion. e.g. 58410B63
  if (!xuid) {
    const auto user = kernel_state()->xam_state()->GetUserProfile(user_index);

    if (user) {
      requester_xuid = user->xuid();
    }
  }

  // Requesting achievements for non-local online peer.
  if (IsOnlineXUID(requester_xuid) &&
      !kernel_state()->xam_state()->GetUserProfileAny(requester_xuid)) {
    XELOGI("Online achievement enumerator unimplemented!");
    assert_always();
  }

  const uint32_t title_id_ =
      title_id ? title_id.value() : kernel_state()->title_id();

  const auto user_title_achievements =
      kernel_state()->achievement_manager()->GetTitleAchievements(
          requester_xuid, title_id_);

  for (const auto& entry : user_title_achievements) {
    auto unlock_time = X_FILETIME();
    if (entry.IsUnlocked() && entry.unlock_time.is_valid()) {
      unlock_time = entry.unlock_time;
    }

    auto item = AchievementDetails(
        entry.achievement_id, entry.achievement_name.c_str(),
        entry.unlocked_description.c_str(), entry.locked_description.c_str(),
        entry.image_id, entry.gamerscore, unlock_time, entry.flags);

    e->AppendItem(item);
  }

  *handle_ptr = e->handle();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserCreateAchievementEnumerator, kUserProfiles,
                    kSketchy);

std::filesystem::path ComputeHeaderPath(
    const std::filesystem::path& package_path);

static bool IsInsideFolder(const std::filesystem::path& path,
                           const std::filesystem::path& folder) {
  std::error_code ec;
  const std::string a = xe::utf8::lower_ascii(
      xe::path_to_utf8(std::filesystem::weakly_canonical(path, ec)));
  const std::string b = xe::utf8::lower_ascii(
      xe::path_to_utf8(std::filesystem::weakly_canonical(folder, ec)));
  return !b.empty() && a.size() > b.size() && a.starts_with(b) &&
         (a[b.size()] == '\\' || a[b.size()] == '/');
}

static XCONTENT_DATA_INTERNAL LaunchShortcutData(uint32_t title_id) {
  XCONTENT_DATA_INTERNAL data{};
  data.device_id = static_cast<uint32_t>(DummyDeviceId::HDD);
  data.content_type = XContentType::kXbox360Title;
  data.title_id = title_id;
  data.set_file_name("NexiaShortcut");
  return data;
}

void AnnounceGameLibraryChanged(std::string_view why) {
  if (!kernel_state() || kernel_state()->title_id() != kDashboardID) {
    return;
  }
  XELOGW("[mygames] library changed ({}); telling the dashboard", why);
  kernel_state()->BroadcastNotification(kXNotificationLiveContentInstalled, 0);
  RequestGameLibraryRebuild();
}

static std::filesystem::path LaunchShortcutPackage(uint32_t title_id) {
  if (!title_id || !kernel_state() || !kernel_state()->content_manager()) {
    return {};
  }
  const std::filesystem::path package =
      kernel_state()->content_manager()->FindPackagePath(
          0, LaunchShortcutData(title_id));
  std::error_code ec;
  // Only ever a folder holding the link file, never a real install.
  if (package.empty() ||
      !std::filesystem::exists(package / "nexia_shortcut.txt", ec)) {
    return {};
  }
  return package;
}

static bool HasInstalledPackage(uint32_t title_id) {
  auto* content_manager = kernel_state()->content_manager();
  for (const XContentType type :
       {XContentType::kXbox360Title, XContentType::kArcadeTitle}) {
    for (const auto& data :
         content_manager->ListContent(static_cast<uint32_t>(DummyDeviceId::HDD),
                                      0, title_id, type, XContentFlag::kNone)) {
      if (data.file_name() != "NexiaShortcut") {
        return true;
      }
    }
  }
  return false;
}

void RemoveLaunchShortcut(uint32_t title_id) {
  const std::filesystem::path package = LaunchShortcutPackage(title_id);
  if (package.empty()) {
    return;
  }
  std::error_code ec;
  std::filesystem::remove(package / "nexia_shortcut.txt", ec);
  std::filesystem::remove(package, ec);
  std::filesystem::remove(ComputeHeaderPath(package), ec);
}

// An installed-game record (0x7000) for a title run from a disc image or
// folder, so My Games can launch it; xam_content.cc follows the link.
static bool EnsureLaunchShortcut(Emulator* emulator, const PlayedTitle& title,
                                 const std::filesystem::path& target) {
  const std::filesystem::path& content_root = emulator->content_root();
  if (title.is_xna || IsInsideFolder(target, content_root) ||
      IsInsideFolder(target, content_root.parent_path() / "Library") ||
      IsInsideFolder(target, emulator->storage_root() / "xna_library")) {
    return false;
  }
  XCONTENT_DATA_INTERNAL data = LaunchShortcutData(title.title_id);
  data.category = title.category;
  data.set_display_name(xe::to_utf16(title.title_name));
  // The same slot the content listing and XamContentLaunchImage resolve.
  const std::filesystem::path package =
      kernel_state()->content_manager()->FindPackagePath(0, data);
  if (package.empty()) {
    return false;
  }
  const std::filesystem::path link = package / "nexia_shortcut.txt";
  const std::string wanted = xe::path_to_utf8(target);
  std::error_code ec;
  if (std::filesystem::exists(link, ec) &&
      std::filesystem::exists(ComputeHeaderPath(package), ec)) {
    std::ifstream in(link, std::ios::binary);
    std::string current((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
    if (current == wanted) {
      return false;
    }
  }
  BeginContentChange(title.title_id);
  std::filesystem::create_directories(package, ec);
  {
    std::ofstream out(link, std::ios::binary | std::ios::trunc);
    out << wanted;
    if (!out) {
      XELOGE("[shortcut] {:08X}: could not write {}", title.title_id,
             xe::path_to_utf8(link));
      return false;
    }
  }
  ContentPackageDirectory record(kernel_state()->file_system(),
                                 "\\Device\\NexiaShortcut\\", package, data,
                                 nullptr, nullptr);
  if (!title.icon.empty() && XSUCCEEDED(record.SetThumbnail(title.icon))) {
    record.Flush();
  }
  XELOGE("[shortcut] {:08X} '{}' -> {}", title.title_id, title.title_name,
         wanted);
  return true;
}

dword_result_t XamUserCreateTitlesPlayedEnumerator_entry(
    dword_t title_id, dword_t user_index, qword_t xuid, dword_t starting_index,
    dword_t game_count, lpdword_t buffer_size_ptr, lpdword_t handle_ptr) {
  if (user_index >= XUserMaxUserCount || !game_count || !buffer_size_ptr ||
      !handle_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_ERROR_FUNCTION_FAILED;
  }

  uint64_t requester_xuid = user->xuid();
  if (xuid) {
    requester_xuid = xuid;
  }

  *buffer_size_ptr = game_count * sizeof(XTitleEnumerator::XTITLE_PLAYED);

  auto e = object_ref<XTitleEnumerator>(
      new XTitleEnumerator(kernel_state(), game_count, starting_index));

  auto result =
      e->Initialize(user_index, 0xFB, 0xB0050, 0xB000B, 0, 0x28, nullptr);

  if (XFAILED(result)) {
    return result;
  }

  auto user_titles =
      kernel_state()->xam_state()->user_tracker()->GetPlayedTitles(
          requester_xuid);

  // My Games: the profile only lists titles with achievements, so everything
  // launched here (Open Recent) is added, deduplicated and alphabetised.
  if (requester_xuid == user->xuid()) {
    const size_t profile_count = user_titles.size();
    std::vector<std::pair<PlayedTitle, std::filesystem::path>> runnable;
    Emulator* emulator = kernel_state()->emulator();
    PlayedDB* played = emulator ? emulator->played_db() : nullptr;
    if (played && played->is_open()) {
      for (const PlayedTitle& title : played->GetRecent(0)) {
        if (!title.title_id || title.title_id == kDashboardID ||
            title.title_id == 0x5848085B) {
          continue;
        }
        // Xna_TitleLauncher.xex, recorded as "Indie Game" before the launcher
        // was kept out of the played list. A hosted XNA package names the game
        // it holds and stays.
        if (title.title_id == kXN_2002 && !title.is_xna) {
          continue;
        }
        std::error_code ec;
        std::filesystem::path path = title.path;
        if (!path.empty() && !std::filesystem::exists(path, ec) &&
            emulator->title_update_manager()) {
          path = emulator->title_update_manager()->RelocateContentPath(
              title.title_id, path);
        }
        if (path.empty() || !std::filesystem::exists(path, ec)) {
          continue;
        }
        runnable.emplace_back(title, path);
        auto known =
            std::ranges::find(user_titles, title.title_id, &TitleInfo::id);
        if (known != user_titles.end()) {
          if (known->title_name.empty()) {
            known->title_name = xe::to_utf16(title.title_name);
          }
          continue;
        }
        TitleInfo info{};
        info.id = title.title_id;
        info.title_name = xe::to_utf16(title.title_name);
        info.last_played =
            std::chrono::system_clock::from_time_t(title.last_run_utc);
        user_titles.push_back(std::move(info));
      }
    }
    // Removed from Open Recent with X: gone from My Games too.
    const std::unordered_set<uint32_t> hidden =
        played && played->is_open() ? played->GetHiddenTitles()
                                    : std::unordered_set<uint32_t>();
    auto is_runnable = [&runnable](uint32_t id) {
      return std::ranges::any_of(runnable, [id](const auto& entry) {
        return entry.first.title_id == id;
      });
    };
    std::vector<TitleInfo> unique_titles;
    std::unordered_map<std::string, size_t> unique_names;
    for (auto& title : user_titles) {
      if (hidden.contains(title.id) ||
          !IsListedGame(title.id, !title.title_name.empty()) ||
          std::ranges::find(unique_titles, title.id, &TitleInfo::id) !=
              unique_titles.end()) {
        continue;
      }
      const std::string name =
          xe::utf8::lower_ascii(xe::to_utf8(title.title_name));
      if (!name.empty()) {
        const auto [it, inserted] =
            unique_names.emplace(name, unique_titles.size());
        if (!inserted) {
          TitleInfo& kept = unique_titles[it->second];
          if (!is_runnable(kept.id) && is_runnable(title.id)) {
            kept = std::move(title);
          }
          continue;
        }
      }
      unique_titles.push_back(std::move(title));
    }
    std::vector<uint32_t> shortcut_titles;
    size_t shortcuts_removed = 0;
    for (const auto& [title, path] : runnable) {
      const bool listed =
          std::ranges::find(unique_titles, title.title_id, &TitleInfo::id) !=
          unique_titles.end();
      if (listed && !HasInstalledPackage(title.title_id)) {
        if (EnsureLaunchShortcut(emulator, title, path)) {
          shortcut_titles.push_back(title.title_id);
        }
      } else if (!LaunchShortcutPackage(title.title_id).empty()) {
        BeginContentChange(title.title_id);
        RemoveLaunchShortcut(title.title_id);
        EndContentChange(title.title_id, "duplicate launch shortcut removed");
        ++shortcuts_removed;
      }
    }
    std::ranges::stable_sort(
        unique_titles, [](const TitleInfo& a, const TitleInfo& b) {
          if (a.title_name.empty() != b.title_name.empty()) {
            return b.title_name.empty();
          }
          return xe::utf8::lower_ascii(xe::to_utf8(a.title_name)) <
                 xe::utf8::lower_ascii(xe::to_utf8(b.title_name));
        });
    XELOGW(
        "[mygames] titles played: {} from the profile, {} listed, {} new "
        "launch shortcut(s), {} removed",
        profile_count, unique_titles.size(), shortcut_titles.size(),
        shortcuts_removed);
    user_titles = std::move(unique_titles);
    for (const uint32_t shortcut_title : shortcut_titles) {
      EndContentChange(shortcut_title, "new launch shortcut");
    }
  }

  for (const auto& title : user_titles) {
    e->AppendItem(title);
  }

  // The dashboard's "Get User Info" pass scans the enumerated titles for a
  // specific system title (0x5848085B) and stays on the loading screen until it
  // is present. Synthesize a minimal played-title entry for it (non-zero
  // achievements/gamerscore so it survives the same filter above) so the dash
  // considers user info ready and advances to the home hub.
  {
    TitleInfo system_title{};
    system_title.title_name = u"Xbox";
    system_title.id = 0x5848085B;
    system_title.unlocked_achievements_count = 1;
    system_title.achievements_count = 1;
    system_title.title_earned_gamerscore = 1;
    system_title.gamerscore_amount = 1;
    system_title.last_played = std::chrono::system_clock::now();
    e->AppendItem(system_title);
  }

  *handle_ptr = e->handle();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserCreateTitlesPlayedEnumerator, kUserProfiles, kStub);

static bool IsGamerTileType(XTileType type) {
  switch (type) {
    case XTileType::kGamerTile:
    case XTileType::kGamerTileSmall:
    case XTileType::kLocalGamerTile:
    case XTileType::kLocalGamerTileSmall:
    case XTileType::kPersonalGamerTile:
    case XTileType::kPersonalGamerTileSmall:
    case XTileType::kAvatarGamerTile:
    case XTileType::kAvatarGamerTileSmall:
      return true;
    default:
      return false;
  }
}

// The dashboard calls this once, before it starts drawing gamer tiles, to
// ask XAM to have the pictures ready. Nothing has to be done for that here:
// XamReadTile and XamReadTileToTexture below already pull a picture from the
// profile the moment it is asked for, so there is no cache to warm.
//
// Returning success without working is also precisely what used to happen.
// With no shim registered the call landed on an undefined extern, and
// UndefinedCallExtern returns 0 - which is X_ERROR_SUCCESS - so the
// dashboard was already being told the tiles were prepared and carried on
// normally. Registering this only removes the error line from the log.
//
// No parameters are named because the real signature is not known: no SDK
// header has been found for it, and neither canary nor edge implements it.
// Naming parameters that may not exist would be a guess, and reading guest
// pointers that may not be pointers would be a risk rather than a fix.
// Ignoring the arguments is safe as observed: the log shows the dashboard
// carrying straight on past this call, so it is not blocked waiting on an
// event we would have to signal.
dword_result_t XamPrepareGamerTiles_entry() { return X_ERROR_SUCCESS; }
DECLARE_XAM_EXPORT1(XamPrepareGamerTiles, kUserProfiles, kStub);

dword_result_t XamReadTile_entry(dword_t tile_type, dword_t title_id,
                                 qword_t item_id, dword_t user_index,
                                 lpdword_t output_ptr,
                                 lpdword_t buffer_size_ptr,
                                 pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!buffer_size_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const auto type = static_cast<XTileType>(tile_type.value());
  const bool gamer_tile = IsGamerTileType(type);

  // For the gamer-tile family item_id is the XUID whose picture is wanted.
  // The dashboard asks for profiles that are not signed in, so it cannot be
  // resolved through user_index.
  uint64_t xuid = gamer_tile ? item_id.value() : 0;
  if (!xuid) {
    auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
    if (!user) {
      user = kernel_state()->xam_state()->GetUserProfileAny(item_id);
    }
    if (!user) {
      return X_ERROR_INVALID_PARAMETER;
    }
    xuid = user->xuid();
  }

  const uint32_t capacity = *buffer_size_ptr;

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    std::vector<uint8_t> from_disk;
    std::span<const uint8_t> tile =
        kernel_state()->xam_state()->user_tracker()->GetIcon(xuid, title_id,
                                                             type, item_id);

    if (tile.empty() && gamer_tile) {
      from_disk =
          kernel_state()->xam_state()->profile_manager()->GetProfileIcon(xuid,
                                                                         type);
      tile = from_disk;
    }

    if (tile.empty() && type == XTileType::kGameIcon) {
      Emulator* emulator = kernel_state()->emulator();
      PlayedDB* played = emulator ? emulator->played_db() : nullptr;
      if (played && played->is_open()) {
        for (const PlayedTitle& title : played->GetRecent(0)) {
          if (title.title_id == title_id && !title.icon.empty()) {
            from_disk = title.icon;
            tile = from_disk;
            break;
          }
        }
      }
    }

    auto result = X_ERROR_SUCCESS;

    *buffer_size_ptr = static_cast<uint32_t>(tile.size());

    if (tile.empty()) {
      result = X_ERROR_FILE_NOT_FOUND;
    } else if (!output_ptr || capacity < tile.size()) {
      result = X_ERROR_INSUFFICIENT_BUFFER;
    } else {
      memcpy(output_ptr, tile.data(), tile.size());
    }

    extended_error = X_HRESULT_FROM_WIN32(result);
    length = 0;
    return result;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamReadTile, kUserProfiles, kSketchy);

dword_result_t XamReadTileEx_entry(dword_t tile_type, dword_t game_id,
                                   qword_t item_id, dword_t offset,
                                   dword_t unk1, dword_t unk2,
                                   lpdword_t output_ptr,
                                   lpdword_t buffer_size_ptr,
                                   pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  return XamReadTile_entry(tile_type, game_id, item_id, offset, output_ptr,
                           buffer_size_ptr, overlapped_ptr);
}
DECLARE_XAM_EXPORT1(XamReadTileEx, kUserProfiles, kSketchy);

dword_result_t XamParseGamerTileKey_entry(pointer_t<X_USER_DATA> key_ptr,
                                          lpdword_t title_id_ptr,
                                          lpdword_t big_tile_id_ptr,
                                          lpdword_t small_tile_id_ptr) {
  // 584108EC uses invalid unicode size therefore ignore it.

  if (!key_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // A key that isn't a string, or isn't hex, succeeds without being parsed
  if (key_ptr->type != X_USER_DATA_TYPE::WSTRING) {
    return X_ERROR_SUCCESS;
  }

  if (!key_ptr->data.unicode.ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const char16_t* title_key_ptr =
      kernel_memory()->TranslateVirtual<const char16_t*>(
          key_ptr->data.unicode.ptr);

  std::vector<char16_t> tile_key_data(sizeof(GamerPictureKey) + 1);

  // 584109DB doesn't include the null terminator.
  xe::string_util::copy_and_swap_truncating(tile_key_data.data(), title_key_ptr,
                                            sizeof(GamerPictureKey) + 1);

  // Remove null terminator.
  tile_key_data.pop_back();

  const std::string tile_key = xe::to_utf8(tile_key_data.data());

  if (tile_key.empty()) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const bool is_valid_hex_string = std::ranges::all_of(
      tile_key, [](unsigned char c) { return std::isxdigit(c); });

  // If there's no valid key then set a default one?

  if (!is_valid_hex_string) {
    return X_ERROR_SUCCESS;
  }

  const GamerPictureKey* gamer_picture_key =
      reinterpret_cast<const GamerPictureKey*>(tile_key.data());

  if (title_id_ptr) {
    *title_id_ptr = gamer_picture_key->GetTitleId();
  }

  if (big_tile_id_ptr) {
    *big_tile_id_ptr = gamer_picture_key->GetBigTileId();
  }

  if (small_tile_id_ptr) {
    *small_tile_id_ptr = gamer_picture_key->GetSmallTileId();
  }

  if (title_id_ptr) {
    if (IsGamerPictureKeySet(*title_id_ptr)) {
      // Set default gamer picture key?
    }
  }

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamParseGamerTileKey, kUserProfiles, kImplemented);

dword_result_t XamReadTileToTextureEx_entry(
    dword_t tile_type, dword_t title_id, qword_t tile_id, dword_t user_index,
    dword_t fsmall, pointer_t<X_USER_DATA> key_ptr, lpvoid_t buffer_ptr,
    dword_t stride, dword_t tile_height, dword_t overlapped_ptr) {
  if (!buffer_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    extended_error = X_ERROR_SUCCESS;
    length = 0;

    XTileType xtile_type = static_cast<XTileType>(tile_type.value());

    // 5454084E
    size_t valid_tile_height = std::min<uint32_t>(64, tile_height);

    assert_false(tile_height > 64);

    if (fsmall) {
      valid_tile_height = std::min<uint32_t>(32, tile_height);
    }

    const size_t buffer_size = size_t(stride) * valid_tile_height;

    std::vector<uint8_t> gamerpic_icon = {};

    // 5454084E
    if (user_index == -1) {
      extended_error = X_E_NO_SUCH_USER;
      return X_ERROR_FUNCTION_FAILED;
    }

    // Local user
    if (user_index < XUserMaxUserCount) {
      auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
      if (!user) {
        // 5841091E expects failure
        extended_error = X_E_NO_SUCH_USER;
        return X_ERROR_FUNCTION_FAILED;
      }

      if (IsGamerPictureAvatar(title_id)) {
        if (fsmall) {
          xtile_type = XTileType::kAvatarGamerTileSmall;
        } else {
          xtile_type = XTileType::kAvatarGamerTile;
        }
      } else {
        // 434D0849, 584108EC
        if (fsmall) {
          xtile_type = XTileType::kGamerTileSmall;
        }
      }

      const auto tile_icon =
          kernel_state()->xam_state()->user_tracker()->GetIcon(
              user->xuid(), title_id, xtile_type, tile_id);

      if (!tile_icon.empty()) {
        gamerpic_icon.assign(tile_icon.begin(), tile_icon.end());
      } else {
        // Profile does not have a gamerpic.
      }
    } else if (user_index == XUserIndexNone) {
      // Remote user

      xe::be<uint32_t> title_id_ = 0;
      xe::be<uint32_t> big_tile_id = 0;
      xe::be<uint32_t> small_tile_id = 0;

      if (key_ptr) {
        // XamReadTileToTextureEx
        XamParseGamerTileKey_entry(key_ptr, &title_id_.value,
                                   &big_tile_id.value, &small_tile_id.value);
      } else {
        // XamReadTileToTexture
        // 534507D4 - Doesn't redirect to Ex version even with supported XAM.
        title_id_ = title_id.value();
        big_tile_id = static_cast<uint32_t>(tile_id);
      }

      const uint32_t gamerpic_id = fsmall ? small_tile_id : big_tile_id;

      if (!IsGamerPictureAvatar(title_id_) &&
          !IsGamerPictureCustom(title_id_)) {
        const auto gamerpic_data =
            kernel_state()->GetXboxLiveAPI()->GetCachedGamerpic(gamerpic_id);

        if (gamerpic_data.has_value()) {
          gamerpic_icon = gamerpic_data.value();
        } else {
          gamerpic_icon =
              kernel_state()->GetXboxLiveAPI()->DownloadGamerpicTile(
                  title_id_, gamerpic_id);

          if (!gamerpic_icon.empty()) {
            kernel_state()->GetXboxLiveAPI()->AddCachedGamerpic(gamerpic_id,
                                                                gamerpic_icon);
          }
        }
      } else {
        // We do not support avatar or custom gamerpics.
        // If remote user is local we still cannot provide gamerpic as we would
        // need to determine the user profile from the gamerpic key.
      }
    }

    std::fill_n(reinterpret_cast<uint8_t*>(buffer_ptr.host_address()),
                buffer_size, 0);

    if (gamerpic_icon.empty()) {
      std::span<uint8_t> black_texture = std::span<uint8_t>(
          reinterpret_cast<uint8_t*>(buffer_ptr.host_address()), buffer_size);

      // Create a solid black texture
      uint32_t count = 0;
      std::generate(black_texture.begin(), black_texture.end(),
                    [&count]() { return (count++ % 4 == 0) ? 0xFF : 0x00; });

      return X_ERROR_SUCCESS;
    }

    int width, height, channels;
    unsigned char* imageData = stbi_load_from_memory(
        gamerpic_icon.data(), static_cast<int>(gamerpic_icon.size()), &width,
        &height, &channels, STBI_rgb_alpha);

    const size_t icon_dimmension_size = size_t(width) * size_t(height);

    // Efficent RGBA -> ARGB conversion:
    // This moves R,G,B left by 8 bits and places A into the low byte.
    uint32_t* pixels = reinterpret_cast<uint32_t*>(imageData);

    for (size_t i = 0; i < icon_dimmension_size; i++) {
      uint32_t pixel = pixels[i];
      pixels[i] = ((pixel & 0x00FFFFFFu) << 8) | (pixel >> 24);
    }

    const size_t row_size_bytes = width * sizeof(uint32_t);
    std::vector<uint8_t> final_tile(buffer_size, 0);

    /*
     Process image rows to include stride padding

     Row (32px) = 128 Bytes
     Stride = 256 Bytes
     Padding Bytes = Stride - Row
    */
    for (int y = 0; y < height; ++y) {
      const unsigned char* src_row_start = &imageData[y * row_size_bytes];
      uint8_t* dest_row_start = final_tile.data() + (y * stride);

      memcpy(dest_row_start, src_row_start, row_size_bytes);
    }

    memcpy(buffer_ptr, final_tile.data(), buffer_size);

    stbi_image_free(imageData);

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
DECLARE_XAM_EXPORT1(XamReadTileToTextureEx, kUserProfiles, kSketchy);

dword_result_t XamReadTileToTexture_entry(dword_t tile_type, dword_t title_id,
                                          qword_t tile_id, dword_t user_index,
                                          lpvoid_t buffer_ptr, dword_t stride,
                                          dword_t tile_height,
                                          dword_t overlapped_ptr) {
  return XamReadTileToTextureEx_entry(tile_type, title_id, tile_id, user_index,
                                      false, nullptr, buffer_ptr, stride,
                                      tile_height, overlapped_ptr);
}
DECLARE_XAM_EXPORT1(XamReadTileToTexture, kUserProfiles, kSketchy);

// Alias XUserAwardGamerPicture
dword_result_t XamWriteGamerTile_entry(
    dword_t user_index, dword_t title_id, dword_t big_tile_id,
    dword_t small_tile_id, dword_t for_enumerate,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (user_index >= XUserMaxUserCount) {
    return X_ERROR_FUNCTION_FAILED;
  }

  // What is 0x10 flag?
  const uint32_t flags = (for_enumerate != 0 ? 0 : 0x10) | 1;

  const WriteTileType tile_type = static_cast<WriteTileType>((flags & 0xF));

  auto WriteGamerTileByKey = [=](uint32_t& extended_error, uint32_t& length) {
    extended_error = X_ERROR_SUCCESS;
    length = 0;

    auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
    if (!user) {
      extended_error = X_E_INVALIDARG;
      return X_ERROR_FUNCTION_FAILED;
    }

    const uint32_t content_title_id =
        title_id ? title_id.value() : kernel_state()->title_id();

    const std::string gamerpic_key =
        fmt::format("{:08x}{:08x}{:08x}", content_title_id, big_tile_id.value(),
                    small_tile_id.value());

    const std::string big_gamerpic_filename =
        fmt::format("64_{}.png", gamerpic_key);

    const std::string small_gamerpic_filename =
        fmt::format("32_{}.png", gamerpic_key);

    const std::string common_content_str = fmt::format("{:016X}", 0);
    const std::string content_type_str =
        fmt::format("{:08X}", uint32_t(XContentType::kGamerPicture));
    const std::string content_title_id_str =
        fmt::format("{:08x}", content_title_id);

    const std::filesystem::path gamer_pictures_storage_path =
        kernel_state()->emulator()->content_root() / common_content_str /
        kDashboardStringID / content_type_str / content_title_id_str;

    const std::filesystem::path big_gamerpic_path =
        gamer_pictures_storage_path / big_gamerpic_filename;

    const std::filesystem::path small_gamerpic_path =
        gamer_pictures_storage_path / small_gamerpic_filename;

    const auto gamerpic_big_png =
        kernel_state()->xam_state()->spa_info()->GetIcon(big_tile_id);

    const auto gamerpic_small_png =
        kernel_state()->xam_state()->spa_info()->GetIcon(small_tile_id);

    const std::error_code ec =
        xe::filesystem::CreateFolder(gamer_pictures_storage_path);

    FILE* big_gamerpic_file = xe::filesystem::OpenFile(big_gamerpic_path, "ab");
    FILE* small_gamerpic_file =
        xe::filesystem::OpenFile(small_gamerpic_path, "ab");

    X_RESULT result = X_ERROR_SUCCESS;

    if (ec || !big_gamerpic_file || !small_gamerpic_file) {
      extended_error = X_E_FUNCTION_FAILED;
      return X_ERROR_FUNCTION_FAILED;
    }

    fwrite(gamerpic_big_png.data(), 1, gamerpic_big_png.size(),
           big_gamerpic_file);
    fclose(big_gamerpic_file);

    fwrite(gamerpic_small_png.data(), 1, gamerpic_small_png.size(),
           small_gamerpic_file);
    fclose(small_gamerpic_file);

    XELOGI("Player: {} Unlocked Gamerpic: {}", user->name(),
           big_gamerpic_filename);

    return result;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    X_RESULT result = WriteGamerTileByKey(extended_error, length);

    return result == X_ERROR_SUCCESS ? result : extended_error;
  }

  kernel_state()->CompleteOverlappedDeferredEx(WriteGamerTileByKey,
                                               overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamWriteGamerTile, kUserProfiles, kSketchy);

// EIGHT arguments, and the last is an overlapped. The real export
// (0x816B1140) packs seven of them into a 0x20 message for app 0xFE message
// 0x00024001 and hands r10 to XMsgStartIORequestEx as the overlapped; the
// Avatar Editor's call site at 0x92207070 passes
// (pixels, w, h, w * 4, target, &size, 1, overlapped).
//
// `size_ptr` is IN capacity, OUT length: the editor allocates the target with
// exactly the value it leaves there (0x92206FE0 stores the capacity at +0x40
// and then allocates that many bytes into +0x3C), the same in/out shape
// XamReadTileEx uses.
dword_result_t XamPngEncodeEx_entry(lpvoid_t source, dword_t width,
                                    dword_t height, dword_t pitch,
                                    lpvoid_t target, lpdword_t size_ptr,
                                    dword_t flags,
                                    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  const uint32_t capacity = size_ptr ? uint32_t(*size_ptr) : 0;
  auto run = [=](uint32_t& extended_error, uint32_t& length) -> X_RESULT {
    extended_error = X_ERROR_SUCCESS;
    length = 0;
    if (!source || !target || !size_ptr || !width || !height ||
        pitch < width * 4) {
      extended_error = X_E_INVALIDARG;
      return X_ERROR_INVALID_PARAMETER;
    }
    // The surface is already RGBA in memory order, which is what stb wants, so
    // the only work is dropping the row padding when pitch exceeds the width.
    //
    // It is NOT the big-endian ARGB the avatar colour constants use, and it is
    // not BGRA either - both of those were tried and both discoloured it.
    // Measured off a real capture, undoing each candidate mapping: the face
    // comes out 109,84,42 (tan), the ground 63,112,56 (green) and the sky
    // 62,38,8 (dark orange) only when the bytes are read straight through.
    // Alpha is the LAST byte and is 0xFF everywhere.
    const uint8_t* rows = source.as<const uint8_t*>();
    std::vector<uint8_t> rgba(size_t(width) * height * 4);
    for (uint32_t y = 0; y < height; ++y) {
      std::memcpy(rgba.data() + size_t(y) * width * 4, rows + size_t(y) * pitch,
                  size_t(width) * 4);
    }
    std::vector<uint8_t> png;
    const auto sink = [](void* context, void* data, int size) {
      auto* out = static_cast<std::vector<uint8_t>*>(context);
      out->insert(out->end(), static_cast<uint8_t*>(data),
                  static_cast<uint8_t*>(data) + size);
    };
    if (!stbi_write_png_to_func(sink, &png, int(width), int(height), 4,
                                rgba.data(), int(width) * 4) ||
        png.empty()) {
      extended_error = X_E_FUNCTION_FAILED;
      return X_ERROR_FUNCTION_FAILED;
    }
    if (capacity && png.size() > capacity) {
      XELOGW("XamPngEncodeEx: {} bytes of PNG will not fit {} of buffer",
             png.size(), capacity);
      *size_ptr = static_cast<uint32_t>(png.size());
      extended_error = X_E_INSUFFICIENT_BUFFER;
      return X_ERROR_INSUFFICIENT_BUFFER;
    }
    std::memcpy(target.as<uint8_t*>(), png.data(), png.size());
    *size_ptr = static_cast<uint32_t>(png.size());
    length = static_cast<uint32_t>(png.size());
    return X_ERROR_SUCCESS;
  };

  uint32_t extended_error = 0;
  uint32_t length = 0;
  const X_RESULT result = run(extended_error, length);
  if (!overlapped_ptr) {
    return result == X_ERROR_SUCCESS ? result : extended_error;
  }
  // ENCODED INLINE, not on the deferred worker.
  //
  // This is a pure CPU encode with no I/O to wait on, and the Avatar Editor
  // does not wait either: sub_920CB378 reads the target and the length back
  // out of the request (+0x3C and +0x40) as soon as the call returns, copies
  // them, and files the result as the gamer picture. Deferring the work meant
  // it read an untouched buffer and the CAPACITY instead of a PNG - which is
  // why the picture came out as uninitialised heap, and later as "no PNG in
  // either buffer". The overlapped is still completed, so a caller that does
  // poll it finds it already done.
  kernel_state()->CompleteOverlappedImmediateEx(overlapped_ptr.guest_address(),
                                                result, extended_error, length);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamPngEncodeEx, kUserProfiles, kImplemented);

// ELEVEN arguments: r3..r10 and three stack slots, the last of which is the
// overlapped. The real export (0x81670740) reads them at caller +0x54, +0x5C
// and +0x64 and packs a 0x2C message for app 0xFB message 0x000B0037; it
// returns 997 only when that last one is non-null. Declaring five made r7 -
// which the Avatar Editor passes as zero - look like the overlapped, so the
// request was answered synchronously and never completed.
//
// The editor's call site (0x92206DF0) supplies
// (user, flags, title, 0, 0, 0, bigBuf, bigSize, smallBuf, smallSize,
// &request[8]). Big before small is the order this whole family uses -
// XamWriteGamerTile takes `big_tile_id, small_tile_id` and every XTileType
// comes as {kGamerTile, kGamerTileSmall}.
//
// `flags` is the same word XamWriteGamerTile builds: the low nibble is a
// WriteTileType and 0x10 means "not for enumeration". The editor sends 0x12,
// so a gamer picture saved from the photo booth is a Personal tile.
dword_result_t XamWriteGamerTileEx_entry(
    dword_t user_index, dword_t flags, dword_t title_id, dword_t unk4,
    dword_t unk5, dword_t unk6, lpvoid_t big_ptr, dword_t big_size,
    lpvoid_t small_ptr, dword_t small_size,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  auto run = [=](uint32_t& extended_error, uint32_t& length) -> X_RESULT {
    extended_error = X_ERROR_SUCCESS;
    length = 0;
    if (user_index >= XUserMaxUserCount) {
      extended_error = X_E_INVALIDARG;
      return X_ERROR_INVALID_PARAMETER;
    }
    auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
    if (!user) {
      extended_error = X_E_NO_SUCH_USER;
      return X_ERROR_FUNCTION_FAILED;
    }
    const WriteTileType tile_type = static_cast<WriteTileType>(flags & 0xF);
    if (tile_type != WriteTileType::Personal &&
        tile_type != WriteTileType::Tile) {
      XELOGW("XamWriteGamerTileEx: flags {:08X} names no tile type",
             uint32_t(flags));
      extended_error = X_E_INVALIDARG;
      return X_ERROR_INVALID_PARAMETER;
    }

    // NOT named `small`: <rpcndr.h> defines that as `char`.
    // The buffers already hold FINISHED PNGs, and the sizes are the buffers'
    // CAPACITY, not the encoded length.
    //
    // The editor's chain is: XamPngEncodeEx (called from 0x92207070) encodes
    // the avatar snapshot into its request's +0x3C with the length at +0x40;
    // sub_92207058 hands that pair back; sub_920CB378 copies it and files it
    // by kind - 7 is the 64, anything else the 32 - and sub_92207200 copies
    // both into the task this export is handed. So nothing here encodes
    // anything: it stores what it was given, and only as far as the PNG
    // actually runs, because the rest of the buffer is slack.
    const auto png_length = [](const uint8_t* data,
                               uint32_t capacity) -> uint32_t {
      static constexpr uint8_t kSignature[8] = {0x89, 0x50, 0x4E, 0x47,
                                                0x0D, 0x0A, 0x1A, 0x0A};
      if (!data || capacity < sizeof(kSignature) + 12 ||
          std::memcmp(data, kSignature, sizeof(kSignature)) != 0) {
        return 0;
      }
      // Walk the chunks to IEND: length(4) + type(4) + data + crc(4) each.
      uint32_t at = uint32_t(sizeof(kSignature));
      while (uint64_t(at) + 12 <= capacity) {
        const uint32_t length =
            (uint32_t(data[at]) << 24) | (uint32_t(data[at + 1]) << 16) |
            (uint32_t(data[at + 2]) << 8) | uint32_t(data[at + 3]);
        const bool end = std::memcmp(data + at + 4, "IEND", 4) == 0;
        if (uint64_t(at) + 12 + length > capacity) {
          return 0;
        }
        at += 12 + length;
        if (end) {
          return at;
        }
      }
      return 0;
    };

    const bool personal = tile_type == WriteTileType::Personal;
    auto* tracker = kernel_state()->xam_state()->user_tracker();
    // Both tile types land on kGamerTile: "Personal" is not a storage slot
    // here - LoadProfileIcons never reads pp_*.png back, and GetProfileIcon
    // folds kPersonalGamerTile onto kGamerTile for every reader.
    const auto store = [&](lpvoid_t buffer, uint32_t capacity,
                           XTileType tile) -> uint32_t {
      if (!buffer) {
        return 0;
      }
      const uint8_t* data = buffer.as<const uint8_t*>();
      const uint32_t length = png_length(data, capacity);
      if (!length ||
          !tracker->WriteUserTile(user->xuid(), tile, {data, length})) {
        return 0;
      }
      return length;
    };

    const uint32_t wrote_big = store(big_ptr, big_size, XTileType::kGamerTile);
    const uint32_t wrote_small =
        store(small_ptr, small_size, XTileType::kGamerTileSmall);
    if (!wrote_big && !wrote_small) {
      XELOGW(
          "XamWriteGamerTileEx: no PNG in either buffer ({:08X}+{:X} and "
          "{:08X}+{:X})",
          big_ptr.guest_address(), uint32_t(big_size),
          small_ptr.guest_address(), uint32_t(small_size));
      extended_error = X_E_INVALIDARG;
      return X_ERROR_INVALID_PARAMETER;
    }
    XELOGI(
        "XamWriteGamerTileEx: {} saved a {} gamer picture for title {:08X} "
        "({} and {} bytes of PNG)",
        user->name(), personal ? "personal" : "public", uint32_t(title_id),
        wrote_big, wrote_small);
    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    const X_RESULT result = run(extended_error, length);
    return result == X_ERROR_SUCCESS ? result : extended_error;
  }
  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamWriteGamerTileEx, kUserProfiles, kImplemented);

dword_result_t XamSessionCreateHandle_entry(lpdword_t handle_ptr) {
  auto e = object_ref<XSession>(new XSession(kernel_state()));
  auto result = (uint32_t)e->Initialize();
  if (XFAILED(result)) {
    return result;
  }

  *handle_ptr = e->handle();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamSessionCreateHandle, kUserProfiles, kImplemented);

dword_result_t XamSessionRefObjByHandle_entry(dword_t handle,
                                              lpdword_t obj_ptr) {
  auto object = kernel_state()->object_table()->LookupObject<XSession>(handle);
  if (!object) {
    return X_STATUS_INVALID_HANDLE;
  }

  object->RetainHandle();

  *obj_ptr = (uint32_t)object->guest_object();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamSessionRefObjByHandle, kUserProfiles, kImplemented);

dword_result_t XamUserIsUnsafeProgrammingAllowed_entry(dword_t user_index,
                                                       dword_t pc_check,
                                                       lpdword_t result_ptr) {
  if (!result_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (user_index != XUserIndexAny && user_index >= XUserMaxUserCount) {
    return X_ERROR_INVALID_PARAMETER;
  }
  // ExGetXConfigSetting(3,0xf,&pc_flags,1,*size_out);
  // uint32_t result = XamUserCheckPrivilege_entry(
  //     user_index, XPRIVILEGE_UNSAFE_PROGRAMMING, result_ptr);

  *result_ptr = 1;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserIsUnsafeProgrammingAllowed, kUserProfiles, kStub);

dword_result_t XamUserGetSubscriptionType_entry(
    dword_t user_index, lpdword_t subscription_length_ptr,
    lpdword_t subscription_payment_ptr) {
  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!subscription_length_ptr || !subscription_payment_ptr) {
    return X_E_INVALIDARG;
  }

  const auto user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  if (!user_profile) {
    return X_E_NO_SUCH_USER;
  }

  const auto [subscription_period, subscription_payment] =
      kernel_state()->xam_state()->user_tracker()->GetUserSubscriptionData(
          user_profile);

  *subscription_length_ptr = subscription_period;
  *subscription_payment_ptr = subscription_payment;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetSubscriptionType, kUserProfiles, kImplemented);

dword_result_t XamUserGetCachedUserFlags_entry(dword_t user_index) {
  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return 0;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  return user_profile->GetCachedFlags();
}
DECLARE_XAM_EXPORT1(XamUserGetCachedUserFlags, kUserProfiles, kImplemented);

dword_result_t XamUserGetUserFlags_entry(dword_t user_index) {
  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return 0;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  return user_profile->GetUserFlags();
}
DECLARE_XAM_EXPORT1(XamUserGetUserFlags, kUserProfiles, kImplemented);

dword_result_t XamUserGetUserFlagsFromXUID_entry(qword_t xuid) {
  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfileAny(xuid);
  if (!user_profile) {
    return 0;
  }

  return user_profile->GetUserFlags();
}
DECLARE_XAM_EXPORT1(XamUserGetUserFlagsFromXUID, kUserProfiles, kImplemented);

// A profile without a language or country, like an offline one, gets the
// console's setting.
dword_result_t XamUserGetOnlineLanguageFromXUID_entry(qword_t xuid) {
  const auto& user = kernel_state()->xam_state()->GetUserProfileAny(xuid);
  if (!user || !user->GetLanguage()) {
    return kernel_state()->xconfig()->ReadSetting<uint32_t>(
        XCONFIG_USER_CATEGORY, XCONFIG_USER_LANGUAGE);
  }
  return user->GetLanguage();
}
DECLARE_XAM_EXPORT1(XamUserGetOnlineLanguageFromXUID, kUserProfiles,
                    kImplemented);

dword_result_t XamUserGetOnlineCountryFromXUID_entry(qword_t xuid) {
  const auto& user = kernel_state()->xam_state()->GetUserProfileAny(xuid);
  if (!user || !user->GetCountry()) {
    return kernel_state()->xconfig()->ReadSetting<uint8_t>(
        XCONFIG_USER_CATEGORY, XCONFIG_USER_COUNTRY);
  }
  return user->GetCountry();
}
DECLARE_XAM_EXPORT1(XamUserGetOnlineCountryFromXUID, kUserProfiles,
                    kImplemented);

dword_result_t XamUserIsParentalControlled_entry(dword_t user_index) {
  /* Notes:
      - if (data_address < 1 || XamExecutingOnBehalfOfTitle == 0 || title id ==
     kDashboardID || user_type != offline) (type mask used in XamUserGetXUID) go
     forward else return false
  */
  const auto& user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user || !user->IsParentalControlled()) {
    return false;
  }
  return true;
}
DECLARE_XAM_EXPORT1(XamUserIsParentalControlled, kUserProfiles, kImplemented);

dword_result_t XamUserIsGuest_entry(dword_t user_index) {
  if (user_index >= XUserMaxUserCount) {
    return false;
  }

  return false;
}
DECLARE_XAM_EXPORT1(XamUserIsGuest, kUserProfiles, kStub);

dword_result_t XamUserCreateStatsEnumerator_entry(
    dword_t title_id, dword_t enumerator_type, qword_t pivot_user,
    dword_t num_rows, dword_t num_stats_specs,
    pointer_t<X_USER_STATS_SPEC> stats_ptr, lpdword_t buffer_size_ptr,
    lpdword_t handle_ptr) {
  assert_false(enumerator_type > X_STATS_ENUMERATOR_TYPE::BY_RATING);

  const uint32_t title_id_ =
      title_id ? title_id.value() : kernel_state()->title_id();

  if (!handle_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  *handle_ptr = 0;

  if (!buffer_size_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  *buffer_size_ptr = 0;

  if (!pivot_user || !stats_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!num_rows || num_rows > X_STATS_MAX_ROW_COUNT) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!num_stats_specs) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (enumerator_type > X_STATS_ENUMERATOR_TYPE::BY_RATING) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const X_STATS_ENUMERATOR_TYPE type =
      static_cast<X_STATS_ENUMERATOR_TYPE>(enumerator_type.value());

  uint64_t xuid = 0;
  uint32_t start_rank = 0;
  uint64_t start_i64rating = 0;

  switch (type) {
    case X_STATS_ENUMERATOR_TYPE::XUID: {
      xuid = pivot_user;
      XELOGI("StatsEnumeratorByXUID: {:016X}", xuid);
    } break;
    case X_STATS_ENUMERATOR_TYPE::RANK: {
      // 58410826 expects row ranks to start at rank_start.
      start_rank = pivot_user & 0xFFFF;
      XELOGI("StatsEnumeratorByRank at rank start {}", start_rank);
    } break;
    case X_STATS_ENUMERATOR_TYPE::RANK_PER_SPEC: {
      start_rank = pivot_user & 0xFFFF;
      XELOGI("StatsEnumeratorByRankPreSpec");
    } break;
    case X_STATS_ENUMERATOR_TYPE::BY_RATING: {
      start_i64rating = pivot_user;
      XELOGI("StatsEnumeratorByRating at i64Rating of {:016X}",
             start_i64rating);
    } break;
  }

  const uint32_t rows = num_rows;
  const uint32_t extra_column_data = 4;  // Why extra 4 bytes per column?
  const uint32_t column_size = sizeof(X_USER_STATS_COLUMN) + extra_column_data;

  uint32_t buffer_size = num_stats_specs * (sizeof(X_USER_STATS_ROW) * rows +
                                            sizeof(X_USER_STATS_VIEW)) +
                         sizeof(X_USER_STATS_READ_RESULTS);

  const X_USER_STATS_SPEC* stat_specs_ptr = stats_ptr;

  for (size_t view_index = 0; view_index < num_stats_specs; view_index++) {
    const X_USER_STATS_SPEC& stat_spec_ptr = stat_specs_ptr[view_index];
    const uint32_t columns_count = stat_spec_ptr.num_column_ids;

    buffer_size += column_size * rows * columns_count;
  }

  auto e = object_ref<XStaticUntypedEnumerator>(
      new XStaticUntypedEnumerator(kernel_state(), 1, buffer_size));

  const X_STATUS result =
      e->Initialize(XUserIndexNone, 0xFB, 0xB0023, 0xB0024, 0);

  if (XFAILED(result)) {
    return result;
  }

  // Do not add result to enumerator if we don't have any results.
  // If we're not connected to Xbox-Live then we cannot retrieve results.
  if (cvars::network_mode != NETWORK_MODE::XBOXLIVE) {
    *buffer_size_ptr = buffer_size;
    *handle_ptr = e->handle();
    return X_ERROR_SUCCESS;
  }

  uint64_t pivot = start_rank;
  if (type == X_STATS_ENUMERATOR_TYPE::XUID) {
    pivot = xuid;
  } else if (type == X_STATS_ENUMERATOR_TYPE::BY_RATING) {
    pivot = start_i64rating;
  }

  const uint32_t specs_count = num_stats_specs;
  const auto leaderboards =
      kernel_state()->GetXboxLiveAPI()->LeaderboardsEnumerate(
          title_id_, type, pivot, rows, std::span(stat_specs_ptr, specs_count));

  X_USER_STATS_READ_RESULTS results = leaderboards->GetReadStatsResults();

  // 4E4D07D1 expects result to create session.
  // 4B5607E8 expects view id otherwise crashes.
  if (!results.views_ptr || results.num_views != specs_count) {
    const uint32_t views_address = kernel_memory()->SystemHeapAlloc(
        sizeof(X_USER_STATS_VIEW) * specs_count);
    X_USER_STATS_VIEW* views_ptr =
        kernel_memory()->TranslateVirtual<X_USER_STATS_VIEW*>(views_address);

    for (uint32_t view_index = 0; view_index < specs_count; view_index++) {
      views_ptr[view_index].view_id = stat_specs_ptr[view_index].view_id;
      views_ptr[view_index].total_view_rows = 0;
      views_ptr[view_index].num_rows = 0;
      views_ptr[view_index].rows_ptr = 0;
    }

    results.num_views = specs_count;
    results.views_ptr = views_address;
  }

  uint8_t* results_out_ptr = reinterpret_cast<uint8_t*>(e->AppendItem());

  std::memset(results_out_ptr, 0, buffer_size);
  std::memcpy(results_out_ptr, &results, sizeof(results));

  *buffer_size_ptr = buffer_size;

  *handle_ptr = e->handle();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserCreateStatsEnumerator, kUserProfiles, kSketchy);

dword_result_t XamUserGetUserTenure_entry(
    dword_t user_index, lpdword_t tenure_level_ptr, lpdword_t milestone_ptr,
    lpqword_t milestone_date_ptr, pointer_t<XAM_OVERLAPPED> overlap_ptr) {
  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  if (const auto setting =
          kernel_state()->xam_state()->user_tracker()->GetSetting(
              user_profile, kDashboardID,
              static_cast<uint32_t>(UserSettingId::XPROFILE_TENURE_LEVEL))) {
    *tenure_level_ptr = std::get<int32_t>(setting->get_host_data());
  }

  if (const auto setting =
          kernel_state()->xam_state()->user_tracker()->GetSetting(
              user_profile, kDashboardID,
              static_cast<uint32_t>(
                  UserSettingId::XPROFILE_TENURE_MILESTONE))) {
    *milestone_ptr = std::get<int32_t>(setting->get_host_data());
  }

  if (const auto setting =
          kernel_state()->xam_state()->user_tracker()->GetSetting(
              user_profile, kDashboardID,
              static_cast<uint32_t>(
                  UserSettingId::XPROFILE_TENURE_NEXT_MILESTONE_DATE))) {
    *milestone_date_ptr = std::get<int64_t>(setting->get_host_data());
  }

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetUserTenure, kUserProfiles, kImplemented);

using LogonXuids = std::array<uint64_t, XUserMaxUserCount>;

static void ApplyUserLogon(const LogonXuids& xuids, uint32_t flags) {
  constexpr uint32_t kAdd = static_cast<uint32_t>(UserLogonFlags::AddUser);
  constexpr uint32_t kRemove =
      static_cast<uint32_t>(UserLogonFlags::RemoveUser);
  constexpr uint32_t kMachineOnly =
      static_cast<uint32_t>(UserLogonFlags::AllowMachineAccountOnly);

  auto* profile_manager = kernel_state()->xam_state()->profile_manager();
  bool changed = false;

  const auto holds = [&](uint8_t slot, uint64_t xuid) {
    const auto* profile = profile_manager->GetProfile(slot);
    return profile &&
           (profile->xuid() == xuid || profile->GetLogonXUID() == xuid);
  };
  bool signed_in = false;
  const auto sign_out = [&](uint8_t slot) {
    if (profile_manager->GetProfile(slot)) {
      profile_manager->Logout(slot, false);
      changed = true;
    }
  };
  const auto sign_in = [&](uint8_t slot, uint64_t xuid) {
    if (holds(slot, xuid)) {
      return;
    }
    if (!profile_manager->GetAccount(xuid)) {
      XELOGE("XamUserLogon: no profile {:016X} on this console", xuid);
      return;
    }
    sign_out(slot);
    profile_manager->Login(xuid, slot, false);
    if (holds(slot, xuid)) {
      changed = true;
      signed_in = true;
    } else {
      XELOGE("XamUserLogon: could not sign {:016X} in to slot {}", xuid, slot);
    }
  };

  if (flags & kRemove) {
    for (const uint64_t xuid : xuids) {
      if (!xuid) {
        continue;
      }
      const uint8_t slot =
          kernel_state()->xam_state()->GetUserIndexAssignedToProfileFromXUID(
              xuid);
      if (slot < XUserMaxUserCount) {
        sign_out(slot);
      }
    }
  } else {
    const bool names_nobody =
        std::ranges::all_of(xuids, [](uint64_t xuid) { return !xuid; });
    const bool replaces_all =
        !(flags & kAdd) && !(names_nobody && (flags & kMachineOnly));
    if (replaces_all) {
      for (uint8_t slot = 0; slot < XUserMaxUserCount; ++slot) {
        if (!xuids[slot] || !holds(slot, xuids[slot])) {
          sign_out(slot);
        }
      }
    }
    for (uint8_t slot = 0; slot < XUserMaxUserCount; ++slot) {
      if (xuids[slot]) {
        sign_in(slot, xuids[slot]);
      }
    }
  }

  if (changed) {
    kernel_state()->BroadcastNotification(
        kXNotificationSystemSignInChanged,
        profile_manager->GetUsedUserSlots().to_ulong());
  }
  if (signed_in) {
    profile_manager->ConnectSignedInUser();
  }
}

static X_RESULT StartUserLogon(const LogonXuids& xuids, uint32_t flags,
                               uint32_t overlapped_ptr) {
  if (flags & static_cast<uint32_t>(UserLogonFlags::InvalidFlag)) {
    return X_E_INVALIDARG;
  }

  auto run = [xuids, flags](uint32_t& extended_error,
                            uint32_t& length) -> X_RESULT {
    ApplyUserLogon(xuids, flags);
    extended_error = X_ERROR_SUCCESS;
    length = 0;
    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }
  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}

dword_result_t XamUserLogon_entry(lpqword_t xuids_ptr, dword_t flags,
                                  pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!xuids_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  LogonXuids xuids = {};
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    xuids[i] = xuids_ptr[i];
  }
  if (kernel_state()->title_id() == kXefuID) {
    if (overlapped_ptr) {
      kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                  X_ERROR_SUCCESS);
      return X_ERROR_IO_PENDING;
    }
    return X_ERROR_SUCCESS;
  }
  return StartUserLogon(xuids, flags, overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamUserLogon, kUserProfiles, kImplemented);

dword_result_t XamUserLogonEx_entry(pointer_t<X_PROFILEENUMRESULT> profile_ptr,
                                    dword_t flags,
                                    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!profile_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const auto* profiles =
      kernel_memory()->TranslateVirtual<const X_PROFILEENUMRESULT*>(
          profile_ptr.guest_address());
  LogonXuids xuids = {};
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    xuids[i] = profiles[i].xuid_offline;
  }
  return StartUserLogon(xuids, flags, overlapped_ptr.guest_address());
}
DECLARE_XAM_EXPORT1(XamUserLogonEx, kUserProfiles, kImplemented);

dword_result_t XamAreMixedAccountsSignedIn_entry() {
  bool has_live = false;
  bool has_local = false;
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    if (const auto* profile = kernel_state()->xam_state()->GetUserProfile(i)) {
      (profile->IsLiveEnabled() ? has_live : has_local) = true;
    }
  }
  return has_live && has_local;
}
DECLARE_XAM_EXPORT1(XamAreMixedAccountsSignedIn, kUserProfiles, kImplemented);

dword_result_t XamUserGetUsersMissingAvatars_entry(
    lpdword_t user_mask_ptr, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (user_mask_ptr) {
    *user_mask_ptr = 0;
  }
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetUsersMissingAvatars, kUserProfiles, kStub);

dword_result_t XamGetUserNeedTFA_entry(dword_t user_index, lpdword_t error_ptr,
                                       lpdword_t needed_ptr) {
  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }
  if (!error_ptr || !needed_ptr) {
    return 0x80004003;
  }
  *error_ptr = 0;
  *needed_ptr = 0;
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamGetUserNeedTFA, kUserProfiles, kStub);

dword_result_t XamSetUserNeedTFA_entry(dword_t user_index, dword_t error,
                                       dword_t needed) {
  return user_index < XUserMaxUserCount ? X_ERROR_SUCCESS : X_E_INVALIDARG;
}
DECLARE_XAM_EXPORT1(XamSetUserNeedTFA, kUserProfiles, kStub);

dword_result_t XamGetUserPresetWindowsLiveCreds_entry(
    dword_t user_index, qword_t xuid, lpvoid_t email_ptr, dword_t email_length,
    lpvoid_t password_ptr, dword_t password_length) {
  return X_E_NO_SUCH_USER;
}
DECLARE_XAM_EXPORT1(XamGetUserPresetWindowsLiveCreds, kUserProfiles, kStub);

dword_result_t XamSetUserPresetWindowsLiveCreds_entry(dword_t user_index,
                                                      qword_t xuid,
                                                      lpvoid_t email_ptr,
                                                      lpvoid_t password_ptr) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamSetUserPresetWindowsLiveCreds, kUserProfiles, kStub);

dword_result_t XamIsDataCenterMode_entry() { return 0; }
DECLARE_XAM_EXPORT1(XamIsDataCenterMode, kNone, kImplemented);

// THREE arguments, and the third is an overlapped. The real export memsets a
// 0x3EC message, copies the caller's 0x3E8 manifest in behind a leading user
// index, and hands it to app 0xFB message 0xB0074; the Avatar Editor's
// sub_920CBD18 passes an overlapped and treats 0 and ERROR_IO_PENDING alike,
// which is only true because the completion carries the real answer.
// Declaring no parameters left whatever was in r3..r5 as the result and never
// completed anything.
X_HRESULT_result_t XamUserValidateAvatarManifest_entry(
    dword_t user_index, lpvoid_t manifest_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  X_RESULT result = X_ERROR_SUCCESS;
  // ParseManifest's out parameter is NOT optional - it ends in an
  // unconditional `*out = description`, so passing null writes through null.
  // That is what faulted the moment the editor validated a manifest.
  xna::avatar::Description parsed;
  if (!manifest_ptr) {
    result = X_ERROR_INVALID_PARAMETER;
  } else if (!xna::avatar::ParseManifest(
                 xna::XnaAvatarCatalog(), manifest_ptr.as<const uint8_t*>(),
                 xna::avatar::kManifestBytes, &parsed)) {
    // The console validates against the catalogue it has. A manifest we cannot
    // parse is one the avatar pipeline would choke on later, and the caller's
    // remedy - fall back to a default avatar - is the right one.
    result = X_ERROR_INVALID_PARAMETER;
  }
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr, result);
    return X_ERROR_IO_PENDING;
  }
  return result;
}
DECLARE_XAM_EXPORT1(XamUserValidateAvatarManifest, kUserProfiles, kImplemented);

dword_result_t XamUserGetUserIndexMask_entry(dword_t flags) {
  uint32_t mask = 0;
  for (uint32_t user_index = 0; user_index < XUserMaxUserCount; ++user_index) {
    if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
      continue;
    }
    const auto& user_profile =
        kernel_state()->xam_state()->GetUserProfile(user_index);
    uint32_t state = 1;
    if (user_profile->signin_state() == X_USER_SIGNIN_STATE::SignedInToLive) {
      state |= 2;
    }
    if ((state & flags) == flags) {
      mask |= 1u << user_index;
    }
  }
  return mask;
}
DECLARE_XAM_EXPORT1(XamUserGetUserIndexMask, kUserProfiles, kImplemented);

dword_result_t XamPngDecode_entry(lpvoid_t png_ptr, dword_t png_size,
                                  lpvoid_t output_ptr, dword_t output_size,
                                  dword_t unknown5, dword_t unknown6,
                                  pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (unknown5 || unknown6) {
    XELOGW("XamPngDecode: unhandled arguments {:08X} {:08X}",
           uint32_t(unknown5), uint32_t(unknown6));
  }
  X_HRESULT result = X_E_INVALIDARG;
  if (png_ptr && png_size && output_ptr && output_size) {
    int width = 0;
    int height = 0;
    int channels = 0;
    uint8_t* pixels = stbi_load_from_memory(
        reinterpret_cast<const uint8_t*>(png_ptr.host_address()),
        static_cast<int>(uint32_t(png_size)), &width, &height, &channels,
        STBI_rgb_alpha);
    if (!pixels) {
      XELOGW("XamPngDecode: {} bytes did not decode ({})", uint32_t(png_size),
             stbi_failure_reason());
      result = X_E_FAIL;
    } else {
      const size_t count = size_t(width) * size_t(height);
      if (count * 4 > output_size) {
        XELOGW("XamPngDecode: {}x{} needs {} bytes, buffer is {}", width,
               height, count * 4, uint32_t(output_size));
        result = X_E_INSUFFICIENT_BUFFER;
      } else {
        uint8_t* out = reinterpret_cast<uint8_t*>(output_ptr.host_address());
        for (size_t i = 0; i < count; ++i) {
          out[i * 4 + 0] = pixels[i * 4 + 3];
          out[i * 4 + 1] = pixels[i * 4 + 0];
          out[i * 4 + 2] = pixels[i * 4 + 1];
          out[i * 4 + 3] = pixels[i * 4 + 2];
        }
        result = X_E_SUCCESS;
      }
      stbi_image_free(pixels);
    }
  }
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr, result);
    return X_ERROR_IO_PENDING;
  }
  return result;
}
DECLARE_XAM_EXPORT1(XamPngDecode, kNone, kImplemented);

dword_result_t XamUserFlushLogonQueue_entry(
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserFlushLogonQueue, kUserProfiles, kImplemented);

dword_result_t XamUserReadUserPreference_entry(
    dword_t user_index, dword_t preference, lpdword_t value_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (user_index >= XUserMaxUserCount || !value_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  *value_ptr = 0;
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserReadUserPreference, kUserProfiles, kStub);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(User);
