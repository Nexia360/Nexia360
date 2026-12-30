/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// clang-format off
// platform.h FIRST: it defines NOMINMAX, and curl.h drags in windows.h whose
// min/max macros break std::numeric_limits<>::max() in math.h.
#include "xenia/base/platform.h"
#include "third_party/libcurl/include/curl/curl.h"
// clang-format on

#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/string_util.h"
#include "xenia/base/system.h"
#include "xenia/base/threading.h"
#include "xenia/base/utf8.h"
#include "xenia/config.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/app_manager.h"
#include "xenia/kernel/xam/xam.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xam_ui_new.h"
#include "xenia/kernel/xam/xam_uri.h"
#include "xenia/kernel/xam/xui_assets.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_error.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_memory.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_modules.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_threading.h"
#include "xenia/kernel/xconfig.h"
#include "xenia/kernel/xenumerator.h"
#include "xenia/kernel/xthread.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/imgui_host_notification.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app_context.h"
#include "xenia/vfs/devices/disc_image_device.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/devices/host_path_entry.h"
#include "xenia/xbox.h"

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/fmt/include/fmt/xchar.h"

DEFINE_bool(title_switch_in_process, true,
            "Switch titles inside the running emulator when a title launches "
            "another one, instead of restarting the emulator.",
            "General");

DEFINE_int32(avpack, 8,
             "Video modes\n"
             " 0 = PAL-60 Component (SD)\n"
             " 1 = Unused\n"
             " 2 = PAL-60 SCART\n"
             " 3 = 480p Component (HD)\n"
             " 4 = HDMI+A\n"
             " 5 = PAL-60 Composite/S-Video\n"
             " 6 = VGA\n"
             " 7 = TV PAL-60\n"
             " 8 = HDMI (default)",
             "Video");
// Must sit out here with the others: a DEFINE_ inside namespace xe::kernel::xam
// opens xe::kernel::xam::cvars, which then HIDES the file-scope ::cvars and
// breaks every other cvar this file reads.
DEFINE_bool(dash_module_fetch, true,
            "Fetch a dashboard module the console asks for and does not have "
            "from the configured hub, caching it in the Dashboard folder.",
            "Kernel");

DEFINE_bool(staging_mode, 0,
            "Enables preview mode in dashboards to render debug information.",
            "Kernel");

namespace xe {
namespace kernel {
namespace xam {

// https://github.com/tpn/winsdk-10/blob/master/Include/10.0.14393.0/km/wdm.h#L15539
typedef enum _MODE { KernelMode, UserMode, MaximumMode } MODE;

dword_result_t XamFeatureEnabled_entry(qword_t feature_bit) {
  const std::bitset<36> feature(0x40ffffffff);
  if (feature.test(feature_bit)) {
    return 1;
  }
  return 0;
}
DECLARE_XAM_EXPORT1(XamFeatureEnabled, kNone, kImplemented);

dword_result_t XamGetStagingMode_entry() { return cvars::staging_mode; }

dword_result_t XamGetDefaultImage_entry(dword_t index, lpdword_t image_ptr,
                                        lpdword_t image_size_ptr) {
  if (index >= 3) {
    return X_E_INVALIDARG;
  }
  if (image_ptr) {
    *image_ptr = 0;
  }
  if (image_size_ptr) {
    *image_size_ptr = 0;
  }
  return X_E_FAIL;
}
DECLARE_XAM_EXPORT1(XamGetDefaultImage, kNone, kStub);
DECLARE_XAM_EXPORT1(XamGetStagingMode, kNone, kStub);

dword_result_t XamLogLocalizationEtx_entry(dword_t event_id,
                                           lpvoid_t event_data) {
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamLogLocalizationEtx, kNone, kStub);

dword_result_t XamGetOnlineSchema_entry() {
  // Swap in the build-matched schema from the hub the first time the guest asks
  // for it (by now the title is loaded, so its build is known, and the network
  // is up). Falls back to the embedded schema on any failure.
  kernel_state()->xam_state()->EnsureOnlineSchema();
  return kernel_state()->xam_state()->GetOnlineSchemaAddress();
}
DECLARE_XAM_EXPORT1(XamGetOnlineSchema, kNone, kImplemented);

static std::string CurrentUserUriSegment() {
  // Both IsUserSignedIn and GetUserProfile are overloaded on user index and
  // XUID, so the index has to be typed or the call is ambiguous.
  auto* xam_state = kernel_state()->xam_state();
  const uint32_t user_index = 0;
  if (!xam_state || !xam_state->IsUserSignedIn(user_index)) {
    return {};
  }
  const auto profile = xam_state->GetUserProfile(user_index);
  if (!profile) {
    return {};
  }
  const uint64_t online_xuid = profile->GetOnlineXUID();
  if (!online_xuid) {
    return {};
  }
  return fmt::format("/u/{:016X}", online_xuid);
}

// Central table for the "query" Live hive (XamQueryLiveHive{A,W}). Both the
// ANSI and wide entry points resolve names through here so they stay in sync.
// Returns true when the key is known (its value may be intentionally empty),
// false when unknown. Nexia serves all Xbox Manifest (XMan) / Epix Live content
// from Nexia360Hub, so those URIs point at the hub's /Dash route -- the dash
// itself has no socket code, so our HLE xam is what ultimately fetches them.
static bool QueryLiveHiveValue(const std::string& name, std::string& value) {
  // Host of the configured hub (api_address), trailing slash trimmed so xam can
  // append the service path. Deriving from api_address (instead of hardcoding
  // nexia360hub.com) means pointing the build at a LOCAL hub reroutes every
  // Live/Dash URL with no rebuild -- required for testing against a local NWS
  // while production transport stays up.
  std::string host = XLiveAPI::GetApiAddress();
  if (!host.empty() && host.back() == '/') {
    host.pop_back();
  }

  // Xbox LIVE service host keys: xam builds each service URL as
  // {LiveHive:<Key>}/<path>; returning the hub host here is the native "use OUR
  // endpoint" (no DNS redirect). The hub implements the REST paths (see
  // dash-live-services).
  static const std::unordered_set<std::string> kHostKeys = {
      "LiveServiceUrl.progress",   "LiveServiceUrl.profile",
      "LiveServiceUrl.presence",   "LiveServiceUrl.modernPresence",
      "LiveServiceUrl.savedgames", "LiveServiceUrl.roamingprofile",
      "LiveServiceUrl.commerce",   "LiveServiceUrl.fitness",
      "LiveServiceUrl.settings",   "SearchDataURL",
      "XboxXPassportUriRoot",      "XboxMediaFeedbackUriRoot",
      "XboxMediaRatingsUriRoot",   "AvatarAssetUriRoot",
      "AvatarPictureUriRoot",      "StoragePictureUriRoot"};
  if (kHostKeys.count(name)) {
    value = host;
    return true;
  }
  // Xbox Manifest (XMan) / Epix Live content -- host + our /Dash routes.
  const std::string user_root = host + "/Dash" + CurrentUserUriSegment();
  if (name == "EpixXManUriRoot") {
    value = user_root;
    return true;
  }
  if (name == "EpixXManPreviewUriRoot") {
    value = user_root + "/xman/preview";
    return true;
  }
  if (name == "GameImageAssetUriRoot") {
    value = user_root + "/images";
    return true;
  }

  static const std::unordered_map<std::string, std::string> kHive = {
      {"SearchKillSwitch", ""},
      {"SearchOnlineRecUnavailableLocales", ""},
      {"SearchUnavailableLocales", ""},
      {"SearchSpeechURL", "https://ssl.bing.com/speechreco/xbox/query"},
      {"DisplayCurrencyBalanceOnDash", "1"},
      {"TFAEnabled", "1"},
      {"CatalogUriRoot", "http://catalog.xboxlive.com"},
      {"CatalogCDNUriRoot", "http://catalog-cdn.xboxlive.com"},
      {"CatalogCDNUriPort", "80"},
      {"NielsenSoundEnabled", "1"},
      {"OobeComplete", "1"},
      {"EpixXManManifestUriPath", "/xman/manifest/"},
      {"EpixFailSafeEnabled", "0"},
      {"EpixShallowEnabled", "1"},
      {"EpixPollFrequencyInMinutes", "1"},
      {"EpixBusyWatchDogInSeconds", "30"},
      {"EpixReportingEnabled", "0"},
  };
  auto it = kHive.find(name);
  value = (it == kHive.end()) ? std::string() : it->second;
  return it != kHive.end();
}

dword_result_t XamQueryLiveHiveA_entry(
    lpstring_t feature_name, lpstring_t value_ptr, dword_t value_buffer_size,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!feature_name || !value_ptr || !value_buffer_size) {
    return X_E_INVALIDARG;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    extended_error = X_ERROR_SUCCESS;
    length = 0;

    std::memset(value_ptr, 0, value_buffer_size);

    std::string value;
    if (!QueryLiveHiveValue(feature_name.value(), value)) {
      XELOGI("Unknown Live hive feature: {}", feature_name.value());
    }

    xe::string_util::copy_truncating(value_ptr, value, value_buffer_size);

    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    X_RESULT result = run(extended_error, length);

    return result == X_ERROR_SUCCESS ? result : extended_error;
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamQueryLiveHiveA, kMisc, kStub);

// 0x8000000A. XAM returns this - not IO_PENDING - from the in-process hive
// lookup, and its callers treat it as success: the Avatar Editor's
// sub_920D57F8 records an error only for a negative result that is not this
// one.
constexpr X_RESULT X_E_HIVE_ANSWERED_IN_PROCESS = 0x8000000A;

dword_result_t XamGetLiveHiveValueA_entry(
    lpstring_t feature_name, lpstring_t value_ptr, dword_t value_buffer_size,
    dword_t unk, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!feature_name || !value_ptr || !value_buffer_size) {
    return X_E_INVALIDARG;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    extended_error = X_ERROR_SUCCESS;
    length = 0;

    std::memset(value_ptr, 0, value_buffer_size);

    std::string data;

    if (feature_name.value() == "AvatarPhotoBoothEnabled") {
      data = "1";
    } else if (feature_name.value() == "AvatarMarketplaceEnabled") {
      data = "0";
    } else if (feature_name.value() == "AvatarAssetRefreshFrequency") {
      data = "100";
    } else if (feature_name.value() == "CompanionBlacklist") {
      // 58411457
      // List?
    } else if (feature_name.value() == "UseDashGamertagChangeApp") {
      data = "1";
    } else if (feature_name.value() == "SysExtRevocationList") {
      data = "00D8B517FD2E27C62C866B041492CCD391085C3B";
    } else {
      assert_always();
      XELOGI("Unknown Feature: {}", feature_name.value());
    }

    xe::string_util::copy_truncating(value_ptr, data, value_buffer_size);

    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    X_RESULT result = run(extended_error, length);

    return result == X_ERROR_SUCCESS ? result : extended_error;
  }

  // A fourth argument of -1 asks for the IN-PROCESS answer, and XAM gives it
  // straight back: 0x8169AF50 routes that case to 0x8169AD08, which looks the
  // value up, writes ZERO to both the overlapped's result and its extended
  // error - so the request reads as already complete, never as 997 - and
  // returns 0x8000000A.
  //
  // Deferring it instead is what turned the Avatar Editor's photo booth off.
  // It reads the flag through sub_920FC798 -> sub_920D5918 -> sub_920D58B8,
  // and that last one hands back the value buffer only when the overlapped is
  // NOT pending; twenty-five milliseconds on a worker thread is far too late,
  // and the flag object is never asked again, so "AvatarPhotoBoothEnabled"
  // stayed empty and Gamer Picture reported itself as Live-only.
  if (unk == 0xFFFFFFFF) {
    uint32_t extended_error = 0;
    uint32_t length = 0;
    const X_RESULT result = run(extended_error, length);
    kernel_state()->CompleteOverlappedImmediateEx(
        overlapped_ptr.guest_address(), result, extended_error, length);
    return X_E_HIVE_ANSWERED_IN_PROCESS;
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamGetLiveHiveValueA, kMisc, kImplemented);

dword_result_t XamGetLiveHiveValueW_entry(
    lpu16string_t feature_name, lpu16string_t value_ptr,
    dword_t value_buffer_size, dword_t unk,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!feature_name || !value_ptr || !value_buffer_size) {
    return X_E_INVALIDARG;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    extended_error = X_ERROR_SUCCESS;
    length = 0;

    std::memset(value_ptr, 0, value_buffer_size);

    const std::u16string native_feature_name =
        xe::string_util::read_u16string_and_swap(feature_name);

    std::u16string data;

    if (native_feature_name == u"GameImageAssetUriRoot") {
      data = u"http://tiles.xbox.com/consoleAssets";
    } else if (native_feature_name == u"EpixReportingEnabled") {
      data = u"1";
    } else if (native_feature_name == u"EpixFailSafeEnabled") {
      data = u"0";
    } else if (native_feature_name == u"EpixShallowEnabled") {
      data = u"0";
    } else if (native_feature_name == u"EpixPollFrequencyInMinutes") {
      data = u"240";
    } else if (native_feature_name == u"EpixManifestUriPath") {
      data = u"/epix/$locale/";
    } else if (native_feature_name == u"EpixPreviewUriRoot") {
      data = u"http://epix-preview.xbox.com";
    } else if (native_feature_name == u"EpixUriRoot") {
      data = u"http://epix.xbox.com";
    } else if (native_feature_name == u"EpixAvatarConfigPath") {
      data = u"/consoleassets/vm_ems/avatarbitmask.txt";
    } else if (native_feature_name == u"XSignerMinimumVersion") {
      data = u"0";
    } else if (native_feature_name == u"MarketplaceLibraryEnabled") {
      data = u"1";
    } else {
      assert_always();
      XELOGI("Unknown Feature: {}", xe::to_utf8(native_feature_name));
    }

    xe::string_util::copy_and_swap_truncating(value_ptr, data,
                                              value_buffer_size);

    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    X_RESULT result = run(extended_error, length);

    return result == X_ERROR_SUCCESS ? result : extended_error;
  }

  // Same in-process answer as the A form - XamGetLiveHiveValueW reaches the
  // same 0x8169AD08 when its fourth argument is -1.
  if (unk == 0xFFFFFFFF) {
    uint32_t extended_error = 0;
    uint32_t length = 0;
    const X_RESULT result = run(extended_error, length);
    kernel_state()->CompleteOverlappedImmediateEx(
        overlapped_ptr.guest_address(), result, extended_error, length);
    return X_E_HIVE_ANSWERED_IN_PROCESS;
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamGetLiveHiveValueW, kMisc, kImplemented);

dword_result_t XamGetErrorStringFromWebService_entry(
    dword_t status_code_desc_address, dword_t buffer_size, dword_t status_code,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!status_code_desc_address || !buffer_size || !status_code) {
    return X_E_INVALIDARG;
  }

  char16_t* status_code_desc_ptr =
      kernel_state()->memory()->TranslateVirtual<char16_t*>(
          status_code_desc_address);

  auto run = [=](uint32_t& length, uint32_t& extended_error) -> X_RESULT {
    length = 0;
    extended_error = X_E_SUCCESS;

    std::memset(status_code_desc_ptr, 0, buffer_size);

    return X_E_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t length, extended_error;
    return run(length, extended_error);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamGetErrorStringFromWebService, kMisc, kStub);

dword_result_t keXamBuildResourceLocator(uint64_t module,
                                         const std::u16string& container,
                                         const std::u16string& resource,
                                         lpvoid_t buffer_ptr,
                                         uint32_t buffer_count) {
  std::u16string path;
  if (!module) {
    path = fmt::format(u"file://media:/{}.xzp#{}", container, resource);
    XELOGD(
        "XamBuildResourceLocator({0}) returning locator to local file {0}.xzp",
        xe::to_utf8(container));
  } else {
    path = fmt::format(u"section://{:X},{}#{}", (uint32_t)module, container,
                       resource);
  }
  const uint32_t char_count = buffer_count / sizeof(char16_t);
  xe::string_util::copy_and_swap_truncating(buffer_ptr.as<char16_t*>(), path,
                                            char_count);
  return 0;
}

dword_result_t XamBuildResourceLocator_entry(qword_t module,
                                             lpu16string_t container,
                                             lpu16string_t resource,
                                             lpvoid_t buffer_ptr,
                                             dword_t buffer_count) {
  return keXamBuildResourceLocator(module, container.value(), resource.value(),
                                   buffer_ptr, buffer_count);
}
DECLARE_XAM_EXPORT1(XamBuildResourceLocator, kNone, kImplemented);

dword_result_t XamBuildGamercardResourceLocator_entry(lpu16string_t filename,
                                                      lpvoid_t buffer_ptr,
                                                      dword_t buffer_count) {
  // On an actual xbox these funcs would return a locator to xam.xex resources,
  // but for Xenia we can return a locator to the resources as local files. (big
  // thanks to MS for letting XamBuildResourceLocator return local file
  // locators!)

  // If you're running an app that'll need them, make sure to extract xam.xex
  // resources with xextool ("xextool -d . xam.xex") and add a .xzp extension.
  const auto xam_module = kernel_state()->GetModule("xam", true);

  return keXamBuildResourceLocator(xam_module ? xam_module->hmodule_ptr() : 0,
                                   u"gamercrd", filename.value(), buffer_ptr,
                                   buffer_count);
}
DECLARE_XAM_EXPORT1(XamBuildGamercardResourceLocator, kNone, kImplemented);

dword_result_t XamBuildSharedSystemResourceLocator_entry(lpu16string_t filename,
                                                         lpvoid_t buffer_ptr,
                                                         dword_t buffer_count) {
  const auto xam_module = kernel_state()->GetModule("xam", true);

  // see notes inside XamBuildGamercardResourceLocator above
  return keXamBuildResourceLocator(xam_module ? xam_module->hmodule_ptr() : 0,
                                   u"shrdres", filename.value(), buffer_ptr,
                                   buffer_count);
}
DECLARE_XAM_EXPORT1(XamBuildSharedSystemResourceLocator, kNone, kImplemented);

dword_result_t XamBuildLegacySystemResourceLocator_entry(lpu16string_t filename,
                                                         lpvoid_t buffer_ptr,
                                                         dword_t buffer_count) {
  return XamBuildSharedSystemResourceLocator_entry(filename, buffer_ptr,
                                                   buffer_count);
}
DECLARE_XAM_EXPORT1(XamBuildLegacySystemResourceLocator, kNone, kImplemented);

dword_result_t XamBuildXamResourceLocator_entry(lpu16string_t filename,
                                                lpvoid_t buffer_ptr,
                                                dword_t buffer_count) {
  return keXamBuildResourceLocator(0, u"xam", filename.value(), buffer_ptr,
                                   buffer_count);
}
DECLARE_XAM_EXPORT1(XamBuildXamResourceLocator, kNone, kImplemented);

dword_result_t XamGetCachedTitleName_entry(dword_t title_id,
                                           dword_t title_name_address,
                                           lpdword_t title_name_length_ptr) {
  char16_t* title_name_ptr =
      kernel_state()->memory()->TranslateVirtual<char16_t*>(title_name_address);

  if (!title_id) {
    *title_name_ptr = 0;
    *title_name_length_ptr = 1;

    return X_ERROR_INVALID_PARAMETER;
  }

  // The XNA launcher hosts every indie game, so its title is the channel, not
  // whichever game it ran last.
  if (title_id == kXN_2002) {
    const std::u16string indie = u"Indie Games";
    xe::string_util::copy_and_swap_truncating(title_name_ptr, indie,
                                              indie.size() + 1);
    *title_name_length_ptr = uint32_t(indie.size() + 1);
    return X_ERROR_SUCCESS;
  }

  if (title_id != kernel_state()->title_id()) {
    if (const auto profile = kernel_state()->xam_state()->GetUserProfile(0u);
        profile) {
      const auto title =
          kernel_state()->xam_state()->user_tracker()->GetUserTitleInfo(
              profile->xuid(), title_id);
      if (title) {
        xe::string_util::copy_and_swap_truncating(
            title_name_ptr, title->title_name, title->title_name.size() + 1);
        *title_name_length_ptr = title->title_name.size() + 1;
        return X_ERROR_SUCCESS;
      }
    }
  }

  std::u16string title_name = xe::to_utf16(
      kernel_state()->emulator()->game_info_database()->GetTitleName());

  xe::string_util::copy_and_swap_truncating(title_name_ptr, title_name,
                                            title_name.size() + 1);

  *title_name_length_ptr = title_name.size() + 1;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamGetCachedTitleName, kNone, kImplemented);

dword_result_t XamReadString_entry(dword_t title_id, qword_t id,
                                   dword_t user_index, dword_t string_out_ptr,
                                   lpdword_t string_size_ptr,
                                   pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!string_out_ptr || id == 0xFFFF) {
    return X_E_INVALIDARG;
  }

  if (!string_size_ptr) {
    return X_E_INSUFFICIENT_BUFFER;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) -> X_RESULT {
    X_STATUS result = X_ERROR_SUCCESS;

    // 584111F7 reads leaderboard strings
    const std::u16string localized_string = xe::to_utf16(
        kernel_state()->emulator()->game_info_database()->GetLocalizedString(
            static_cast<uint32_t>(id)));

    const size_t str_buffer_size = *string_size_ptr;

    char16_t* str_buffer =
        kernel_memory()->TranslateVirtual<char16_t*>(string_out_ptr);

    xe::string_util::copy_and_swap_truncating(str_buffer, localized_string,
                                              str_buffer_size);

    extended_error = X_HRESULT_FROM_WIN32(result);
    length = 0;

    return result;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length = 0;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamReadString, kNone, kImplemented);

dword_result_t XamGetSystemVersion_entry() {
  // eh, just picking one. If we go too low we may break new games, but
  // this value seems to be used for conditionally loading symbols and if
  // we pretend to be old we have less to worry with implementing.
  // 0x200A3200 = 2.0.2610.0
  // 0x20096B00 = 2.0.2411.0
  // 0x200CE900 = 2.0.3305.0
  // Latest
  // https://support.xbox.com/en-GB/help/xbox-360/console/system-update-operating-system
  // 0x20449700 = 2.0.17559.0

  auto ver = 0x20449700;

  // auto version = fmt::format("Kernel version: {}.{}.{}.{}", (ver >> 28) &
  // 0xF,
  //                            (ver >> 24) & 0xF, (ver >> 8) & 0xFFFF, ver &
  //                            0xF);

  // XELOGD("{}", version);

  return ver;
}
DECLARE_XAM_EXPORT1(XamGetSystemVersion, kNone, kStub);

// The XCustom action family is how a title puts its own items on the guide and
// hears back when the user picks one. Neither xenia, xenia-canary nor
// xenia-edge implements any of it, and no SDK header for it is public, so
// there is no behaviour to copy and no signature to trust.
//
// They are registered anyway, which is not the same as being a no-op: an
// unregistered export has no trampoline, so calling it falls through to
// UndefinedCallExtern, which is fatal unless ignore_undefined_externs is set
// (x64_emitter.cc:788). Registering returns 0, exactly what that path returns
// today, so nothing changes for a title that runs now - it only stops the
// error, and stops the fatal case from being fatal. Tagged kStub, though that
// is documentation only: shim_utils.h:594 ORs kImplemented into every
// registered shim, so user_module.cc's import report counts anything that
// resolves as implemented. The honest signal is the tag in the source.
//
// nexia.log shows this is not hypothetical: one title's import block reports
// "95 implemented, 2 unimplemented" naming XCustomSetAction and
// XCustomGetLastActionPress, and the log then records the undefined call.

void XCustomRegisterDynamicActions_entry() {
  // ???
}
DECLARE_XAM_EXPORT1(XCustomRegisterDynamicActions, kNone, kStub);

dword_result_t XCustomSetAction_entry(dword_t action) {
  // Registered so the import resolves. See the note above.
  return 0;
}
DECLARE_XAM_EXPORT1(XCustomSetAction, kNone, kStub);

dword_result_t XCustomGetLastActionPress_entry(dword_t user_index) {
  // Registered so the import resolves. See the note above.
  return 0;
}
DECLARE_XAM_EXPORT1(XCustomGetLastActionPress, kNone, kStub);

dword_result_t XGetAVPack_entry() {
  // Value from
  // https://github.com/Free60Project/libxenon/blob/920146f/libxenon/drivers/xenos/xenos_videomodes.h
  // DWORD
  // Not sure what the values are for this, but 6 is VGA.
  // Other likely values are 3/4/8 for HDMI or something.
  // Games seem to use this as a PAL check - if the result is not 3/4/6/8
  // they explode with errors if not in PAL mode.
  return (cvars::avpack);
}
DECLARE_XAM_EXPORT1(XGetAVPack, kNone, kStub);

dword_result_t XamGetCurrentTitleId_entry() {
  return kernel_state()->emulator()->title_id();
}
DECLARE_XAM_EXPORT1(XamGetCurrentTitleId, kNone, kImplemented);

dword_result_t XamIsCurrentTitleDash_entry(const ppc_context_t& ctx) {
  return ctx->kernel_state->title_id() == kDashboardID;
}
DECLARE_XAM_EXPORT1(XamIsCurrentTitleDash, kNone, kImplemented);

dword_result_t XamSetDashContext_entry(dword_t value,
                                       const ppc_context_t& ctx) {
  // checks XexCheckExecutablePrivilege(8) but we don't care
  if (value != ctx->kernel_state->dash_context_) {
    ctx->kernel_state->dash_context_ = value;
    kernel_state()->BroadcastNotification(
        kXNotificationSystemDashContextChanged, 0);
  }
  return 0;
}
DECLARE_XAM_EXPORT1(XamSetDashContext, kNone, kImplemented);

dword_result_t XamGetDashContext_entry(const ppc_context_t& ctx) {
  return ctx->kernel_state->dash_context_;
}
DECLARE_XAM_EXPORT1(XamGetDashContext, kNone, kImplemented);

dword_result_t XamGetExecutionId_entry(lpdword_t info_ptr) {
  auto module = kernel_state()->GetExecutableModule();
  assert_not_null(module);

  uint32_t guest_hdr_ptr;
  X_STATUS result =
      module->GetOptHeader(XEX_HEADER_EXECUTION_INFO, &guest_hdr_ptr);

  if (XFAILED(result)) {
    return result;
  }

  *info_ptr = guest_hdr_ptr;
  return X_STATUS_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamGetExecutionId, kNone, kImplemented);

dword_result_t XamLoaderSetLaunchData_entry(lpvoid_t data, dword_t size,
                                            const ppc_context_t& ctx) {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  auto& loader_data = xam->loader_data();
  const uint32_t copy_size = std::min(size.value(), MAX_LAUNCH_DATA_SIZE);
  loader_data.launch_data.resize(copy_size);
  std::memcpy(loader_data.launch_data.data(), data, copy_size);
  loader_data.launch_data_set_by_title = true;
  // What a title hands the next one - the XNA launcher's relaunch records
  // say how the game it ran ended.
  const uint8_t* bytes = loader_data.launch_data.data();
  XELOGI("XamLoaderSetLaunchData: {} byte(s), {:08X} {:08X} {:08X}",
         uint32_t(size),
         copy_size >= 4 ? xe::load_and_swap<uint32_t>(bytes) : 0,
         copy_size >= 8 ? xe::load_and_swap<uint32_t>(bytes + 4) : 0,
         copy_size >= 12 ? xe::load_and_swap<uint32_t>(bytes + 8) : 0);
  // A title that relaunches to report a failure writes the reason in here as
  // plain text, and the dwords above cut it off after three characters.
  {
    std::string text;
    size_t run = 0;
    for (uint32_t i = 0; i <= copy_size; ++i) {
      const uint8_t c = i < copy_size ? bytes[i] : 0;
      if (c >= 0x20 && c < 0x7F) {
        ++run;
        continue;
      }
      if (run >= 6) {
        text += text.empty() ? "" : " | ";
        text.append(reinterpret_cast<const char*>(bytes + i - run), run);
      }
      run = 0;
    }
    if (!text.empty()) {
      XELOGW("XamLoaderSetLaunchData: text: {}", text);
    }
  }
  // Who decided: the guest call chain, from the frames' back chain. A callee
  // saves its LR at 8 bytes below its caller's stack pointer, so each frame's
  // back chain names the next LR. The XNA launcher's exit code comes from
  // whichever runtime code called its exit method.
  {
    auto memory = kernel_memory();
    // A heap covering an address says nothing about its page being there.
    auto readable = [memory](uint32_t address) {
      auto heap = memory->LookupHeap(address);
      return heap && heap->IsPageCommitted(address);
    };
    auto load32 = [memory](uint32_t address) {
      return xe::load_and_swap<uint32_t>(memory->TranslateVirtual(address));
    };
    std::string chain = fmt::format("{:08X}", uint32_t(ctx->lr));
    // frames[i] is a stack pointer; returns[i] is where its function returns.
    std::vector<uint32_t> frames, returns;
    uint32_t sp = uint32_t(ctx->r[1]);
    for (int i = 0; i < 24 && sp && readable(sp); ++i) {
      const uint32_t next = load32(sp);
      if (next <= sp || !readable(next - 8)) {
        break;
      }
      frames.push_back(sp);
      returns.push_back(load32(next - 8));
      chain += fmt::format(" {:08X}", returns.back());
      sp = next;
    }
    XELOGI("XamLoaderSetLaunchData: called from {}", chain);

    // Code 4 is RuntimeHost's fatal error box. 8A1A6050 marshals (caption,
    // title, text, details) into r30..r27 and calls 8A158788, which hands them
    // to the host; HostLoader 84050360 answers every such box with exit 4.
    // 8A143190 is on the way and __savegprlr_24 stores those registers at
    // its entry r1 - 0x10 - 8 * (31 - n), so the strings are still there.
    constexpr uint32_t kBoxBroadcastReturn = 0x8A143204;
    auto wide = [&](uint32_t text) {
      std::string utf8;
      for (uint32_t c = 0; text && !(text & 1) && c < 8192; ++c) {
        if (!readable(text + c * 2)) {
          break;
        }
        const uint16_t ch =
            xe::load_and_swap<uint16_t>(memory->TranslateVirtual(text + c * 2));
        if (!ch) {
          break;
        }
        utf8 += ch < 0x80 ? char(ch) : '?';
      }
      return utf8;
    };
    for (size_t i = 0; i + 1 < frames.size(); ++i) {
      if (returns[i] != kBoxBroadcastReturn) {
        continue;
      }
      // frames[i + 1] is 8A143190's own stack pointer; its back chain is the
      // r1 it was entered with.
      if (!readable(frames[i + 1])) {
        break;
      }
      const uint32_t entry = load32(frames[i + 1]);
      static const char* const kNames[] = {"Caption", "Title", "Text",
                                           "Details"};
      for (int n = 0; n < 4; ++n) {
        // r30 - n, low word of the doubleword.
        const uint32_t slot = entry - 0x10 - 8 * (1 + n) + 4;
        const uint32_t text = readable(slot) ? load32(slot) : 0;
        XELOGE("XamLoaderSetLaunchData: {} ({:08X}): {}", kNames[n], text,
               wide(text));
      }
      break;
    }
  }
  return 0;
}
DECLARE_XAM_EXPORT1(XamLoaderSetLaunchData, kNone, kSketchy);

// The Avatar Editor is normally started BY another title, which hands it a
// launch blob. Started on its own it gets nothing and its init
// (sub_920C43A0 in AvatarEditor.xex) memsets the whole 0x10C structure.
//
// The layout is not guesswork - it is what the real XamLaunchAvatarEditor in
// the 17559 xam.xex builds before XdfLaunchNewImageFromCache:
//
//   memset(blob, 0, 0x10C);
//   *(u32*)(blob + 0) = 'EPIX';
//   if (item) { wcsncpy(blob + 0xC, item, 0x80); blob[0x10A] = 0; }
//
//   +0x00  signature 'EPIX' (the editor also accepts 'CDX1')
//   +0x04  read back by init as a user index, but the real launcher never
//          writes it - it stays zero, so do not invent one here
//   +0x0C  UTF-16 item string, up to 0x80 wchars, filling the rest of the blob
//
// The item string is the only meaningful payload, and it is exactly what
// XamLaunchAvatarEditor's third argument carries.
std::vector<uint8_t> BuildAvatarEditorLaunchData(const std::u16string& item) {
  constexpr size_t kLaunchDataSize = 0x10C;
  constexpr size_t kItemOffset = 0x0C;
  constexpr size_t kItemChars = 0x80;
  std::vector<uint8_t> data(kLaunchDataSize, 0);
  xe::store_and_swap<uint32_t>(data.data() + 0, 0x45504958);  // 'EPIX'
  const size_t count = std::min(item.size(), kItemChars - 1);
  for (size_t i = 0; i < count; ++i) {
    xe::store_and_swap<uint16_t>(data.data() + kItemOffset + i * 2, item[i]);
  }
  return data;
}

static std::vector<uint8_t> SynthesizeAvatarEditorLaunchData() {
  // Launched directly, so there is no item to open - an empty string is what
  // the real launcher produces when its item argument is null.
  XELOGW(
      "XamLoaderGetLaunchData: synthesized an EPIX blob for the Avatar "
      "Editor - it was launched directly, so nothing set one");
  return BuildAvatarEditorLaunchData(std::u16string());
}

dword_result_t XamLoaderGetLaunchDataSize_entry(lpdword_t size_ptr) {
  if (!size_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  auto& loader_data = xam->loader_data();
  if (loader_data.launch_data.empty() &&
      kernel_state()->title_id() == kAvatarEditorID) {
    loader_data.launch_data = SynthesizeAvatarEditorLaunchData();
  }
  if (loader_data.launch_data.empty()) {
    *size_ptr = 0;
    return X_ERROR_NOT_FOUND;
  }

  *size_ptr = uint32_t(xam->loader_data().launch_data.size());
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamLoaderGetLaunchDataSize, kNone, kSketchy);

dword_result_t XamLoaderGetLaunchData_entry(lpvoid_t buffer_ptr,
                                            dword_t buffer_size) {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  auto& loader_data = xam->loader_data();
  if (loader_data.launch_data.empty() &&
      kernel_state()->title_id() == kAvatarEditorID) {
    loader_data.launch_data = SynthesizeAvatarEditorLaunchData();
  }
  if (loader_data.launch_data.empty()) {
    return X_ERROR_NOT_FOUND;
  }

  uint32_t copy_size =
      std::min(uint32_t(loader_data.launch_data.size()), uint32_t(buffer_size));
  std::memcpy(buffer_ptr, loader_data.launch_data.data(), copy_size);
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamLoaderGetLaunchData, kNone, kSketchy);

namespace {

std::mutex last_active_user_mutex;

std::string JoinGuestParts(const std::vector<std::string_view>& parts,
                           size_t begin, size_t end) {
  std::string joined;
  for (size_t i = begin; i < end; ++i) {
    if (!joined.empty()) {
      joined.push_back('\\');
    }
    joined.append(parts[i]);
  }
  return joined;
}

std::string LaunchHostPath(const std::string& guest_path, std::string* inner) {
  auto* file_system = kernel_state()->file_system();
  const std::vector<std::string_view> parts =
      xe::utf8::split(guest_path, "\\/", true);
  const bool rooted = !guest_path.empty() &&
                      (guest_path.front() == '\\' || guest_path.front() == '/');
  for (size_t count = parts.size(); count > 0; --count) {
    std::string prefix = JoinGuestParts(parts, 0, count);
    if (rooted) {
      prefix.insert(prefix.begin(), '\\');
    }
    vfs::Entry* entry = file_system->ResolvePath(prefix);
    if (!entry) {
      continue;
    }
    const std::string rest = JoinGuestParts(parts, count, parts.size());
    if (auto* host_entry = dynamic_cast<vfs::HostPathEntry*>(entry)) {
      if (!rest.empty() &&
          (entry->attributes() & vfs::kFileAttributeDirectory)) {
        return {};
      }
      *inner = rest;
      return xe::path_to_utf8(host_entry->host_path());
    }
    if (entry->path().empty()) {
      *inner = rest;
    } else if (rest.empty()) {
      *inner = entry->path();
    } else {
      *inner = entry->path() + "\\" + rest;
    }
    // A disc image names its own file. The loader's host path is the image
    // the title BOOTED from, and after XamSwapDisc that is the wrong disc.
    if (auto* disc = dynamic_cast<vfs::DiscImageDevice*>(entry->device())) {
      return xe::path_to_utf8(disc->host_path());
    }
    auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
    return xam->loader_data().host_path;
  }
  return {};
}

}  // namespace

void RecordLaunchOrigin() {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  auto& loader_data = xam->loader_data();
  loader_data.prior_title_id = kernel_state()->title_id();
  if (kernel_state()->title_id() == kDashboardID &&
      !loader_data.host_path.empty()) {
    loader_data.dashboard_path = loader_data.host_path;
  }
}

void ReloadForLaunch() {
  auto* emulator = kernel_state()->emulator();
  auto* display_window = emulator->display_window();
  if (cvars::title_switch_in_process && display_window) {
    XThread* thread = XThread::GetCurrentThread();
    kernel_state()->UnregisterThread(thread);
    // This thread keeps running through the whole teardown to reach the
    // Terminate below, so its PCR and TLS must survive the sweep - otherwise
    // they are handed to the next title's main thread while this one is still
    // pointing at them, and freed again when this thread finally goes.
    thread->PinGuestBlocks();
    emulator->on_title_switch();
    thread->Terminate(0);
  }
  if (display_window) {
    display_window->app_context().CallInUIThread([]() {
      config::SaveConfig();
      xe::LaunchSelf();
      xe::FlushLog();
      std::quick_exit(0);
    });
  }
  kernel_state()->TerminateTitle();
}

namespace {

bool ResolveDashboardPage(const std::string& launch_path, std::string* page) {
  if (launch_path.find(':') == std::string::npos ||
      launch_path.find_first_of("\\/") != std::string::npos) {
    return false;
  }
  UriResolution resolved;
  if (XFAILED(ResolveUri(launch_path, true, false, &resolved)) ||
      !resolved.has_title_id || resolved.title_id != kDashboardID) {
    return false;
  }
  *page = resolved.args;
  return true;
}

bool IsReturnRecordFor(const std::vector<uint8_t>& data,
                       const std::string& launch_path) {
  constexpr size_t kCommandOffset = 0x04;
  constexpr size_t kUriOffset = 0x0C;
  if (data.size() <= kUriOffset ||
      !xe::load_and_swap<uint32_t>(data.data() + kCommandOffset)) {
    return false;
  }
  const char* uri = reinterpret_cast<const char*>(data.data() + kUriOffset);
  return std::string(uri, strnlen(uri, data.size() - kUriOffset)) ==
         launch_path;
}

void LaunchDashboardPage(const std::string& launch_path,
                         const std::string& page, uint32_t flags) {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  auto& loader_data = xam->loader_data();

  if (kernel_state()->title_id() == kDashboardID) {
    XELOGI("XamLoaderLaunchTitle: the dashboard goes to '{}'", page);
    loader_data.launch_data = BuildNavigateLaunchData(page, 0);
    kernel_state()->BroadcastNotification(
        kXNotificationSystemStorageDevicesChanged, 0);
    kernel_state()->BroadcastNotification(kXNotificationSystemPushBackURI,
                                          kLaunchCommandNavigateToUri);
    return;
  }

  std::error_code ec;
  std::filesystem::path dashboard = xe::to_path(loader_data.dashboard_path);
  if (loader_data.dashboard_path.empty() ||
      loader_data.dashboard_path == loader_data.host_path ||
      !std::filesystem::exists(dashboard, ec)) {
    dashboard = xe::filesystem::GetDashboardFolder() / "dash.xex";
  }
  if (!std::filesystem::exists(dashboard, ec)) {
    XELOGE("XamLoaderLaunchTitle: no dashboard installed to show '{}'", page);
    kernel_state()->TerminateTitle();
    return;
  }

  RecordLaunchOrigin();
  loader_data.host_path = xe::path_to_utf8(dashboard);
  loader_data.launch_path = xe::path_to_utf8(dashboard.filename());
  loader_data.launch_flags = flags;
  const bool returned = IsReturnRecordFor(loader_data.launch_data, launch_path);
  if (!returned) {
    loader_data.launch_data = BuildNavigateLaunchData(page, 0);
  }
  loader_data.command_line.clear();
  XELOGI(
      "XamLoaderLaunchTitle: back to the dashboard at {} for '{}' ({} record, "
      "command {:02X})",
      loader_data.host_path, page, returned ? "its own" : "new",
      xe::load_and_swap<uint32_t>(loader_data.launch_data.data() + 0x04));
  xam->SaveLoaderData();
  ReloadForLaunch();
}

void ShowXboxOriginalError(const std::string& reason) {
  XELOGE("Original Xbox: {}", reason);
  auto* emulator = kernel_state()->emulator();
  auto* display_window = emulator->display_window();
  if (!display_window) {
    return;
  }
  display_window->app_context().CallInUIThread(
      [drawer = emulator->imgui_drawer(), reason]() {
        new xe::ui::HostNotificationWindow(drawer, "Original Xbox", reason, 0);
      });
}

}  // namespace

static std::atomic<uint32_t> xbox_stop_code_address{0};
static std::atomic<bool> xbox_crash_check_done{false};

void ResetXboxOriginalCrashCheck() {
  xbox_stop_code_address = 0;
  xbox_crash_check_done = false;
}

static uint32_t FindXboxStopCode() {
  constexpr uint8_t kStopCall[] = {0x0F, 0x3F, 0x06, 0x80};
  auto module = kernel_state()->GetExecutableModule();
  if (!module || !module->xex_module()) {
    return 0;
  }
  const uint32_t size = module->xex_module()->image_size();
  const uint8_t* image = kernel_memory()->TranslateVirtual<const uint8_t*>(
      module->xex_module()->base_address());
  const uint8_t* end = image + size;
  for (const uint8_t* at = image + 6; at < end; ++at) {
    at = std::search(at, end, std::begin(kStopCall), std::end(kStopCall));
    if (at == end) {
      break;
    }
    if (at[-6] == 0x8D && at[-5] == 0x05) {
      return xe::load<uint32_t>(at - 4);
    }
  }
  return 0;
}

static void SaveXboxMemory(uint32_t physical_base) {
  constexpr uint32_t kXboxMemorySize = 0x04000000;
  constexpr uint32_t kPageSize = 0x1000;
  const auto path =
      kernel_state()->emulator()->storage_root() / "xbox_crash.bin";
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  auto* heap = kernel_memory()->GetPhysicalHeap();
  const std::vector<char> missing(kPageSize);
  for (uint32_t offset = 0; offset < kXboxMemorySize; offset += kPageSize) {
    uint32_t protect = 0;
    const bool readable =
        heap->QueryProtect(physical_base + offset, &protect) &&
        (protect & kMemoryProtectRead);
    file.write(readable ? kernel_memory()->TranslatePhysical<const char*>(
                              physical_base + offset)
                        : missing.data(),
               kPageSize);
  }
  XELOGI("Original Xbox: memory saved to {}", xe::path_to_utf8(path));
}

void CheckXboxOriginalCrash() {
  constexpr uint32_t kXboxMemory = 0x10000000;
  if (xbox_crash_check_done || kernel_state()->title_id() != kXefuID) {
    return;
  }
  if (!xbox_stop_code_address) {
    xbox_stop_code_address = FindXboxStopCode();
    if (!xbox_stop_code_address) {
      xbox_crash_check_done = true;
      XELOGE("Original Xbox: crashes in this game can't be reported");
      return;
    }
  }
  const uint32_t physical = kXboxMemory + (xbox_stop_code_address & 0x03FFFFFF);
  uint32_t protect = 0;
  if (!kernel_memory()->GetPhysicalHeap()->QueryProtect(physical, &protect) ||
      !(protect & kMemoryProtectRead)) {
    return;
  }
  const uint8_t* stop = kernel_memory()->TranslatePhysical(physical);
  if (!xe::load<uint32_t>(stop)) {
    return;
  }
  xbox_crash_check_done = true;
  XELOGE("Original Xbox: stop {:08X} ({:08X}, {:08X}, {:08X}, {:08X})",
         xe::load<uint32_t>(stop), xe::load<uint32_t>(stop + 4),
         xe::load<uint32_t>(stop + 8), xe::load<uint32_t>(stop + 12),
         xe::load<uint32_t>(stop + 16));
  ShowXboxOriginalError(fmt::format("The game crashed (stop code {:02X}).",
                                    xe::load<uint32_t>(stop)));
  if (logging::ShouldLog(LogLevel::Info)) {
    SaveXboxMemory(kXboxMemory);
  }
}

namespace {

void ReportXboxOriginalError(uint32_t code) {
  std::string reason;
  switch (code) {
    case 1:
    case 6:
      reason = "The original Xbox emulator doesn't support this game.";
      break;
    default:
      reason =
          fmt::format("The original Xbox emulator stopped (error {}).", code);
      break;
  }
  ShowXboxOriginalError(reason);
}

void LaunchTitle(const std::string& launch_path, const std::string& mount_path,
                 const std::string& cmd_line, uint32_t flags) {
  if (kernel_state()->title_id() == kXefuID) {
    constexpr uint32_t kShowError = 2;
    auto& launch_data = kernel_state()
                            ->GetKernelModule<XamModule>("xam.xex")
                            ->loader_data()
                            .launch_data;
    if (launch_data.size() >= 8 &&
        xe::load_and_swap<uint32_t>(launch_data.data()) == kShowError) {
      ReportXboxOriginalError(
          xe::load_and_swap<uint32_t>(launch_data.data() + 4));
    }
    launch_data.clear();
    if (xe::utf8::lower_ascii(launch_path).ends_with("xbox.xex")) {
      LaunchTitle(std::string(), std::string(), std::string(), flags);
      return;
    }
  }

  std::string page;
  if (ResolveDashboardPage(launch_path, &page)) {
    LaunchDashboardPage(launch_path, page, flags);
    return;
  }

  RecordLaunchOrigin();
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  auto& loader_data = xam->loader_data();

  std::string host;
  std::string inner;
  std::filesystem::path disc_path;
  if (launch_path.empty() && kernel_state()->title_id() == kDashboardID &&
      kernel_state()->emulator()->GetInsertedDisc(&disc_path, nullptr)) {
    // A on the disc tile: dash.xex starts the disc in the tray with no path
    // at all - XamLoaderLaunchTitleEx(NULL, NULL, NULL, flags | 2) in
    // sub_92189998 - and the disc's default.xex is what runs.
    host = xe::path_to_utf8(disc_path);
  } else if (launch_path.empty() || (flags & 2)) {
    host = loader_data.dashboard_path;
  } else {
    if (!mount_path.empty() && launch_path.front() != '\\') {
      host = LaunchHostPath(xe::utf8::join_guest_paths(mount_path, launch_path),
                            &inner);
    }
    if (host.empty()) {
      host = LaunchHostPath(launch_path, &inner);
    }
    if (host.empty()) {
      host = loader_data.host_path;
      inner = launch_path;
    }
  }

  const std::filesystem::path host_path = host;
  if (!host.empty() && inner.empty() && host_path.extension() == ".xex") {
    inner = xe::path_to_utf8(host_path.filename());
  }

  XELOGI(
      "XamLoaderLaunchTitle: '{}' mount '{}' cmd '{}' flags {:08X} -> host "
      "'{}' module '{}'",
      launch_path, mount_path, cmd_line, flags, host, inner);

  if (host.empty()) {
    kernel_state()->TerminateTitle();
    return;
  }

  loader_data.host_path = host;
  loader_data.launch_path = inner;
  loader_data.launch_flags = flags;
  loader_data.command_line = cmd_line;
  xam->SaveLoaderData();
  ReloadForLaunch();
}

}  // namespace

void XamLoaderLaunchTitle_entry(lpstring_t raw_name_ptr, dword_t flags) {
  std::string launch_path =
      raw_name_ptr ? std::string(raw_name_ptr.value()) : std::string();
  // NULL is the dashboard. An EMPTY name is the disc's default.xex: a title
  // that asked for its other disc (GTA V, Play disc -> Install disc) swaps it
  // through XamSwapDisc and then launches "" to boot whatever is in the drive
  // now. Sending that to the dashboard is what left the install undone. The
  // dashboard's own empty launch of the disc tile keeps its handling in
  // LaunchTitle.
  if (raw_name_ptr && launch_path.empty() &&
      kernel_state()->title_id() != kDashboardID) {
    launch_path = "game:\\default.xex";
  }
  LaunchTitle(launch_path, std::string(), std::string(), flags);
}
DECLARE_XAM_EXPORT1(XamLoaderLaunchTitle, kNone, kImplemented);

void XamLoaderLaunchTitleEx_entry(lpstring_t launch_path_ptr,
                                  lpstring_t mount_path_ptr,
                                  lpstring_t cmd_line_ptr, dword_t flags) {
  const std::string launch_path =
      launch_path_ptr ? std::string(launch_path_ptr.value()) : std::string();
  const std::string mount_path =
      mount_path_ptr ? std::string(mount_path_ptr.value()) : std::string();
  const std::string cmd_line =
      cmd_line_ptr ? std::string(cmd_line_ptr.value()) : std::string();
  LaunchTitle(launch_path, mount_path, cmd_line, flags);
}
DECLARE_XAM_EXPORT1(XamLoaderLaunchTitleEx, kNone, kImplemented);

dword_result_t XamSetLastActiveUserData_entry(lpqword_t data_ptr) {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  std::lock_guard<std::mutex> lock(last_active_user_mutex);
  auto& loader_data = xam->loader_data();
  loader_data.last_active_user_set = bool(data_ptr);
  loader_data.last_active_user = data_ptr ? uint64_t(*data_ptr) : 0;
  return 1;
}
DECLARE_XAM_EXPORT1(XamSetLastActiveUserData, kNone, kImplemented);

dword_result_t XamGetLastActiveUserData_entry(lpqword_t data_ptr) {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  std::lock_guard<std::mutex> lock(last_active_user_mutex);
  auto& loader_data = xam->loader_data();
  if (!data_ptr || !loader_data.last_active_user_set) {
    return 0;
  }
  *data_ptr = loader_data.last_active_user;
  loader_data.last_active_user_set = false;
  loader_data.last_active_user = 0;
  return 1;
}
DECLARE_XAM_EXPORT1(XamGetLastActiveUserData, kNone, kImplemented);

dword_result_t XamLoaderGetPriorTitleId_entry() {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  return xam->loader_data().prior_title_id;
}
DECLARE_XAM_EXPORT1(XamLoaderGetPriorTitleId, kNone, kImplemented);

void XamLoaderRegisterLaunchRequestCallback_entry(dword_t callback) {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  xam->loader_data().launch_request_callback = callback;
}
DECLARE_XAM_EXPORT1(XamLoaderRegisterLaunchRequestCallback, kNone,
                    kImplemented);

dword_result_t XamPushBackURI_entry(lpstring_t uri, dword_t unknown1,
                                    dword_t unknown2) {
  XELOGI("XamPushBackURI: '{}'", uri ? std::string(uri.value()) : "");
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamPushBackURI, kNone, kStub);

dword_result_t XamFitnessClearBodyProfileRecords_entry(lpdword_t info_ptr) {
  if (!info_ptr || info_ptr[0] != 0x10) {
    return X_E_INVALIDARG;
  }
  info_ptr[1] = 0;
  info_ptr[2] = 0;
  info_ptr[3] = 0;
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamFitnessClearBodyProfileRecords, kNone, kStub);

// Real xam (0x8168F4E0) rejects a null pointer outright and otherwise hands
// the four-byte payload to app 0xFB as message 0x000B0080. There is no fitness
// app here to answer it, so this validates and agrees: a title that is told
// initialisation failed stops asking, and a title that is told it worked goes
// on to read records, which the XamFitness* stubs already answer.
// Real xam (0x816FC4B0 -> 0x8199FBC8) validates the string, packs it into a
// 1028-byte request as { a3, a1, char uri[1020] } and sends it to the xam app
// as message 0x00022003. E_INVALIDARG for a null, empty or over-long URI; with
// an overlapped it returns 0x8000000A and the caller waits on it.
dword_result_t XamLaunchURI_entry(dword_t unk1, lpstring_t uri_ptr,
                                  dword_t unk3,
                                  pointer_t<XAM_OVERLAPPED> overlapped) {
  const std::string uri =
      uri_ptr ? std::string(uri_ptr.value()) : std::string();
  // The length limit is the packet's, not a guess: the string plus its
  // terminator has to fit the 1020 bytes that follow the two header words.
  if (uri.empty() || uri.size() + 1 >= 0x3FC) {
    return X_E_INVALIDARG;
  }

  constexpr uint32_t kRequestBytes = 1028;
  const uint32_t request =
      kernel_state()->memory()->SystemHeapAlloc(kRequestBytes);
  if (!request) {
    return X_E_FAIL;
  }
  uint8_t* packet = kernel_memory()->TranslateVirtual(request);
  std::memset(packet, 0, kRequestBytes);
  xe::store_and_swap<uint32_t>(packet + 0, unk3);
  xe::store_and_swap<uint32_t>(packet + 4, unk1);
  std::memcpy(packet + 8, uri.c_str(), uri.size() + 1);

  // Straight to the app the export's XMsgStartIORequestEx would have reached;
  // that wrapper is not declared outside its own translation unit.
  const X_HRESULT result = kernel_state()->app_manager()->DispatchMessageAsync(
      0xFE, 0x00022003, request, kRequestBytes, overlapped);
  kernel_state()->memory()->SystemHeapFree(request);

  if (overlapped) {
    // Started; the caller waits on the overlapped rather than on this.
    return X_E_HIVE_ANSWERED_IN_PROCESS;
  }
  return result;
}
DECLARE_XAM_EXPORT1(XamLaunchURI, kNone, kImplemented);

dword_result_t XamFitnessInitialize_entry(lpvoid_t context_ptr) {
  if (!context_ptr) {
    return X_E_INVALIDARG;
  }
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamFitnessInitialize, kNone, kStub);

// Whether a background download may use network storage. Real xam (0x8170FF90)
// stores the flag on its download object at 0x81AC5A48 and always returns
// S_OK; nothing downloads here, so keeping the flag is the whole behaviour -
// but IsEnabled has to agree with what was last set.
std::atomic<uint32_t> background_download_network_storage_enabled{0};

dword_result_t XamBackgroundDownloadNetworkStorageEnable_entry(dword_t enable) {
  background_download_network_storage_enabled = enable ? 1 : 0;
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamBackgroundDownloadNetworkStorageEnable, kNone, kStub);

dword_result_t XamBackgroundDownloadNetworkStorageIsEnabled_entry() {
  return background_download_network_storage_enabled.load();
}
DECLARE_XAM_EXPORT1(XamBackgroundDownloadNetworkStorageIsEnabled, kNone, kStub);

dword_result_t
XamBackgroundDownloadNetworkStorageRegisterChangeCallback_entry() {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamBackgroundDownloadNetworkStorageRegisterChangeCallback,
                    kNone, kStub);

dword_result_t XamGetCurrencyFormat_entry(lpdword_t request_ptr,
                                          lpvoid_t output_ptr) {
  return X_E_FAIL;
}
DECLARE_XAM_EXPORT1(XamGetCurrencyFormat, kNone, kStub);

dword_result_t XamGetUserBalance_entry(lpdword_t request_ptr,
                                       pointer_t<XAM_OVERLAPPED> overlapped_ptr,
                                       dword_t unknown) {
  if (!request_ptr || request_ptr[0] != 0x20 || !request_ptr[7]) {
    return X_E_INVALIDARG;
  }
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_FUNCTION_FAILED);
    return X_ERROR_IO_PENDING;
  }
  return X_E_FAIL;
}
DECLARE_XAM_EXPORT1(XamGetUserBalance, kNone, kStub);

dword_result_t XamOfflineTimerGetData_entry(lpvoid_t data_ptr) {
  if (data_ptr) {
    std::memset(data_ptr, 0, 2);
  }
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamOfflineTimerGetData, kNone, kImplemented);

// XamGetOnlineCountryFeatures is implemented in xam_locale.cc.

dword_result_t XamNetworkStorageHasUserEnabledStorage_entry(
    dword_t user_index) {
  return 0;
}
DECLARE_XAM_EXPORT1(XamNetworkStorageHasUserEnabledStorage, kNone, kStub);

// Ordinals 0x614, 0x615 and 0x618. The dashboard calls all three while
// building the storage screen - the log shows eight calls to
// XamNetworkStorageGetNetworkDevice and three to
// XamNetworkStorageDeviceHasCacheFile, right after it loads the memory#
// page and its strings - and none of them had a shim, so each landed on an
// undefined extern.
//
// This emulator has no network storage: nothing mounts one, no code sets one
// up, and the only related thing in the tree is the sibling stub above that
// already answers "the user has no such storage". So these answer the same
// way rather than inventing a device to satisfy the caller.
//
// GetNetworkDevice is the one place where the old behaviour was arguably
// worse than this. UndefinedCallExtern returns 0, which reads as success, so
// the caller was told it had a network device while the record it asked for
// was left exactly as it was. Saying not found lets the caller skip the row
// instead of drawing one built from unset memory. That is a judgement about a
// signature nobody has written down, so the arguments stay unnamed and the two
// that report a status log once what they were handed.
//
// The failure is returned in its plain win32 form. This file uses both that
// form and the HRESULT one for not found, and which one a given caller tests
// for is not known either - but both are non-zero, so either way the message
// the caller gets is "nothing here".
dword_result_t XamNetworkStorageGetNetworkDevice_entry(dword_t arg0,
                                                       dword_t arg1) {
  static bool logged = false;
  if (!logged) {
    logged = true;
    XELOGW(
        "XamNetworkStorageGetNetworkDevice: no network storage, [{:08X}"
        " {:08X}]",
        arg0.value(), arg1.value());
  }
  return X_ERROR_NOT_FOUND;
}
DECLARE_XAM_EXPORT1(XamNetworkStorageGetNetworkDevice, kNone, kStub);

dword_result_t XamNetworkStorageDeviceHasCacheFile_entry(dword_t arg0,
                                                         dword_t arg1) {
  // Answers the question rather than a status: there is no such device, so it
  // has no cache file.
  return 0;
}
DECLARE_XAM_EXPORT1(XamNetworkStorageDeviceHasCacheFile, kNone, kStub);

dword_result_t XamNetworkStorageGetStatus_entry(dword_t arg0, dword_t arg1) {
  static bool logged = false;
  if (!logged) {
    logged = true;
    XELOGW("XamNetworkStorageGetStatus: no network storage, [{:08X} {:08X}]",
           arg0.value(), arg1.value());
  }
  return X_ERROR_NOT_FOUND;
}
DECLARE_XAM_EXPORT1(XamNetworkStorageGetStatus, kNone, kStub);

dword_result_t XamPackageManagerFindPackageContainingIndexedXEX_entry(
    lpstring_t name, lpvoid_t path_ptr, dword_t path_size,
    lpdword_t result_ptr) {
  if (!result_ptr) {
    return X_E_INVALIDARG;
  }
  const std::string path =
      name && path_ptr ? FindSystemPackage(name.value()) : std::string();
  if (path.empty()) {
    return X_HRESULT_FROM_WIN32(X_ERROR_NOT_FOUND);
  }
  if (path.size() >= path_size) {
    return X_HRESULT_FROM_WIN32(X_ERROR_INSUFFICIENT_BUFFER);
  }
  xe::string_util::copy_truncating(path_ptr.as<char*>(), path, path_size);
  *result_ptr = 0;
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamPackageManagerFindPackageContainingIndexedXEX, kNone,
                    kSketchy);

dword_result_t XamPackageManagerGetExperienceMode_entry(lpdword_t mode_ptr) {
  if (mode_ptr) {
    *mode_ptr = 1;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamPackageManagerGetExperienceMode, kNone, kStub);

dword_result_t XdfInitialize_entry() { return X_E_SUCCESS; }
DECLARE_XAM_EXPORT1(XdfInitialize, kNone, kStub);

// Loads one of the dashboard's own modules by bare name.
//
// The real one (0x817F6980 -> 0x817F66D0) goes through the download-feed
// machinery: it allocates an 0x884 request object, hangs a completion routine
// off it and loads out of the Xdf cache. None of that exists here, and none
// of it has to: every module it asks for is a file sitting beside dash.xex,
// so the load is done in place and reported as finished.
//
// The dash calls this from sub_927C63C0 as
//   XdfLoadXex(name, &unk, 0, 8 or 9, 0, &hmodule)
// and treats 0x8B050005 as "not mine, keep waiting" - so a failure here must
// be ANY OTHER code, or the caller waits on a completion that never comes.
constexpr long kModuleFetchTimeoutSeconds = 30;
constexpr curl_off_t kModuleFetchMaxBytes = 16 * 1024 * 1024;

static size_t AppendModuleBytes(void* data, size_t size, size_t count,
                                void* context) {
  return fwrite(data, size, count, reinterpret_cast<FILE*>(context));
}

static int RefuseOversizedModule(void*, curl_off_t total_download,
                                 curl_off_t downloaded, curl_off_t,
                                 curl_off_t) {
  return (total_download > kModuleFetchMaxBytes ||
          downloaded > kModuleFetchMaxBytes)
             ? 1
             : 0;
}

// A bare file name and nothing else. The name arrives from the guest, which
// got it from a manifest we serve over the network, so it decides nothing
// about where the write lands.
static bool IsSafeModuleName(const std::string& module_name) {
  return !module_name.empty() &&
         module_name.find_first_of("/\\:") == std::string::npos &&
         module_name.find("..") == std::string::npos;
}

static std::string DashModuleHost() {
  std::string host = XLiveAPI::GetApiAddress();
  if (!host.empty() && host.back() == '/') {
    host.pop_back();
  }
  return host;
}

static curl_slist* NexiaSessionHeaders() {
  auto* xlive_api = kernel_state()->GetXboxLiveAPI();
  if (!xlive_api) {
    return nullptr;
  }
  const std::string token = xlive_api->hub_session_token();
  if (token.empty()) {
    return nullptr;
  }
  return curl_slist_append(nullptr, ("X-Nexia-Session: " + token).c_str());
}

// Fetch a small text body. Used for the module manifest, which is ours and is
// a few hundred bytes; anything larger is refused rather than grown into.
static bool FetchSmallText(const std::string& url, std::string* out) {
  CURL* curl = curl_easy_init();
  if (!curl) {
    return false;
  }
  out->clear();
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_USERAGENT, NexiaUserAgent());
  curl_slist* session_headers = NexiaSessionHeaders();
  if (session_headers) {
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, session_headers);
  }
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, kModuleFetchTimeoutSeconds);
  curl_easy_setopt(
      curl, CURLOPT_WRITEFUNCTION,
      +[](void* data, size_t size, size_t count, void* context) -> size_t {
        auto* text = reinterpret_cast<std::string*>(context);
        if (text->size() + size * count > 64 * 1024) {
          return 0;
        }
        text->append(reinterpret_cast<const char*>(data), size * count);
        return size * count;
      });
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);

  const CURLcode result = curl_easy_perform(curl);
  long status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
  curl_easy_cleanup(curl);
  curl_slist_free_all(session_headers);
  return result == CURLE_OK && status < 400;
}

// Keyed lowercase; name keeps the manifest's spelling for the URL.
struct DashModuleEntry {
  std::string name;
  std::string version;
};

static std::map<std::string, DashModuleEntry>& DashModuleManifest() {
  static std::map<std::string, DashModuleEntry> manifest;
  static bool fetched = false;
  static std::chrono::steady_clock::time_point next_try;
  if (fetched) {
    return manifest;
  }
  // Kept only once it has been read: a fetch that fails (the hub not up yet,
  // or asked too early) is tried again a few seconds later rather than
  // leaving the session with no module list at all.
  const auto now = std::chrono::steady_clock::now();
  if (now < next_try) {
    return manifest;
  }
  next_try = now + std::chrono::seconds(5);

  const std::string host = DashModuleHost();
  if (host.empty()) {
    return manifest;
  }
  std::string body;
  if (!FetchSmallText(host + "/Dash/modules/manifest.txt", &body)) {
    XELOGI("XdfLoadXex: no module manifest from the hub");
    return manifest;
  }
  fetched = true;
  std::istringstream lines(body);
  std::string line;
  while (std::getline(lines, line)) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
      line.pop_back();
    }
    if (line.empty() || line[0] == '#') {
      continue;
    }
    const size_t split = line.find_first_of(" \t");
    if (split == std::string::npos) {
      continue;
    }
    const std::string name = line.substr(0, split);
    const std::string version =
        line.substr(line.find_first_not_of(" \t", split));
    if (IsSafeModuleName(name) && !version.empty()) {
      manifest[xe::utf8::lower_ascii(name)] = DashModuleEntry{name, version};
    }
  }
  XELOGI("XdfLoadXex: module manifest lists {} module(s)", manifest.size());
  return manifest;
}

// The version of the cached copy, from the .ver file written beside it. Empty
// when there is no cached copy, or none was ever recorded.
static std::string CachedModuleVersion(const std::filesystem::path& module) {
  std::filesystem::path marker = module;
  marker += ".ver";
  std::error_code ec;
  if (!std::filesystem::exists(module, ec) ||
      !std::filesystem::exists(marker, ec)) {
    return {};
  }
  FILE* file = xe::filesystem::OpenFile(marker, "rb");
  if (!file) {
    return {};
  }
  char text[128] = {};
  const size_t read = fread(text, 1, sizeof(text) - 1, file);
  fclose(file);
  std::string version(text, read);
  while (!version.empty() &&
         (version.back() == '\n' || version.back() == '\r')) {
    version.pop_back();
  }
  return version;
}

static bool FetchDashModule(const std::string& module_name,
                            const std::string& version) {
  if (!cvars::dash_module_fetch || !IsSafeModuleName(module_name)) {
    return false;
  }

  const std::string host = DashModuleHost();
  if (host.empty()) {
    return false;
  }
  const std::string url = host + "/Dash/modules/" + module_name;

  const std::filesystem::path directory = xe::filesystem::GetDashboardFolder();
  std::error_code ec;
  std::filesystem::create_directories(directory, ec);
  const std::filesystem::path destination = directory / module_name;
  std::filesystem::path partial = destination;
  partial += ".part";

  FILE* file = xe::filesystem::OpenFile(partial, "wb");
  if (!file) {
    XELOGE("XdfLoadXex: no cache file for '{}'", module_name);
    return false;
  }

  CURL* curl = curl_easy_init();
  if (!curl) {
    fclose(file);
    std::filesystem::remove(partial, ec);
    return false;
  }
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_USERAGENT, NexiaUserAgent());
  curl_slist* session_headers = NexiaSessionHeaders();
  if (session_headers) {
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, session_headers);
  }
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, kModuleFetchTimeoutSeconds);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, AppendModuleBytes);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, file);
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, RefuseOversizedModule);

  const CURLcode result = curl_easy_perform(curl);
  long status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
  curl_easy_cleanup(curl);
  curl_slist_free_all(session_headers);
  fclose(file);

  if (result != CURLE_OK || status >= 400) {
    // Info, not error: a module the hub does not serve is the ordinary case
    // for every module the console asks for that is simply not ours.
    XELOGI("XdfLoadXex: '{}' not available from the hub (curl {} http {})",
           module_name, static_cast<int>(result), status);
    std::filesystem::remove(partial, ec);
    return false;
  }

  // A XEX or nothing - or, for a channel package (.xzp, opened by the dash as
  // a file, see DashChannelPackageRedirect), a XUIZ package or nothing.
  // Whatever the far end served, if it is not what the dash would accept then
  // keeping it only produces a confusing failure the next time it asks.
  const bool is_package = xe::utf8::lower_ascii(module_name).ends_with(".xzp");
  const char* expected = is_package ? "XUIZ" : "XEX2";
  char magic[4] = {};
  FILE* check = xe::filesystem::OpenFile(partial, "rb");
  const bool is_xex = check &&
                      fread(magic, 1, sizeof(magic), check) == sizeof(magic) &&
                      std::memcmp(magic, expected, sizeof(magic)) == 0;
  if (check) {
    fclose(check);
  }
  if (!is_xex) {
    XELOGW("XdfLoadXex: '{}' from the hub is not a {} {}", module_name,
           expected, is_package ? "package" : "image");
    std::filesystem::remove(partial, ec);
    return false;
  }

  std::filesystem::remove(destination, ec);
  std::filesystem::rename(partial, destination, ec);
  if (ec) {
    XELOGE("XdfLoadXex: '{}' could not be kept", module_name);
    std::filesystem::remove(partial, ec);
    return false;
  }

  // The version marker goes down AFTER the module, so an interrupted update
  // leaves a stale marker missing rather than a stale module claiming to be
  // current - the next run then re-fetches instead of trusting it.
  if (!version.empty()) {
    std::filesystem::path marker = destination;
    marker += ".ver";
    FILE* mark = xe::filesystem::OpenFile(marker, "wb");
    if (mark) {
      fwrite(version.c_str(), 1, version.size(), mark);
      fclose(mark);
    }
  }
  XELOGI("XdfLoadXex: fetched '{}' ({}) from {}", module_name,
         version.empty() ? "unversioned" : version, url);
  return true;
}

// Returns the hub's spelling of the module's file name when the hub publishes
// it (fetched now or already current), empty when the module is not ours.
static std::string EnsureDashModule(const std::string& module_name) {
  if (!cvars::dash_module_fetch || !IsSafeModuleName(module_name)) {
    return {};
  }
  auto& manifest = DashModuleManifest();
  const auto entry = manifest.find(xe::utf8::lower_ascii(module_name));
  if (entry == manifest.end()) {
    return {};
  }
  const std::string& canonical = entry->second.name;
  const std::string& version = entry->second.version;
  const std::filesystem::path destination =
      xe::filesystem::GetDashboardFolder() / canonical;
  const std::string cached = CachedModuleVersion(destination);
  if (cached == version) {
    return canonical;
  }
  XELOGI("XdfLoadXex: '{}' is {} - hub has {}", canonical,
         cached.empty() ? "not cached" : "version " + cached, version);
  FetchDashModule(canonical, version);
  return canonical;
}

// A module the hub serves is downloaded into the Dashboard folder while the
// dashboard is already running - after every device over that folder listed
// its files at mount, so none of them can see it until the next launch
// (2026-11-03: Dash.PrivacyUI.xex was fetched, then "no such module" on the
// very next line). Such modules resolve through a device of our own over the
// same folder, which is told about each file as it is asked for.
static std::string ResolveHubModule(vfs::VirtualFileSystem* file_system,
                                    const std::string& file_name) {
  constexpr std::string_view kDevice = "\\Device\\NexiaDashModules";
  vfs::HostPathDevice* device = nullptr;
  if (vfs::Entry* root =
          file_system->ResolvePath(std::string(kDevice) + "\\")) {
    device = static_cast<vfs::HostPathDevice*>(root->device());
  } else {
    auto created = std::make_unique<vfs::HostPathDevice>(
        kDevice, xe::filesystem::GetDashboardFolder(), true);
    if (!created->Initialize()) {
      return {};
    }
    device = created.get();
    if (!file_system->RegisterDevice(std::move(created))) {
      return {};
    }
  }
  if (!device->AddRootFile(file_name)) {
    return {};
  }
  const std::string path = fmt::format("{}\\{}", kDevice, file_name);
  return file_system->ResolvePath(path) ? path : std::string();
}

// A channel package the hub publishes (Nexia.Social.xzp). The online manifest
// names it as <definitionpath>channel://Nexia.Social.xzp; a channel:// name
// that is not one of the dash's three built-ins (table at dash.xex 0x9295B850)
// is opened as a FILE package, "file://%S" (0x927CDEF8). Whatever path that
// open uses, a .xzp file name the hub's module manifest lists is fetched when
// stale and opened from \Device\NexiaDashModules - so the channel ships like
// the dash's .lex modules do, from the hub, with no emulator release.
std::string DashChannelPackageRedirect(const std::string& guest_path) {
  const size_t cut = guest_path.find_last_of("\\/:");
  const std::string file_name =
      cut == std::string::npos ? guest_path : guest_path.substr(cut + 1);
  const std::string lowered = xe::utf8::lower_ascii(guest_path);
  if (!xe::utf8::lower_ascii(file_name).ends_with(".xzp") ||
      lowered.starts_with("\\device\\nexiadashmodules\\")) {
    return {};
  }
  const std::string hub_package = EnsureDashModule(file_name);
  if (hub_package.empty()) {
    return {};
  }
  auto* file_system = kernel_state()->file_system();
  const std::string resolved =
      file_system ? ResolveHubModule(file_system, hub_package) : std::string();
  XELOGI("Dash channel package '{}' -> {}", guest_path,
         resolved.empty() ? std::string("not available") : resolved);
  return resolved;
}

dword_result_t XdfLoadXex_entry(lpstring_t name, lpdword_t unk2, dword_t unk3,
                                dword_t flags, dword_t unk5,
                                lpdword_t hmodule_ptr) {
  if (!name || !hmodule_ptr || !flags) {
    return X_E_INVALIDARG;
  }
  const std::string module_name = name.value();
  *hmodule_ptr = 0;

  auto* file_system = kernel_state()->file_system();
  if (!file_system) {
    return X_E_FAIL;
  }

  // Before the resolve, not after a miss: a module we publish has to be the
  // CURRENT one, and a cached older build would otherwise be found and used
  // forever. Costs one map lookup for any module that is not ours.
  const std::string hub_module = EnsureDashModule(module_name);

  // A bare name has no device on it. These modules live beside dash.xex,
  // which is the running title's own device; \Device\Flash is the same
  // folder when the boot animation mounted it.
  std::string resolved;
  for (const std::string& candidate : {module_name, "GAME:\\" + module_name,
                                       "\\Device\\Flash\\" + module_name}) {
    if (file_system->ResolvePath(candidate)) {
      resolved = candidate;
      break;
    }
  }
  if (resolved.empty() && !hub_module.empty()) {
    resolved = ResolveHubModule(file_system, hub_module);
  }
  if (resolved.empty()) {
    XELOGI("XdfLoadXex('{}', flags {:X}): no such module", module_name,
           flags.value());
    return X_HRESULT_FROM_WIN32(X_ERROR_FILE_NOT_FOUND);
  }

  if (auto existing = kernel_state()->GetModule(module_name)) {
    *hmodule_ptr = existing->hmodule_ptr();
    XELOGI("XdfLoadXex('{}') -> already loaded, {:08X}", module_name,
           existing->hmodule_ptr());
    return X_E_SUCCESS;
  }

  auto module = kernel_state()->LoadUserModule(resolved);
  if (!module) {
    XELOGE("XdfLoadXex('{}'): {} would not load", module_name, resolved);
    return X_E_FAIL;
  }
  // LoadUserModule only reads the file in - the imports are bound by
  // FinishLoadingUserModule, exactly as XexLoadImage does it.
  kernel_state()->ApplyTitleUpdate(module);
  const X_STATUS loaded = kernel_state()->FinishLoadingUserModule(module);
  if (XFAILED(loaded)) {
    XELOGE("XdfLoadXex('{}'): FinishLoadingUserModule {:08X}", module_name,
           loaded);
    return X_E_FAIL;
  }
  // In the loader list, as XexLoadImage does, so teardown can drop it.
  kernel_state()->RetainLoaderModule(module);
  *hmodule_ptr = module->hmodule_ptr();
  XELOGI("XdfLoadXex('{}') -> {}, {:08X}", module_name, resolved,
         module->hmodule_ptr());
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XdfLoadXex, kNone, kSketchy);

// ---- Xdf items: the dash's download cache, served by the hub ------------
// A channel package the dash does not have built in is DOWNLOADED: its
// package object (dash.xex vtable 0x92102D28, 0x927C5F70) asks
// XdfGetExpectedDownloadSize(name, &size), allocates that, then
// XdfGetItem(name, buffer, size, &overlapped, 0) - or XdfCacheItem(name,
// &overlapped, 1) to only cache it. On a console these came from Live; here
// they are the hub's module store, the same one XdfLoadXex uses
// (src/dash/modules + manifest.txt, fetched into Dashboard\ when stale).
// 0x8000000A from a call makes the dash wait on the overlapped (0x927C5ED0).

static std::filesystem::path XdfItemPath(const std::string& item_name) {
  const std::string canonical = EnsureDashModule(item_name);
  const std::filesystem::path file =
      xe::filesystem::GetDashboardFolder() /
      (canonical.empty() ? item_name : canonical);
  std::error_code ec;
  if (!IsSafeModuleName(item_name) ||
      !std::filesystem::is_regular_file(file, ec)) {
    return {};
  }
  return file;
}

dword_result_t XdfGetExpectedDownloadSize_entry(lpstring_t name,
                                                lpdword_t size_ptr) {
  if (!name || !size_ptr) {
    return X_E_INVALIDARG;
  }
  const std::string item_name = name.value();
  const std::filesystem::path file = XdfItemPath(item_name);
  std::error_code ec;
  const uint64_t size = file.empty() ? 0 : std::filesystem::file_size(file, ec);
  if (file.empty() || ec || size > 0xFFFFFFFFull) {
    XELOGI("XdfGetExpectedDownloadSize('{}'): not on the hub", item_name);
    return X_HRESULT_FROM_WIN32(X_ERROR_FILE_NOT_FOUND);
  }
  *size_ptr = static_cast<uint32_t>(size);
  XELOGI("XdfGetExpectedDownloadSize('{}') -> {} bytes", item_name, size);
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XdfGetExpectedDownloadSize, kNone, kSketchy);

dword_result_t XdfGetItem_entry(lpstring_t name, lpvoid_t buffer,
                                dword_t buffer_size,
                                pointer_t<XAM_OVERLAPPED> overlapped,
                                dword_t flags) {
  if (!name || !buffer) {
    return X_E_INVALIDARG;
  }
  const std::string item_name = name.value();
  const std::filesystem::path file = XdfItemPath(item_name);
  std::vector<uint8_t> bytes;
  if (!file.empty()) {
    std::ifstream stream(file, std::ios::binary);
    bytes.assign(std::istreambuf_iterator<char>(stream),
                 std::istreambuf_iterator<char>());
  }
  const X_RESULT result = bytes.empty() || bytes.size() > buffer_size
                              ? X_ERROR_FILE_NOT_FOUND
                              : X_ERROR_SUCCESS;
  if (result == X_ERROR_SUCCESS) {
    std::memcpy(buffer.as<uint8_t*>(), bytes.data(), bytes.size());
  }
  XELOGI("XdfGetItem('{}', {} byte buffer) -> {}", item_name,
         buffer_size.value(),
         result == X_ERROR_SUCCESS ? fmt::format("{} bytes", bytes.size())
                                   : std::string("not available"));
  if (overlapped) {
    kernel_state()->CompleteOverlappedImmediate(overlapped, result);
  }
  return result == X_ERROR_SUCCESS ? X_E_SUCCESS : X_HRESULT_FROM_WIN32(result);
}
DECLARE_XAM_EXPORT1(XdfGetItem, kNone, kSketchy);

dword_result_t XdfCacheItem_entry(lpstring_t name,
                                  pointer_t<XAM_OVERLAPPED> overlapped,
                                  dword_t flags) {
  if (!name) {
    return X_E_INVALIDARG;
  }
  const std::string item_name = name.value();
  const bool cached = !XdfItemPath(item_name).empty();
  XELOGI("XdfCacheItem('{}') -> {}", item_name,
         cached ? "cached" : "not available");
  const X_RESULT result = cached ? X_ERROR_SUCCESS : X_ERROR_FILE_NOT_FOUND;
  if (overlapped) {
    kernel_state()->CompleteOverlappedImmediate(overlapped, result);
  }
  return cached ? X_E_SUCCESS : X_HRESULT_FROM_WIN32(result);
}
DECLARE_XAM_EXPORT1(XdfCacheItem, kNone, kSketchy);

// Tears the dash's app stack down. Called on the failure path out of a hub
// app launch, so leaving it undefined turned one failure into two.
dword_result_t XamAppUnloadStack_entry(dword_t flags) { return X_E_SUCCESS; }
DECLARE_XAM_EXPORT1(XamAppUnloadStack, kNone, kStub);

void Mw3GametypeDumpTick();  // mw3_gametype_dump.cc

void XamLoaderTerminateTitle_entry() {
  // Last-moment capture: dump MW3's gametype registry (if populated) right
  // before the title tears down / self-relaunches.
  Mw3GametypeDumpTick();
  // This function does not return.
  kernel_state()->TerminateTitle();
}
DECLARE_XAM_EXPORT1(XamLoaderTerminateTitle, kNone, kSketchy);

uint32_t XamAllocImpl(uint32_t flags, uint32_t size,
                      xe::be<uint32_t>* out_ptr) {
  if (flags & 0x00100000) {  // HEAP_ZERO_memory used unless this flag
    // do nothing!
    // maybe we ought to fill it with nonzero garbage, but otherwise this is a
    // flag we can safely ignore
  }

  // Allocate from the heap. Not sure why XAM does this specially, perhaps
  // it keeps stuff in a separate heap?
  // chrispy: there is a set of different heaps it uses, an array of them. the
  // top 4 bits of the 32 bit flags seems to select the heap
  uint32_t ptr = kernel_state()->memory()->SystemHeapAlloc(size);
  *out_ptr = ptr;

  return X_ERROR_SUCCESS;
}

dword_result_t XamAlloc_entry(dword_t flags, dword_t size, lpdword_t out_ptr) {
  return XamAllocImpl(flags, size, out_ptr);
}
DECLARE_XAM_EXPORT1(XamAlloc, kMemory, kImplemented);

static const unsigned short XamPhysicalProtTable[4] = {
    X_PAGE_READONLY, X_PAGE_READWRITE | X_PAGE_NOCACHE, X_PAGE_READWRITE,
    X_PAGE_WRITECOMBINE | X_PAGE_READWRITE};

dword_result_t XamAllocEx_entry(dword_t phys_flags, dword_t flags, dword_t size,
                                lpdword_t out_ptr, const ppc_context_t& ctx) {
  if ((flags & 0x40000000) == 0) {
    return XamAllocImpl(flags, size, out_ptr);
  }

  uint32_t flags_remapped = phys_flags;
  if ((phys_flags & 0xF000000) == 0) {
    // setting default alignment
    flags_remapped = 0xC000000 | phys_flags & 0xF0FFFFFF;
  }

  uint32_t result = xboxkrnl::xeMmAllocatePhysicalMemoryEx(
      2, size, XamPhysicalProtTable[(flags_remapped >> 28) & 0b11], 0,
      0xFFFFFFFF, 1 << ((flags_remapped >> 24) & 0xF));

  if (result && (flags_remapped & 0x40000000) != 0) {
    memset(ctx->TranslateVirtual<uint8_t*>(result), 0, size);
  }

  *out_ptr = result;
  return result ? 0 : 0x8007000E;
}
DECLARE_XAM_EXPORT1(XamAllocEx, kMemory, kImplemented);

dword_result_t XamFree_entry(lpdword_t ptr) {
  kernel_state()->memory()->SystemHeapFree(ptr.guest_address());

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamFree, kMemory, kImplemented);

// --- Xbox LIVE token / demand shim -----------------------------------------
// The NXE dashboard's Live-gated content (e.g. the Epix / XMan channel) brings
// up a Live "demand" and requests an auth token before it will XHTTP-fetch the
// content. On hardware these are serviced by the Live logon subsystem; Nexia
// runs Live through the hub, so we synthesise a local token here -- enough to
// satisfy the dashboard's token checks and let the fetch proceed. A hub-issued
// token can replace the synth later without changing any callers.

// XamGetCurrentDemand(unk, unk): returns whether a Live service "demand" is
// active. The dashboard's Epix content-state code (dash 0x9231C7F0) does
// `if (XamGetCurrentDemand() != 0) skip;` around the block that sets the
// 0x8B010006 "content refresh came back empty" status; reporting an ACTIVE
// demand (non-zero) makes it skip that block, suppressing the popup. Every
// caller checks the result as a boolean, so the exact value is not inspected.
dword_result_t XamGetCurrentDemand_entry(dword_t unk1, dword_t unk2) {
  return 1;
}
DECLARE_XAM_EXPORT1(XamGetCurrentDemand, kNone, kImplemented);

// XamDemand(demand_id, ...): assert a Live service demand. Succeed.
dword_result_t XamDemand_entry(dword_t demand_id, dword_t unk1, dword_t unk2) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamDemand, kNone, kImplemented);

// The synthesised token object. The dashboard only checks token+0x04 and
// token+0x08 are non-zero and later releases it via XamFreeToken; it does not
// inspect the contents further (the hub does not validate the token yet).
struct X_XAM_TOKEN {
  xe::be<uint32_t> size;         // +0x00 total object size
  xe::be<uint32_t> data_length;  // +0x04 token length (must be non-zero)
  xe::be<uint32_t> data_ptr;     // +0x08 -> token bytes (must be non-zero)
  xe::be<uint32_t> reserved;     // +0x0C
  char data[0x20];               // +0x10 token bytes
};

// Tokens we have handed to the guest: base address -> block size. XamGetToken
// (xam_net.cc) registers through RegisterIssuedToken, so one XamFreeToken can
// serve both issuers.
static std::mutex issued_tokens_mutex;
static std::unordered_map<uint32_t, uint32_t> issued_tokens;

void RegisterIssuedToken(uint32_t token_ptr, uint32_t size) {
  if (!token_ptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(issued_tokens_mutex);
  issued_tokens[token_ptr] = size;
}

dword_result_t XamRequestToken_entry(dword_t signin_state,
                                     dword_t xuid_or_index, lpvoid_t service_id,
                                     dword_t flags, lpdword_t token_out,
                                     dword_t overlapped) {
  if (!token_out) {
    return X_E_INVALIDARG;
  }

  const uint32_t size = sizeof(X_XAM_TOKEN);
  const uint32_t token_ptr = kernel_state()->memory()->SystemHeapAlloc(size);
  if (!token_ptr) {
    *token_out = 0;
    return 0x8007000E;  // E_OUTOFMEMORY
  }

  auto token =
      kernel_state()->memory()->TranslateVirtual<X_XAM_TOKEN*>(token_ptr);
  std::memset(token, 0, size);
  static const char kToken[] = "NEXIA-LIVE-TOKEN";
  std::memcpy(token->data, kToken, sizeof(kToken));
  token->size = size;
  token->data_length = static_cast<uint32_t>(sizeof(kToken));
  token->data_ptr = token_ptr + offsetof(X_XAM_TOKEN, data);

  RegisterIssuedToken(token_ptr, size);
  *token_out = token_ptr;
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamRequestToken, kNone, kImplemented);

dword_result_t XamFreeToken_entry(dword_t token_ptr) {
  if (!token_ptr) {
    return X_ERROR_SUCCESS;
  }

  uint32_t size = 0;
  {
    std::lock_guard<std::mutex> lock(issued_tokens_mutex);
    auto it = issued_tokens.find(token_ptr);
    if (it == issued_tokens.end()) {
      // Not a live token of ours: a double free, or a pointer from somewhere
      // else entirely. Releasing it would fail inside the heap and log an
      // error for an address we never owned, so say so and stop here.
      XELOGW("XamFreeToken: {:08X} is not a token we issued; ignoring",
             token_ptr.value());
      return X_ERROR_SUCCESS;
    }
    size = it->second;
    issued_tokens.erase(it);
  }

  // A token's bytes may live inside the block (XamRequestToken) or in their own
  // allocation (XamGetToken). Free the separate one, never the interior one.
  auto* token =
      kernel_state()->memory()->TranslateVirtual<X_XAM_TOKEN*>(token_ptr);
  const uint32_t data_ptr = token->data_ptr;
  if (data_ptr && (data_ptr < token_ptr || data_ptr >= token_ptr + size)) {
    kernel_state()->memory()->SystemHeapFree(data_ptr);
  }

  kernel_state()->memory()->SystemHeapFree(token_ptr);
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamFreeToken, kNone, kImplemented);

dword_result_t XamQueryLiveHiveW_entry(
    lpu16string_t name, lpvoid_t out_buf, dword_t out_size,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!name || !out_buf || !out_size) {
    return X_E_INVALIDARG;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    extended_error = X_ERROR_SUCCESS;
    length = 0;

    char16_t* dst =
        kernel_memory()->TranslateVirtual<char16_t*>(out_buf.guest_address());
    // out_size is a byte capacity; the buffer holds UTF-16 code units.
    const size_t capacity = out_size / sizeof(char16_t);
    std::memset(dst, 0, out_size);

    std::string value;
    const std::string key = xe::to_utf8(name.value());
    if (!QueryLiveHiveValue(key, value)) {
      XELOGI("Unknown Live hive feature (W): {}", key);
    }

    if (capacity) {
      xe::string_util::copy_and_swap_truncating(dst, xe::to_utf16(value),
                                                capacity);
    }

    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    X_RESULT result = run(extended_error, length);
    return result == X_ERROR_SUCCESS ? result : extended_error;
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamQueryLiveHiveW, kNone, kStub);

// http://www.noxa.org/blog/2011/02/28/building-an-xbox-360-emulator-part-3-feasibilityos/
// http://www.noxa.org/blog/2011/08/13/building-an-xbox-360-emulator-part-5-xex-files/
dword_result_t RtlSleep_entry(dword_t dwMilliseconds, dword_t bAlertable) {
  uint64_t delay{};

  // Convert the delay time to 100-nanosecond intervals
  delay = dwMilliseconds == -1 ? LLONG_MAX
                               : static_cast<int64_t>(-10000) * dwMilliseconds;

  X_STATUS result = xboxkrnl::KeDelayExecutionThread(MODE::UserMode, bAlertable,
                                                     &delay, nullptr);

  // If the delay was interrupted by an APC, keep delaying the thread
  while (bAlertable && result == X_STATUS_ALERTED) {
    result = xboxkrnl::KeDelayExecutionThread(MODE::UserMode, bAlertable,
                                              &delay, nullptr);
  }

  return result == X_STATUS_SUCCESS ? X_STATUS_SUCCESS : X_STATUS_USER_APC;
}
DECLARE_XAM_EXPORT1(RtlSleep, kNone, kImplemented);

dword_result_t SleepEx_entry(dword_t dwMilliseconds, dword_t bAlertable) {
  return RtlSleep_entry(dwMilliseconds, bAlertable);
}
DECLARE_XAM_EXPORT1(SleepEx, kNone, kImplemented);

// https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-sleep
void Sleep_entry(dword_t dwMilliseconds) {
  RtlSleep_entry(dwMilliseconds, false);
}
DECLARE_XAM_EXPORT1(Sleep, kNone, kImplemented);

// https://learn.microsoft.com/en-us/windows/win32/api/sysinfoapi/nf-sysinfoapi-gettickcount
dword_result_t GetTickCount_entry() { return Clock::QueryGuestUptimeMillis(); }
DECLARE_XAM_EXPORT1(GetTickCount, kNone, kImplemented);

dword_result_t RtlSetLastNTError_entry(dword_t error_code) {
  const uint32_t result =
      xe::kernel::xboxkrnl::xeRtlNtStatusToDosError(error_code);
  XThread::SetLastError(result);

  return result;
}
DECLARE_XAM_EXPORT1(RtlSetLastNTError, kNone, kImplemented);

dword_result_t RtlGetLastError_entry() { return XThread::GetLastError(); }
DECLARE_XAM_EXPORT1(RtlGetLastError, kNone, kImplemented);

dword_result_t XGetOverlappedExtendedError_entry(
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!overlapped_ptr) {
    return XThread::GetLastError();
  }
  if (overlapped_ptr->result == X_ERROR_IO_PENDING) {
    return X_ERROR_IO_INCOMPLETE;
  }
  return static_cast<uint32_t>(overlapped_ptr->extended_error);
}
DECLARE_XAM_EXPORT1(XGetOverlappedExtendedError, kNone, kImplemented);

dword_result_t GetLastError_entry() { return RtlGetLastError_entry(); }
DECLARE_XAM_EXPORT1(GetLastError, kNone, kImplemented);

dword_result_t GetModuleHandleA_entry(lpstring_t module_name) {
  xe::be<uint32_t> module_ptr = 0;
  const X_STATUS error_code = xe::kernel::xboxkrnl::XexGetModuleHandle(
      module_name ? module_name.value() : "", &module_ptr);

  if (XFAILED(error_code)) {
    RtlSetLastNTError_entry(error_code);

    return NULL;
  }

  return (uint32_t)module_ptr;
}
DECLARE_XAM_EXPORT1(GetModuleHandleA, kNone, kImplemented);

dword_result_t XapipCreateThread_entry(
    lpdword_t thread_attributes, dword_t stack_size, lpvoid_t start_address,
    lpvoid_t parameter, dword_t creation_flags, dword_t thread_processor,
    lpdword_t thread_id) {
  uint32_t flags = (creation_flags >> 2) & 1;

  if (thread_processor != -1) {
    flags |= 1 << thread_processor << 24;
  }

  xe::be<uint32_t> result = 0;

  const X_STATUS error_code = xe::kernel::xboxkrnl::ExCreateThread(
      &result, stack_size, thread_id, start_address, parameter, 0, flags);

  if (XFAILED(error_code)) {
    RtlSetLastNTError_entry(error_code);

    return NULL;
  }

  return (uint32_t)result;
}
DECLARE_XAM_EXPORT1(XapipCreateThread, kNone, kImplemented);

dword_result_t CreateThread_entry(lpdword_t lpThreadAttributes,
                                  dword_t dwStackSize, lpvoid_t lpStartAddress,
                                  lpvoid_t lpParameter, dword_t dwCreationFlags,
                                  lpdword_t lpThreadId) {
  return XapipCreateThread_entry(lpThreadAttributes, dwStackSize,
                                 lpStartAddress, lpParameter, dwCreationFlags,
                                 -1, lpThreadId);
}
DECLARE_XAM_EXPORT1(CreateThread, kNone, kImplemented);

dword_result_t CloseHandle_entry(dword_t hObject) {
  const X_STATUS error_code = xe::kernel::xboxkrnl::NtClose(hObject);

  if (XFAILED(error_code)) {
    RtlSetLastNTError_entry(error_code);

    return false;
  }

  return true;
}
DECLARE_XAM_EXPORT1(CloseHandle, kNone, kImplemented);

dword_result_t ResumeThread_entry(dword_t hThread) {
  uint32_t suspend_count;
  const X_STATUS error_code =
      xe::kernel::xboxkrnl::NtResumeThread(hThread, &suspend_count);

  if (XFAILED(error_code)) {
    RtlSetLastNTError_entry(error_code);

    return -1;
  }

  return suspend_count;
}
DECLARE_XAM_EXPORT1(ResumeThread, kNone, kImplemented);

void ExitThread_entry(dword_t exit_code) {
  xe::kernel::xboxkrnl::ExTerminateThread(exit_code);
}
DECLARE_XAM_EXPORT1(ExitThread, kNone, kImplemented);

dword_result_t GetCurrentThreadId_entry() {
  return XThread::GetCurrentThread()->GetCurrentThreadId();
}
DECLARE_XAM_EXPORT1(GetCurrentThreadId, kNone, kImplemented);

dword_result_t XapiFormatTimeOut_entry(lpqword_t result,
                                       dword_t dwMilliseconds) {
  auto timeout = XObject::MsToTimeoutTicks(dwMilliseconds);
  if (!timeout) {
    return 0;
  }

  *result = static_cast<uint64_t>(*timeout);
  return result.guest_address();
}
DECLARE_XAM_EXPORT1(XapiFormatTimeOut, kNone, kImplemented);

dword_result_t WaitForSingleObjectEx_entry(dword_t hHandle,
                                           dword_t dwMilliseconds,
                                           dword_t bAlertable) {
  auto timeout = XObject::MsToTimeoutTicks(dwMilliseconds);
  uint64_t timeout_ticks = timeout ? static_cast<uint64_t>(*timeout) : 0;
  uint64_t* timeout_ptr = timeout ? &timeout_ticks : nullptr;

  X_STATUS result =
      xboxkrnl::NtWaitForSingleObjectEx(hHandle, 1, bAlertable, timeout_ptr);

  while (bAlertable && result == X_STATUS_ALERTED) {
    result =
        xboxkrnl::NtWaitForSingleObjectEx(hHandle, 1, bAlertable, timeout_ptr);
  }

  if (XFAILED(result)) {
    RtlSetLastNTError_entry(result);
    return -1;
  }

  return result;
}
DECLARE_XAM_EXPORT1(WaitForSingleObjectEx, kNone, kImplemented);

dword_result_t WaitForSingleObject_entry(dword_t hHandle,
                                         dword_t dwMilliseconds) {
  return WaitForSingleObjectEx_entry(hHandle, dwMilliseconds, 0);
}
DECLARE_XAM_EXPORT1(WaitForSingleObject, kNone, kImplemented);

dword_result_t lstrlenW_entry(lpu16string_t string) {
  // wcslen?
  if (string) {
    return (uint32_t)string.value().length();
  }

  return NULL;
}
DECLARE_XAM_EXPORT1(lstrlenW, kNone, kImplemented);

dword_result_t XGetAudioFlags_entry() {
  if (cvars::avpack == 2) {
    return 2;
  }

  const auto audio_flags = kernel_state()->xconfig()->ReadSetting<uint32_t>(
      XCONFIG_USER_CATEGORY,
      XCONFIG_USER_CATEGORY_ENTRIES::XCONFIG_USER_AUDIO_FLAGS);

  return audio_flags ? audio_flags : 0x10000 | 0x1;
}
DECLARE_XAM_EXPORT1(XGetAudioFlags, kNone, kImplemented);

/*
        todo: this table should instead be pointed to by a member of kernel
   state and initialized along with the process
*/
static int32_t XamRtlRandomTable[128] = {
    1284227242, 1275210071, 573735546,  790525478,  2139871995, 1547161642,
    179605362,  789336058,  688789844,  1801674531, 1563985344, 1957994488,
    1364589140, 1645522239, 287218729,  606747145,  1972579041, 1085031214,
    1425521274, 1482476501, 1844823847, 57989841,   1897051121, 1935655697,
    1078145449, 1960408961, 1682526488, 842925246,  1500820517, 1214440339,
    1647877149, 682003330,  261478967,  2052111302, 162531612,  583907252,
    1336601894, 1715567821, 413027322,  484763869,  1383384898, 1004336348,
    764733703,  854245398,  651377827,  1614895754, 838170752,  1757981266,
    602609370,  1644491937, 926492609,  220523388,  115176313,  725345543,
    261903793,  746137067,  920026266,  1123561945, 1580818891, 1708537768,
    616249376,  1292428093, 562591055,  343818398,  1788223648, 1659004503,
    2077806209, 299502267,  1604221776, 602162358,  630328440,  1606980848,
    1580436667, 1078081533, 492894223,  839522115,  1979792683, 117609710,
    1767777339, 1454471165, 1965331169, 1844237615, 308236825,  329068152,
    412668190,  796845957,  1303643608, 436374069,  1677128483, 527237240,
    813497703,  1060284298, 1770027372, 1177238915, 884357618,  1409082233,
    1958367476, 448539723,  1592454029, 861567501,  963894560,  73586283,
    362288127,  507921405,  113007714,  823518204,  152049171,  1202660629,
    1326574676, 2025429265, 1035525444, 515967899,  1532298954, 2000478354,
    1450960922, 1417001333, 2049760794, 1229272821, 879983540,  1993962763,
    706699826,  776561741,  2111687655, 1343024091, 1637723038, 1220945662,
    484061587,  1390067357};

/*
        Follows xam exactly, the updates to the random table are probably racy.
*/
dword_result_t RtlRandom_entry(lpdword_t seed_out) {
  int32_t table_seed_new = (0x7FFFFFED * *seed_out + 0x7FFFFFC3) % 0x7FFFFFFF;
  *seed_out = table_seed_new;
  uint32_t param_seed_new =
      (0x7FFFFFED * table_seed_new + 0x7FFFFFC3) % 0x7FFFFFFFu;
  *seed_out = param_seed_new;

  int32_t* update_table_position = &XamRtlRandomTable[param_seed_new & 0x7F];

  int32_t result = *update_table_position;
  *update_table_position = table_seed_new;
  return result;
}

DECLARE_XAM_EXPORT1(RtlRandom, kNone, kImplemented);

dword_result_t Refresh_entry() { return X_ERROR_SUCCESS; }
DECLARE_XAM_EXPORT1(Refresh, kNone, kStub);

dword_result_t XamIsSystemExperienceTitleId_entry(dword_t title_id) {
  return IsSystemExperienceTitle(title_id);
}
DECLARE_XAM_EXPORT1(XamIsSystemExperienceTitleId, kNone, kImplemented);

dword_result_t XamIsSystemTitleId_entry(dword_t title_id) {
  return IsSystemTitle(title_id);
}
DECLARE_XAM_EXPORT1(XamIsSystemTitleId, kNone, kImplemented);

dword_result_t XamIsXbox1TitleId_entry(dword_t title_id) {
  return IsOriginalXboxTitle(title_id);
}
DECLARE_XAM_EXPORT1(XamIsXbox1TitleId, kNone, kImplemented);

dword_result_t XamIsChildAccountSignedIn_entry() {
  for (uint32_t i = 0; i < XUserMaxUserCount; i++) {
    const auto& profile = kernel_state()->xam_state()->GetUserProfile(i);
    if (profile && profile->IsParentalControlled()) {
      return true;
    }
  }

  return false;
}
DECLARE_XAM_EXPORT1(XamIsChildAccountSignedIn, kNone, kImplemented);

void XamSetActiveDashAppInfo_entry(pointer_t<X_DASH_APP_INFO> dash_app) {
  if (!dash_app) {
    kernel_state()->xam_state()->dash_app_info_ = {};
    return;
  }
  std::memcpy(&kernel_state()->xam_state()->dash_app_info_, dash_app,
              sizeof(X_DASH_APP_INFO));
}
DECLARE_XAM_EXPORT1(XamSetActiveDashAppInfo, kNone, kImplemented);

void XamGetActiveDashAppInfo_entry(pointer_t<X_DASH_APP_INFO> dash_app) {
  if (!dash_app) {
    return;
  }
  std::memcpy(dash_app, &kernel_state()->xam_state()->dash_app_info_,
              sizeof(X_DASH_APP_INFO));
}
DECLARE_XAM_EXPORT1(XamGetActiveDashAppInfo, kNone, kImplemented);

dword_result_t XamGetDashBackstackData_entry(
    pointer_t<X_DASH_BACKSTACK_DATA> backstack_data, lpdword_t count) {
  auto xam_state_ = kernel_state()->xam_state();
  uint32_t total = xam_state_->dash_backstack_nodes_count_;
  if (total) {
    if (*count <= total) {
      total = *count;
    }
    std::memcpy(backstack_data, &xam_state_->dash_backstack_data_,
                sizeof(X_DASH_BACKSTACK_DATA) * total);
    xam_state_->dash_backstack_nodes_count_ = 0;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamGetDashBackstackData, kNone, kImplemented);

void XampWebInstrumentationSetProfileCounts_entry(dword_t live_profiles,
                                                  dword_t local_profiles,
                                                  dword_t adult_profiles,
                                                  dword_t child_profiles) {}
DECLARE_XAM_EXPORT1(XampWebInstrumentationSetProfileCounts, kUserProfiles,
                    kStub);

dword_result_t XamDoesOmniNeedConfiguration_entry() { return 0; }
DECLARE_XAM_EXPORT1(XamDoesOmniNeedConfiguration, kNone, kStub);

dword_result_t XamFirstRunExperienceShouldRun_entry() { return 0; }
DECLARE_XAM_EXPORT1(XamFirstRunExperienceShouldRun, kNone, kStub);

dword_result_t QueryPerformanceFrequency_entry(lpqword_t query) {
  // Copied from KeQueryPerformanceFrequency
  uint64_t result = Clock::guest_tick_frequency();
  *query = static_cast<uint32_t>(result);
  return 1;
}
DECLARE_XAM_EXPORT1(QueryPerformanceFrequency, kNone, kImplemented);

void GetSystemTimeAsFileTime_entry(lpqword_t time_ptr,
                                   const ppc_context_t& ctx) {
  if (time_ptr) {
    // Copied from KeQuerySystemTime
    // update the timestamp bundle to the time we queried.
    // this is a race, but i don't of any sw that requires it, it just seems
    // like we ought to keep it consistent with ketimestampbundle in case
    // something uses this function, but also reads it directly
    uint32_t ts_bundle = ctx->kernel_state->GetKeTimestampBundle();
    uint64_t time = Clock::QueryGuestSystemTime();
    // todo: cmpxchg?
    ctx->TranslateVirtual<X_TIME_STAMP_BUNDLE*>(ts_bundle)->system_time =
        xe::byte_swap(time);
    *time_ptr = time;
  }
}
DECLARE_XAM_EXPORT1(GetSystemTimeAsFileTime, kNone, kImplemented);

dword_result_t XamIsIptvEnabled_entry() {
  const bool iptv_enabled =
      kernel_state()->xconfig()->ReadSetting<uint32_t>(
          X_CONFIG_CATEGORY::XCONFIG_USER_CATEGORY, XCONFIG_USER_RETAIL_FLAGS) &
      X_RETAIL_FLAGS::IPTVEnabled;

  return !iptv_enabled ? X_E_FAIL : X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamIsIptvEnabled, kNone, kImplemented);

dword_result_t XamIptvGetServiceName_entry(lpdword_t service_name_ptr) {
  auto address = kernel_state()->xam_state()->GetIptvNameAddress();
  auto buffer = kernel_state()->memory()->TranslateVirtual(address);
  char16_t* data_ptr = reinterpret_cast<char16_t*>(buffer);
  kernel_state()->xconfig()->ReadSetting(
      X_CONFIG_CATEGORY::XCONFIG_IPTV_CATEGORY,
      XCONFIG_IPTV_SERVICE_PROVIDER_NAME, data_ptr);
  if (*data_ptr == u'\0') {
    xe::string_util::copy_and_swap_truncating(data_ptr, u"Nexia TV", 9);
  }
  *service_name_ptr = address;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamIptvGetServiceName, kNone, kImplemented);

dword_result_t XamGetDvrStorage_entry(lpdword_t dvr_storage,
                                      lpdword_t used_dvr_storage,
                                      lpdword_t hdd_unused_space) {
  *dvr_storage = 0;
  *used_dvr_storage = 0;
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamGetDvrStorage, kNone, kStub);

dword_result_t XamSetDvrStorage_entry(
    dword_t dvr_storage_size, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamSetDvrStorage, kNone, kStub);

namespace {
// xam's common strings: XamStrings.xus in the console's xamstrings package, a
// kind-2 .xus (bare UTF-8 strings, the ordinal is the key). Read once.
// Verified against the dash's Turn Off (EcShutdownConsole): 0x110 is "Turn Off
// Console", 0xB "Cancel", 0x113 "Turning off the console will also turn off
// all controllers." - the two buttons and the text of its confirmation.
const std::vector<std::string>& CommonStrings() {
  static const std::vector<std::string> strings = []() {
    std::vector<std::string> out;
    const auto path = xui::DefaultAssetDirectory() / "xamstrings.xzp";
    std::ifstream file(path, std::ios::binary);
    std::vector<uint8_t> package((std::istreambuf_iterator<char>(file)),
                                 std::istreambuf_iterator<char>());
    if (!file.good() && !file.eof()) {
      package.clear();
    }
    if (package.empty()) {
      XELOGE("XamLookupCommonStringByIndex: cannot read {}",
             xe::path_to_utf8(path));
      return out;
    }
    std::vector<xui::PackageEntry> entries;
    const xui::PackageEntry* table = nullptr;
    if (xui::OpenPackage(package.data(), package.size(), &entries)) {
      table = xui::FindPackageEntry(entries, "XamStrings.xus");
    }
    if (!table || table->size < 12 ||
        std::memcmp(table->data, "XUIS", 4) != 0 || table->data[5] != 2) {
      XELOGE("XamLookupCommonStringByIndex: no kind-2 XamStrings.xus in {}",
             xe::path_to_utf8(path));
      return out;
    }
    const uint16_t count = xe::load_and_swap<uint16_t>(table->data + 10);
    size_t at = 12;
    for (uint16_t i = 0; i < count && at < table->size; ++i) {
      const auto* start = reinterpret_cast<const char*>(table->data + at);
      const size_t length = strnlen(start, table->size - at);
      out.emplace_back(start, length);
      at += length + 1;
    }
    return out;
  }();
  return strings;
}
}  // namespace

// Returns a pointer to the string, which the caller treats as xam's own and
// never frees. Each one is copied into guest memory once and handed out from
// then on. 0 for an index the table does not have, as before.
dword_result_t XamLookupCommonStringByIndex_entry(dword_t string_index) {
  static std::mutex lock;
  static std::unordered_map<uint32_t, uint32_t> guest_strings;

  const auto& strings = CommonStrings();
  const uint32_t index = string_index;
  if (index >= strings.size()) {
    return 0;
  }

  std::lock_guard guard(lock);
  if (const auto it = guest_strings.find(index); it != guest_strings.end()) {
    return it->second;
  }
  const std::u16string text = xe::to_utf16(strings[index]);
  const uint32_t bytes = static_cast<uint32_t>((text.size() + 1) * 2);
  const uint32_t address = kernel_state()->memory()->SystemHeapAlloc(bytes);
  if (!address) {
    return 0;
  }
  xe::string_util::copy_and_swap_truncating(
      kernel_memory()->TranslateVirtual<char16_t*>(address), text,
      text.size() + 1);
  guest_strings.emplace(index, address);
  return address;
}
DECLARE_XAM_EXPORT1(XamLookupCommonStringByIndex, kNone, kImplemented);

dword_result_t XamUpdateGetBaseSystemVersion_entry() {
  return kBaseKernelBuildVersion;
}
DECLARE_XAM_EXPORT1(XamUpdateGetBaseSystemVersion, kNone, kStub);

dword_result_t XamUpdateGetCurrentSystemVersion_entry() {
  return kBaseKernelBuildVersion;
}
DECLARE_XAM_EXPORT1(XamUpdateGetCurrentSystemVersion, kNone, kStub);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(Info);
