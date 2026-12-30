/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "third_party/rapidcsv/src/rapidcsv.h"

// clang-format off
// We want to include platform.h first to define NOMINMAX to prevent window.h
// from defining the macros.
#include "xenia/base/platform.h"
#include "third_party/libcurl/include/curl/curl.h"
// clang-format on

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <random>
#include <thread>

// Voice mail travels as base64 PCM. Same encoder XLast already uses.
extern "C" {
#include "third_party/FFmpeg/libavutil/base64.h"
}

#include "third_party/crypto/TinySHA1.hpp"

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/firewall.h"
#include "xenia/base/logging.h"
#include "xenia/base/string_util.h"
#include "xenia/base/threading.h"
#include "xenia/kernel/util/friends_db.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xam/xam_ui.h"
#include "xenia/emulator.h"
#include "xenia/kernel/util/title_update_manager.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/xna/xna_launcher.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/friends_util.h"
#include "xenia/kernel/util/shim_utils.h"

DEFINE_string(api_address, "https://nexia360hub.com/",
              "Nexia Hub Server Address e.g. IP:PORT", "Live");

DEFINE_string(
    api_list, "https://xenia-netplay-2a0298c0e3f4.herokuapp.com/,",
    "Comma delimited list URL1, URL2 (Max 10). Set api_address during runtime.",
    "Live");

DEFINE_bool(logging, false, "Log Network Activity & Stats", "Live");

DEFINE_bool(log_mask_ips, true, "Do not include P2P IPs inside the log",
            "Live");

DEFINE_int32(network_mode, 3,
             "Network mode types: 0 - Offline, 1 - Systemlink, 2 - Xbox Live, "
             "3 - Nexia Hub.",
             "Live");

DEFINE_bool(bind_interface, false,
            "Useful for network Tunnels/VPNs e.g. XLink Kai.", "Live");

DEFINE_bool(xstorage_backend, true,
            "Request XStorage content from backend and fallback locally, "
            "otherwise only use local content.",
            "Live");

DEFINE_bool(
    xstorage_user_data_backend, false,
    "Store user data on backend (not recommended), otherwise fallback locally.",
    "Live");


DEFINE_bool(nexiahub_transport, true,
            "Relay netplay traffic through the Nexia Hub transport when a "
            "direct peer connection is not possible.",
            "Live");

DEFINE_bool(nexiahub_transport_tcp_fallback, true,
            "Fall back to a TCP link with the Nexia Hub relay when UDP cannot "
            "be established. Turn this off to use UDP only, which makes a "
            "blocked or failing UDP path obvious instead of silently costing "
            "the latency a stream adds.",
            "Live");

DEFINE_int32(discord_presence_user_index, 0,
             "User profile index used for Discord rich presence [0, 3].",
             "Live");

using namespace rapidjson;

// TODO:
// libcurl + wolfssl + TLS Support
//
// Use the overlapped task for asynchronous curl requests.
// API endpoint lookup table

// https://patents.google.com/patent/US20060287099A1
namespace xe {
namespace kernel {

XLiveAPI::XLiveAPI() {
  if (cvars::network_mode == NETWORK_MODE::OFFLINE) {
    initialized_ = InitState::Failed;
  }

  if (cvars::logging) {
    PrintLibcurlDetails();
  }
}

XLiveAPI::~XLiveAPI() {
  // Both hold a raw `this` and use libcurl / sockets - stop them before
  // either goes away.
  StopQoSWorker();
  StopMessageNotifications();
  NexiaParty::Get().Stop();
  transport_.Stop();

  // TODO(Adrian): Cleanup libcurl multiplexing handles.
}

void XLiveAPI::PrintLibcurlDetails() {
  curl_version_info_data* curl_info = curl_version_info(CURLVERSION_NOW);

  uint32_t major = (curl_info->version_num >> 16) & 0xFF;
  uint32_t minor = (curl_info->version_num >> 8) & 0xFF;
  uint32_t patch = curl_info->version_num & 0xFF;

  XELOGI("libcurl version {}.{}.{}", major, minor, patch);

  if (curl_info->features & CURL_VERSION_SSL) {
    XELOGI("SSL support: Yes");
  } else {
    assert_always();
    XELOGI("SSL support: No");
  }

  if (curl_info->features & CURL_VERSION_HTTP2) {
    XELOGI("HTTP/2 support: Yes");
  } else {
    XELOGI("HTTP/2 support: No");
  }
}

void XLiveAPI::IpGetConsoleXnAddr(XNADDR* XnAddr_ptr) {
  memset(XnAddr_ptr, 0, sizeof(XNADDR));

  const auto adapter_manager =
      kernel_state()->emulator()->GetNetworkAdapterManager();

  const bool is_WAN_routing = adapter_manager->IsSelectedAdapterWANRouting();
  const auto adapter_local_ip = adapter_manager->GetSelectedAdapterLocalIP();
  const auto xbl_api = kernel_state()->GetXboxLiveAPI();
  const auto user_tracker = kernel_state()->xam_state()->user_tracker();

  // No relay special-casing: the transport carries the game's own addressing
  // inside the envelope, so we advertise our ordinary address and the relay
  // routes on what is in the packet.
  if (user_tracker->LoggedInToLive()) {
    XnAddr_ptr->ina = xbl_api->OnlineIP().sin_addr;
    XnAddr_ptr->inaOnline = xbl_api->OnlineIP().sin_addr;
  } else if (cvars::network_mode == NETWORK_MODE::LAN) {
    XnAddr_ptr->ina = adapter_local_ip.sin_addr;
  }

  if (kernel_state()->xam_state()->user_tracker()->LoggedInToLive()) {
    XnAddr_ptr->wPortOnline = xbl_api->GetPlayerPort();
  }

  XnAddr_ptr->abOnline.platform_type = PLATFORM_TYPE::Xbox360;

  memcpy(XnAddr_ptr->abEnet, GetConsoleMacAddress().raw(),
         MacAddress::MacAddressSize);
}

void XLiveAPI::GetXnAddrFromSessionObject(SessionObjectJSON session,
                                          XNADDR* XnAddr_ptr) {
  memset(XnAddr_ptr, 0, sizeof(XNADDR));

  XnAddr_ptr->inaOnline = ip_to_in_addr(session.HostAddress());
  XnAddr_ptr->ina = ip_to_in_addr(session.HostAddress());

  // On the transport the guest gets a handle minted from the host's XUID rather
  // than an address, so no address has to be resolved back to a player.
  //
  // Per session: the hub reports whether THIS host is actually on the relay
  // (session.Transport(), from the "transport" field). Our client may have NHT
  // enabled globally, but if the host we are joining is not on the transport we
  // must NOT route to a XUID handle it cannot receive -- disable NHT for this
  // session only and fall through to the host's real address below.
  if (cvars::nexiahub_transport && session.XUID_UInt() && session.Transport()) {
    SetSessionHostXuid(session.XUID_UInt());

    in_addr handle = {};
    handle.s_addr = XuidToHandle(session.XUID_UInt());
    XnAddr_ptr->inaOnline = handle;
    XnAddr_ptr->ina = handle;
  }

  const MacAddress mac_address = MacAddress(session.MacAddress());
  memcpy(XnAddr_ptr->abEnet, mac_address.raw(), MacAddress::MacAddressSize);

  XnAddr_ptr->wPortOnline = session.Port();

  // Nexia: seed the port cache from the hub's session record so a joining
  // client can reach the host on its mapped port during the first QoS probe,
  // before any tagged packet has arrived from it.
  if (server_supports_tag && session.Port()) {
    packet_port_cache[XnAddr_ptr->inaOnline.s_addr] = session.Port();
  }

  // 545407F2 will fail to join session if platform type does not match host's
  // platform type
  XnAddr_ptr->abOnline.platform_type = PLATFORM_TYPE::Xbox360;
}

std::vector<std::string> XLiveAPI::ParseAPIList() const {
  if (cvars::api_list.empty()) {
    OVERRIDE_string(api_list, default_public_server_ + ",");
  }

  const uint32_t limit = 10;

  std::vector<std::string> api_addresses =
      ParseDelimitedList(cvars::api_list, limit);

  const std::string api_address = GetApiAddress();

  if (api_addresses.size() < limit) {
    if (std::find(api_addresses.begin(), api_addresses.end(), api_address) ==
        api_addresses.end()) {
      OVERRIDE_string(api_list, cvars::api_list + api_address + ",");
      api_addresses.push_back(api_address);
    }
  }

  // Enforce size limit
  cvars::api_list = BuildCSVFromVector(api_addresses);

  OVERRIDE_string(api_list, cvars::api_list);
  OVERRIDE_string(api_address, cvars::api_address);

  return api_addresses;
}

void XLiveAPI::AddAPIAddress(std::string address) const {
  if (address.back() != '/') {
    address.push_back('/');
  }

  std::vector<std::string> api_addresses = ParseAPIList();

  auto it = std::find(api_addresses.begin(), api_addresses.end(), address);

  if (it == api_addresses.end()) {
    api_addresses.push_back(address);

    cvars::api_list = BuildCSVFromVector(api_addresses);
    OVERRIDE_string(api_list, cvars::api_list);
  }
}

void XLiveAPI::RemoveAPIAddress(std::string address) const {
  if (initialized_ != InitState::Pending) {
    return;
  }

  if (cvars::api_address == default_public_server_) {
    return;
  }

  std::vector<std::string> api_addresses = ParseAPIList();

  auto it = std::find(api_addresses.begin(), api_addresses.end(), address);

  if (it != api_addresses.end()) {
    api_addresses.erase(it);
  }

  cvars::api_list = BuildCSVFromVector(api_addresses);

  if (cvars::api_address == address) {
    OVERRIDE_string(api_address, default_public_server_);
  }

  OVERRIDE_string(api_list, cvars::api_list);
}

void XLiveAPI::SetAPIAddress(std::string address) {
  if (initialized_ == InitState::Pending) {
    OVERRIDE_string(api_address, address);
  }
}

void XLiveAPI::BroadcastNetworkStatus() const {
  switch (cvars::network_mode) {
    case xe::kernel::NETWORK_MODE::OFFLINE: {
      kernel_state()->BroadcastNotification(kXNotificationLiveConnectionChanged,
                                            X_ONLINE_S_LOGON_DISCONNECTED);

      kernel_state()->BroadcastNotification(kXNotificationLiveLinkStateChanged,
                                            0);
    } break;
    case xe::kernel::NETWORK_MODE::LAN: {
      kernel_state()->BroadcastNotification(kXNotificationLiveConnectionChanged,
                                            X_ONLINE_S_LOGON_DISCONNECTED);

      kernel_state()->BroadcastNotification(kXNotificationLiveLinkStateChanged,
                                            1);
    } break;
    case xe::kernel::NETWORK_MODE::XBOXLIVE:
    // Nexia Hub is an Xbox-Live-class online mode; the guest sees the same
    // connection state.
    case xe::kernel::NETWORK_MODE::NEXIAHUB: {
      kernel_state()->BroadcastNotification(
          kXNotificationLiveConnectionChanged,
          X_ONLINE_S_LOGON_CONNECTION_ESTABLISHED);

      kernel_state()->BroadcastNotification(kXNotificationLiveLinkStateChanged,
                                            1);
    } break;
  }
}

void XLiveAPI::SetNetworkMode(uint32_t mode) const {
  OVERRIDE_int32(network_mode, mode);
}

bool XLiveAPI::SelectNetworkMode(uint32_t mode, bool persist) {
  if (!kernel_state()->is_title_open()) {
    return true;
  }

  // Take the user's choice now. RefreshNetworkMode reads this, and the online
  // modes finish asynchronously (StartWhoamiAsync), so leaving it unset made
  // the call report failure and the UI revert the selection.
  if (persist) {
    OVERRIDE_int32(network_mode, mode);
  } else {
    cvars::network_mode = mode;
  }

  if (mode == NETWORK_MODE::OFFLINE) {
    cvars::network_mode = mode;

    DeleteAllSessionsByMac();

    initialized_ = InitState::Failed;
    online_ip_ = {};
    xlsp_servers_cached_ = false;
    qos_payload_cache_.clear();

    BroadcastNetworkStatus();

    return true;
  }

  // Don't automatically upgrade to Xbox-Live if LAN selected.
  bool lan_limit = mode == NETWORK_MODE::LAN;

  if (mode == NETWORK_MODE::NEXIAHUB) {
    // Nexia Hub always talks to the hub, and relies on inbound port forwarding,
    // so pin the API address and enable UPnP when this mode is chosen.
    SetAPIAddress("https://nexia360hub.com/");
    UPnP::SetUPnPState(true);

    if (auto* upnp = kernel_state()->emulator()->GetUPnP()) {
      // Start() defers IGD discovery to its own future, so this doesn't block.
      // Deliberately NOT spawned on a detached thread - it would outlive
      // ShutdownUPnP() at exit and touch a destroyed UPnP object.
      upnp->Start();
    }
  }

  if (mode == NETWORK_MODE::XBOXLIVE || mode == NETWORK_MODE::NEXIAHUB) {
    StartWhoamiAsync();
  }

  RefreshNetworkMode(lan_limit);

  const bool switched_mode = cvars::network_mode == mode;

  if (switched_mode) {
    BroadcastNetworkStatus();
  }

  return switched_mode;
}

void XLiveAPI::SetLogging(bool state) const { OVERRIDE_bool(logging, state); }

void XLiveAPI::SetBindInterface(bool state) const {
  OVERRIDE_bool(bind_interface, state);
}

void XLiveAPI::SetNexiaHubTransport(bool state) {
  OVERRIDE_bool(nexiahub_transport, state);
  if (!state) {
    transport_.Stop();
  } else if (IsConnectedToServer()) {
    StartTransport();
  }
}

void XLiveAPI::SetNexiaHubTransportTcpFallback(bool state) {
  OVERRIDE_bool(nexiahub_transport_tcp_fallback, state);
  // Which link to use is decided once, inside Start(), so changing this while
  // a transport was running only edited a cvar nothing would read again. The
  // dialog offers the checkbox as though it took effect now, so make it so.
  if (cvars::nexiahub_transport && transport_.is_ready()) {
    transport_.Stop();
    StartTransport();
  }
}

std::string XLiveAPI::GetApiAddress() {
  std::vector<std::string> api_addresses =
      ParseDelimitedList(cvars::api_address, 1);

  if (api_addresses.empty()) {
    cvars::api_address =
        kernel_state()->GetXboxLiveAPI()->GetDefaultLocalServer();
  } else {
    cvars::api_address = api_addresses.front();
  }

  // Add forward slash if not already added
  if (cvars::api_address.back() != '/') {
    cvars::api_address.push_back('/');
  }

  return cvars::api_address;
}

std::string XLiveAPI::BuildEndpoint(std::string endpoint) {
  return fmt::format("{}{}", GetApiAddress(), endpoint);
}

// Explains the change before Windows throws an unexplained UAC prompt at the
// user. A consent dialog naming what will be changed is the difference
// between a prompt someone can reason about and one they just click away.
void XLiveAPI::RequestFirewallSetup() {
  auto* emulator = kernel_state()->emulator();
  auto* display_window = emulator ? emulator->display_window() : nullptr;
  auto* imgui_drawer = emulator ? emulator->imgui_drawer() : nullptr;

  if (!display_window || !imgui_drawer) {
    // Headless - never elevate without asking.
    XELOGW("Skipping firewall setup - no window to ask in");
    return;
  }

  // Nothing here may block. Init() runs on the UI thread (RunTitle ->
  // LaunchPath -> CompleteLaunch), so waiting on the dialog would stall the
  // very thread that draws it and the prompt would never appear.
  auto show_dialog = [imgui_drawer]() {
    std::string title = "Allow Nexia through Windows Firewall?";
    std::string body =
        "Netplay needs to accept incoming connections from other players.\n"
        "Windows Firewall blocks those by default, which shows up as players\n"
        "being unable to join you.\n\n"
        "Choosing Allow adds two inbound rules - TCP and UDP - for this\n"
        "program only. No ports are opened for anything else, and nothing is\n"
        "changed for other applications.\n\n"
        "Windows will ask for administrator permission, because only an\n"
        "administrator can change firewall rules. You can decline and add the\n"
        "rules yourself later; netplay will still run, but incoming\n"
        "connections may be blocked.";

    // 1 = "Not now", so dismissing the dialog declines rather than elevates.
    auto* dialog = new xam::MessageBoxDialog(imgui_drawer, title, body,
                                             {"Allow", "Not now"}, 1);

    dialog->set_close_callback([dialog]() {
      // Still alive here - the dialog deletes itself immediately after this
      // returns, so read the answer now and keep nothing.
      if (dialog->chosen_button() != 0) {
        XELOGI("User declined automatic firewall setup");
        return;
      }

      // Elevation blocks until the helper exits, and this callback runs on
      // the UI thread - hand it to a worker so the window keeps painting
      // while the UAC prompt is up.
      std::thread([]() {
        std::string firewall_error;
        if (!xe::firewall::RequestInboundRules(&firewall_error)) {
          XELOGW("Firewall rules not created: {}", firewall_error);
        }
      }).detach();
    });
  };

  auto& app_context = display_window->app_context();
  if (app_context.IsInUIThread()) {
    show_dialog();
  } else {
    app_context.CallInUIThread(show_dialog);
  }
}

void XLiveAPI::Init() {
  if (GetInitState() != InitState::Pending) {
    // Init runs once, for whichever title launched first - usually the
    // dashboard. Port mappings are per title (MW3 connects to its LSP on 1021,
    // which the hub's ports.json maps to 1020), so every later launch fetches
    // its own; otherwise a game started from the dash connects to the raw port
    // and never reaches the server.
    if (IsConnectedToServer()) {
      DownloadPortMappings();
    }
    return;
  }

  RefreshNetworkMode(false);

  if (!IsConnectedToServer()) {
    return;
  }

  // Netplay peers connect inbound to us, which the host firewall blocks by
  // default until something allows it. Checked here rather than at launch so
  // offline play never triggers an elevation prompt. Adding the rules needs
  // elevation; declining is fine and simply means the user handles it (or
  // relies on UPnP), so nothing below depends on the outcome.
  // Off the UI thread: enumerating firewall rules goes through COM and can
  // take a noticeable while on a machine with a large rule set. Init() runs
  // on the UI thread, and stalling it here delays the window coming up.
  std::thread([this]() {
    if (xe::firewall::QueryInboundRules() == xe::firewall::RuleState::kMissing) {
      XELOGI("No inbound firewall rules found - asking before elevating");
      RequestFirewallSetup();
    }
  }).detach();

  // Brought up before RegisterPlayer so the relay already knows our binding
  // by the time a peer can look us up. The advertised address is unchanged
  // either way - the envelope carries the routing, not the socket.
  StartTransport();

  // Download ports mappings before initializing UPnP.
  DownloadPortMappings();

  // TODO(Adrian):
  // Netplay doesn't support multiple local profiles too well.
  // Only register user index 0 on backend for now to reduce issues.
  const uint32_t user_index = 0;
  const auto profile = kernel_state()->xam_state()->GetUserProfile(user_index);

  if (profile) {
    std::unique_ptr<HTTPResponseObjectJSON> register_responce =
        RegisterPlayer(profile->xuid());

    // Add dummy friends here so we can use the title_id.
    kernel_state()->friends_manager()->AddDummyFriends(profile->xuid(),
                                                       dummy_friends_count_);
  }

  // Delete sessions on start-up. On a capable hub delete only OUR sessions -
  // the legacy call deletes by IP, which wipes same-IP peers' sessions.
  if (server_supports_delete_my_sessions) {
    DeleteMySessions();
  } else {
    DeleteAllSessions();
  }
}

void XLiveAPI::ConnectSignedInUser() {
  if (cvars::network_mode < NETWORK_MODE::XBOXLIVE) {
    return;
  }
  std::thread([this]() {
    static std::mutex connect_mutex;
    std::lock_guard<std::mutex> lock(connect_mutex);

    const auto* tracker = kernel_state()->xam_state()->user_tracker();
    if (!tracker->LoggedInToLive()) {
      return;
    }
    if (IsConnectedToServer()) {
      StartTransport();
    } else {
      if (!whoami_requested_.load()) {
        StartWhoamiAsync();
      }
      if (GetInitState() == InitState::Pending) {
        Init();
      } else {
        SelectNetworkMode(cvars::network_mode, false);
      }
    }
    XELOGI("Sign in: hub connection {}", IsConnectedToServer() ? "up" : "down");

    if (kernel_state()->title_id() == kDashboardID && IsConnectedToServer() &&
        tracker->LoggedInToLive()) {
      kernel_state()->BroadcastNotification(kXNotificationLiveConnectionChanged,
                                            X_ONLINE_S_LOGON_DISCONNECTED);
      kernel_state()->BroadcastNotification(kXNotificationLiveConnectionChanged,
                                            tracker->GetLogonState());
    }
  }).detach();
}

NETWORK_MODE XLiveAPI::RefreshNetworkMode(bool lan_limit) {
  const bool is_initialized = initialized_ != InitState::Pending;

  // Nexia Hub is an online mode like Xbox-Live; remember the user's choice so
  // a successful connect doesn't silently downgrade it to plain Xbox-Live.
  const bool prefer_hub = cvars::network_mode == NETWORK_MODE::NEXIAHUB;

  const auto adapter_manager =
      kernel_state()->emulator()->GetNetworkAdapterManager();

  if (!adapter_manager->IsInterfaceSelected()) {
    XELOGI("XLiveAPI:: No interfaces found, enabling offline mode!");

    initialized_ = InitState::Failed;
    cvars::network_mode = NETWORK_MODE::OFFLINE;

    return static_cast<NETWORK_MODE>(cvars::network_mode);
  }

  if (!is_initialized && cvars::network_mode == NETWORK_MODE::OFFLINE) {
    XELOGI("XLiveAPI:: Offline mode enabled!");
    initialized_ = InitState::Failed;
    return static_cast<NETWORK_MODE>(cvars::network_mode);
  }

  if (!is_initialized && cvars::network_mode == NETWORK_MODE::LAN) {
    lan_limit = true;
  }

  // Using future so we don't block this function. This prevents blocking the
  // games thread during network initialization.
  //
  // The flag says a whoami is outstanding. It also keeps this to one get()
  // per future: valid() stays true after get(), and a second get() on the
  // same shared state is undefined.
  if (whoami_requested_.load() && whoami_result_.valid()) {
    online_ip_ = whoami_result_.get();
    // Cleared even when the answer came back empty, so a hub that was briefly
    // away is asked again rather than never asked a second time.
    whoami_requested_.store(false);
  }

  // On the transport the real public IP is not used for anything: the relay
  // routes on XUID and the addresses in an envelope are only there so the far
  // end can hand the guest the sender it expects. The real IP actively HURTS -
  // two instances behind one public address end up identical, which collapses
  // the mac cache, ip_to_xuid and the XnAddr resolver onto one peer (the
  // symptom was a peer resolving to 127.0.0.1 because it looked like us).
  //
  // So advertise a synthetic address derived from our own XUID instead. It is
  // unique per player, stable for the session, and never routed on. The
  // substitution lives in OnlineIP() so every caller agrees even before the
  // XUID is known.

  bool connected = false;

  // We don't need the online IP in LAN mode, instead just use heartbeat.
  // Server is needed for XNetQosLookup.
  if (lan_limit) {
    connected = Heartbeat();
  } else {
    connected = online_ip_.sin_addr.s_addr != 0;
    // Nexia: the public IP comes from an async whoami that only starts when a
    // profile is already signed in as the window initialises
    // (emulator_window.cc). Sign in later, or launch before that check ran,
    // and the future was never created at all - which read as "no server"
    // and dropped the mode to Systemlink for good, because the retry in
    // user_tracker re-selects whatever is in cvars::network_mode and this
    // function had just overwritten it. A question never asked is not a hub
    // that is down: ask it and leave the mode as the user set it, so the next
    // attempt - from the dialog, or from maintenance when the backend is seen
    // as newly reachable - still has something to restore.
    if (!connected && !whoami_requested_.load()) {
      StartWhoamiAsync();
      return static_cast<NETWORK_MODE>(cvars::network_mode);
    }
  }

  if (connected) {
    initialized_ = InitState::Success;
    // Nexia: (re)negotiate hub capabilities whenever a mode reaches Success -
    // SelectNetworkMode can get here without going through Init().
    ProbeServerCapabilities();
    // Nexia: the relay needs the same treatment. StartTransport() was only
    // ever reached from Init(), which runs once per process and gives up if
    // the hub is not answering yet - leaving a transport cvar reading true
    // with nothing behind it, in a mode whose checkbox is locked. It stays a
    // no-op until a profile is signed in, since the XUID is the transport's
    // identity, and a no-op when the link is already up.
    StartTransport();
  } else {
    initialized_ = InitState::Failed;
  }

  if (!IsConnectedToServer()) {
    // Assign online ip as local ip to ensure XNADDR is not 0 for systemlink
    // online_ip_ = local_ip_;

    cvars::network_mode = NETWORK_MODE::LAN;

    XELOGE("XLiveAPI:: Cannot reach API server.");
    initialized_ = InitState::Failed;
    return static_cast<NETWORK_MODE>(cvars::network_mode);
  }

  // We don't want to automatically upgrade to Xbox-Live.
  if (lan_limit) {
    cvars::network_mode = NETWORK_MODE::LAN;
  } else {
    cvars::network_mode =
        prefer_hub ? NETWORK_MODE::NEXIAHUB : NETWORK_MODE::XBOXLIVE;
  }

  return static_cast<NETWORK_MODE>(cvars::network_mode);
}

XLiveAPI::InitState XLiveAPI::GetInitState() const { return initialized_; }

uint32_t XLiveAPI::EffectiveOnlineAddr(uint32_t real_ip_be) {
  // Off the transport, or before we know who we are, the real address is all
  // there is. Once both hold, the synthetic one takes over everywhere at once.
  if (!cvars::nexiahub_transport || !real_ip_be || !local_online_xuid) {
    return real_ip_be;
  }
  return SyntheticOnlineIP(local_online_xuid);
}

// Always OPEN. Titles gate hosting on this: MW3 refuses to become host with
// anything but OPEN and sits on "Waiting for better host..", so a STRICT result
// makes a lobby that can never start. There is no real NAT to describe here --
// peer traffic is relayed, not directly bound -- so reporting anything stricter
// only disables features that do work.
uint32_t XLiveAPI::GetNatType() const { return X_NAT_TYPE::NAT_OPEN; }

bool XLiveAPI::IsConnectedToServer() const {
  return initialized_ == InitState::Success;
}

uint16_t XLiveAPI::GetPlayerPort() const {
  // Advertise the EXTERNAL (router-forwarded) port for our local player port.
  // It differs from the local port only when PortMap picked a neighbor external
  // on a NAT conflict (two consoles behind one router). Falls back to the local
  // port when UPnP is inactive or the port isn't mapped.
  if (auto upnp = kernel_state()->emulator()->GetUPnP()) {
    return upnp->GetExternalPort(player_port_, "UDP");
  }
  return player_port_;
}

void XLiveAPI::ProbeServerCapabilities() {
  server_supports_tag = false;
  server_supports_delete_my_sessions = false;
  server_supports_host_xuid_delete = false;

  auto caps = Get(BuildEndpoint("capabilities"));
  if (!caps || caps->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    // Old hub (404s the probe) -> every capability stays off.
    return;
  }

  const auto& raw = caps->RawResponse();
  const std::string body =
      raw.response ? std::string(raw.response, raw.size) : std::string();

  server_supports_tag = body.find("xuidTag") != std::string::npos;
  server_supports_delete_my_sessions =
      body.find("deleteMySessions") != std::string::npos;
  server_supports_host_xuid_delete =
      body.find("hostXuidDelete") != std::string::npos;
}

bool XLiveAPI::StartTransport() {
  if (!cvars::nexiahub_transport) {
    return false;
  }

  const auto profile = kernel_state()->xam_state()->GetUserProfile(uint32_t(0));
  if (!profile) {
    return false;
  }

  // Identity is the XUID carried in every envelope - there is no separate
  // sign-in step.
  const uint64_t xuid = profile->GetOnlineXUID();

  // Ours first, so our own handle is never one a peer has already taken.
  RegisterXuidHandle(xuid);

  // No address is registered: every envelope carries its own flow, so the
  // transport can come up before the title has bound anything, and a title
  // that binds several ports multiplexes over this one socket.
  //
  // Same host as the hub API, on the transport's own UDP port.
  std::string host = GetApiAddress();
  const size_t scheme = host.find("://");
  if (scheme != std::string::npos) {
    host = host.substr(scheme + 3);
  }
  const size_t slash = host.find('/');
  if (slash != std::string::npos) {
    host = host.substr(0, slash);
  }
  const size_t colon = host.rfind(':');
  if (colon != std::string::npos) {
    host = host.substr(0, colon);
  }

  transport_.Configure(host, kNexiaTransportPort, xuid);

  if (!transport_.Start()) {
    XELOGE("Transport: relay unavailable; relayed peers will not be reachable");
    return false;
  }

  return true;
}

bool XLiveAPI::ReservePort(const std::string& host_address, uint16_t port,
                           const std::string& owner) {
  Document doc;
  doc.SetObject();
  auto& alloc = doc.GetAllocator();
  doc.AddMember("hostAddress", Value(host_address.c_str(), alloc).Move(), alloc);
  doc.AddMember("port", port, alloc);
  doc.AddMember("owner", Value(owner.c_str(), alloc).Move(), alloc);

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  auto response = Post(BuildEndpoint("ports/reserve"),
                       reinterpret_cast<const uint8_t*>(buffer.GetString()));

  // 201 = reserved (free / ours). Anything else (409 taken, or hub unreachable)
  // means "not ours" -> caller tries the next port.
  return response && response->StatusCode() == HTTP_STATUS_CODE::HTTP_CREATED;
}

uint64_t XLiveAPI::GetInstanceId() {
  // Per-process random id. Two instances on one machine share MAC/machineId
  // (and may share a profile/XUID), so identity for reservation ownership must
  // come from something unique per process.
  static const uint64_t id = []() -> uint64_t {
    std::random_device rd;
    return (static_cast<uint64_t>(rd()) << 32) | static_cast<uint64_t>(rd());
  }();
  return id;
}

uint16_t XLiveAPI::AllocateHostPort(uint16_t base_port) {
  const std::string ip = OnlineIP_str();
  const std::string owner = fmt::format("{:016X}", GetInstanceId());

  uint16_t port = base_port;
  // Bounded walk so a broken/unreachable hub degrades to `base_port` rather
  // than hanging the bind path forever.
  for (int i = 0; i < 1000; i++, port++) {
    if (ReservePort(ip, port, owner)) {
      reserved_ports_.insert(port);
      return port;
    }
  }
  return base_port;
}

void XLiveAPI::ReleaseReservedPorts() {
  if (reserved_ports_.empty()) {
    return;
  }

  const std::string ip = OnlineIP_str();
  const std::string owner = fmt::format("{:016X}", GetInstanceId());

  for (const uint16_t port : reserved_ports_) {
    Document doc;
    doc.SetObject();
    auto& alloc = doc.GetAllocator();
    doc.AddMember("hostAddress", Value(ip.c_str(), alloc).Move(), alloc);
    doc.AddMember("port", port, alloc);
    doc.AddMember("owner", Value(owner.c_str(), alloc).Move(), alloc);

    rapidjson::StringBuffer buffer;
    PrettyWriter<rapidjson::StringBuffer> writer(buffer);
    doc.Accept(writer);

    // Best-effort — if the hub is unreachable the TTL reclaims it anyway.
    Post(BuildEndpoint("ports/release"),
         reinterpret_cast<const uint8_t*>(buffer.GetString()));
  }

  reserved_ports_.clear();
}

int8_t XLiveAPI::GetVersionStatus() const { return version_status_; }

void XLiveAPI::clearXnaddrCache() {
  sessionIdCache.clear();
  macAddressCache.clear();
}

// Request data from the server
std::unique_ptr<HTTPResponseObjectJSON> XLiveAPI::Get(std::string endpoint,
                                                      uint32_t timeout) {
  response_data chunk = {};
  CURL* curl_handle = curl_easy_init();
  CURLcode result;

  if (!curl_handle) {
    XELOGE("XLiveAPI::Get: Cannot initialize CURL");
    return PraseResponse(chunk);
  }

  if (cvars::logging) {
    XELOGI("{} Endpoint: {}", __func__, endpoint);
  }

  curl_slist* headers = NULL;
  headers = curl_slist_append(headers, "Content-Type: application/json");
  headers = curl_slist_append(headers, "Accept: application/json");
  headers = curl_slist_append(headers, "charset: utf-8");

  if (headers == NULL) {
    return PraseResponse(chunk);
  }

  if (timeout > 0) {
    curl_easy_setopt(curl_handle, CURLOPT_TIMEOUT, timeout);
  }

  curl_easy_setopt(curl_handle, CURLOPT_URL, endpoint.c_str());
  curl_easy_setopt(curl_handle, CURLOPT_CUSTOMREQUEST, "GET");
  curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl_handle, CURLOPT_USERAGENT, NexiaUserAgent());
  curl_easy_setopt(curl_handle, CURLOPT_WRITEFUNCTION, callback);
  curl_easy_setopt(curl_handle, CURLOPT_WRITEDATA, (void*)&chunk);

  result = curl_easy_perform(curl_handle);

  if (result != CURLE_OK) {
    XELOGE("XLiveAPI::Get: CURL Error Code: {}", static_cast<uint32_t>(result));
    return PraseResponse(chunk);
  }

  result =
      curl_easy_getinfo(curl_handle, CURLINFO_RESPONSE_CODE, &chunk.http_code);

  curl_easy_cleanup(curl_handle);
  curl_slist_free_all(headers);

  if (result == CURLE_OK &&
      (chunk.http_code == HTTP_STATUS_CODE::HTTP_OK ||
       chunk.http_code == HTTP_STATUS_CODE::HTTP_NO_CONTENT)) {
    return PraseResponse(chunk);
  }

  XELOGE("XLiveAPI::Get: Failed! HTTP Error Code: {}", chunk.http_code);
  return PraseResponse(chunk);
}

// Send data to the server
std::unique_ptr<HTTPResponseObjectJSON> XLiveAPI::Post(std::string endpoint,
                                                       const uint8_t* data,
                                                       size_t data_size) {
  response_data chunk = {};

  if (GetInitState() == InitState::Failed) {
    XELOGE("XLiveAPI::Post: Initialization failed");
    return PraseResponse(chunk);
  }

  CURL* curl_handle = curl_easy_init();
  CURLcode result;

  if (!curl_handle) {
    XELOGE("XLiveAPI::Post: Cannot initialize CURL");
    return PraseResponse(chunk);
  }

  if (cvars::logging) {
    XELOGI("{} Endpoint: {}", __func__, endpoint);
  }

  curl_slist* headers = NULL;

  curl_easy_setopt(curl_handle, CURLOPT_URL, endpoint.c_str());
  curl_easy_setopt(curl_handle, CURLOPT_CUSTOMREQUEST, "POST");
  curl_easy_setopt(curl_handle, CURLOPT_USERAGENT, NexiaUserAgent());
  curl_easy_setopt(curl_handle, CURLOPT_POSTFIELDS, data);

  const std::string token = hub_session_token();
  if (!token.empty() && endpoint.starts_with(GetApiAddress())) {
    headers =
        curl_slist_append(headers, ("X-Nexia-Session: " + token).c_str());
  }

  if (data_size > 0) {
    curl_easy_setopt(curl_handle, CURLOPT_POSTFIELDSIZE_LARGE,
                     (curl_off_t)data_size);
    if (headers) {
      curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, headers);
    }
  } else {
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, "charset: utf-8");

    if (headers == NULL) {
      return PraseResponse(chunk);
    }

    curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, headers);
  }

  // FindPlayers, QoS, SessionSearch
  curl_easy_setopt(curl_handle, CURLOPT_WRITEDATA, (void*)&chunk);
  curl_easy_setopt(curl_handle, CURLOPT_WRITEFUNCTION, callback);

  result = curl_easy_perform(curl_handle);

  if (result != CURLE_OK) {
    XELOGE("XLiveAPI::Post: CURL Error Code: {}",
           static_cast<uint32_t>(result));
    return PraseResponse(chunk);
  }

  result =
      curl_easy_getinfo(curl_handle, CURLINFO_RESPONSE_CODE, &chunk.http_code);

  curl_easy_cleanup(curl_handle);
  curl_slist_free_all(headers);

  if (CURLE_OK == result && chunk.http_code == HTTP_STATUS_CODE::HTTP_CREATED) {
    return PraseResponse(chunk);
  }

  XELOGE("XLiveAPI::Post: Failed! HTTP Error Code: {}", chunk.http_code);
  return PraseResponse(chunk);
}

// Delete data from the server
std::unique_ptr<HTTPResponseObjectJSON> XLiveAPI::Delete(std::string endpoint) {
  response_data chunk = {};

  if (GetInitState() == InitState::Failed) {
    XELOGE("XLiveAPI::Delete: Initialization failed");
    return PraseResponse(chunk);
  }

  CURL* curl_handle = curl_easy_init();
  CURLcode result;

  if (!curl_handle) {
    XELOGE("XLiveAPI::Delete: Cannot initialize CURL");
    return PraseResponse(chunk);
  }

  if (cvars::logging) {
    XELOGI("{} Endpoint: {}", __func__, endpoint);
  }

  struct curl_slist* headers = NULL;
  headers = curl_slist_append(headers, "Content-Type: application/json");
  headers = curl_slist_append(headers, "Accept: application/json");
  headers = curl_slist_append(headers, "charset: utf-8");

  curl_easy_setopt(curl_handle, CURLOPT_URL, endpoint.c_str());

  curl_easy_setopt(curl_handle, CURLOPT_CUSTOMREQUEST, "DELETE");
  curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl_handle, CURLOPT_USERAGENT, NexiaUserAgent());
  curl_easy_setopt(curl_handle, CURLOPT_CONNECTTIMEOUT, 5L);
  curl_easy_setopt(curl_handle, CURLOPT_TIMEOUT, 8L);

  result = curl_easy_perform(curl_handle);

  if (result != CURLE_OK) {
    XELOGE("XLiveAPI::Delete: CURL Error Code: {}",
           static_cast<uint32_t>(result));
    curl_easy_cleanup(curl_handle);
    curl_slist_free_all(headers);
    return PraseResponse(chunk);
  }

  result =
      curl_easy_getinfo(curl_handle, CURLINFO_RESPONSE_CODE, &chunk.http_code);

  curl_easy_cleanup(curl_handle);
  curl_slist_free_all(headers);

  if (result == CURLE_OK && chunk.http_code == HTTP_STATUS_CODE::HTTP_OK) {
    return PraseResponse(chunk);
  }

  XELOGE("XLiveAPI::Delete: Failed! HTTP Error Code: {}", chunk.http_code);
  return PraseResponse(chunk);
}

std::vector<HTTPResponseObjectJSON> XLiveAPI::GetMulti(
    std::vector<std::string> urls, uint32_t per_request_timeout) {
  CURLM* curl_multi_handle = curl_multi_init();
  CURLMcode result;

  std::vector<std::pair<std::string, HTTPResponseObjectJSON>>
      random_ordered_responces = {};

  if (!curl_multi_handle) {
    XELOGE(fmt::format("XLiveAPI::{}: Cannot initialize CURL", __func__));
    return {};
  }

  curl_slist* headers = NULL;
  headers = curl_slist_append(headers, "Accept: application/octet-stream");

  if (headers == NULL) {
    return {};
  }

  std::unordered_map<CURL*, std::unique_ptr<response_data>> tasks;

  for (const std::string url : urls) {
    std::unique_ptr<response_data> task = std::make_unique<response_data>();

    CURL* curl_handle = curl_easy_init();

    if (per_request_timeout > 0) {
      curl_easy_setopt(curl_handle, CURLOPT_TIMEOUT, per_request_timeout);
    }

    curl_easy_setopt(curl_handle, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl_handle, CURLOPT_CUSTOMREQUEST, "GET");
    curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl_handle, CURLOPT_USERAGENT, NexiaUserAgent());
    curl_easy_setopt(curl_handle, CURLOPT_WRITEFUNCTION, callback);
    curl_easy_setopt(curl_handle, CURLOPT_WRITEDATA, task.get());

    curl_multi_add_handle(curl_multi_handle, curl_handle);
    tasks[curl_handle] = std::move(task);
  }

  int still_running = static_cast<int>(urls.size());
  while (still_running) {
    result = curl_multi_perform(curl_multi_handle, &still_running);
    if (still_running) {
      curl_multi_poll(curl_multi_handle, NULL, 0, 1000, NULL);
    }
  }

  for (const auto& [handle, task] : tasks) {
    CURLcode result =
        curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &task->http_code);

    if (result != CURLE_OK) {
      return {};
    }

    char* url = NULL;
    result = curl_easy_getinfo(handle, CURLINFO_EFFECTIVE_URL, &url);

    if (result != CURLE_OK || url == NULL) {
      return {};
    }

    const HTTP_STATUS_CODE http_code =
        static_cast<HTTP_STATUS_CODE>(task->http_code);

    if (result != CURLE_OK && http_code != HTTP_STATUS_CODE::HTTP_OK &&
        http_code != HTTP_STATUS_CODE::HTTP_NO_CONTENT) {
      assert_always();

      XELOGE("XLiveAPI::{}: Failed! HTTP Error Code: {}", __func__,
             task->http_code);
    }

    HTTPResponseObjectJSON responce = *PraseResponse(*task);

    random_ordered_responces.push_back({std::string(url), responce});

    curl_multi_remove_handle(curl_multi_handle, handle);
    curl_easy_cleanup(handle);
  }

  tasks.clear();

  curl_multi_cleanup(curl_multi_handle);
  curl_slist_free_all(headers);

  std::vector<HTTPResponseObjectJSON> responces = {};

  // Re-order the responses in the order we requested based on the URL.
  // If more than or two URLs are equal then technically the wrong response
  // could be found, there's a chance the data returned could be different
  // depending on the endpoint.
  for (const std::string url : urls) {
    for (const auto& responce : random_ordered_responces) {
      if (url == responce.first) {
        responces.push_back(responce.second);
        break;
      }
    }
  }

  return responces;
}

void XLiveAPI::StartWhoamiAsync() {
  whoami_requested_.store(true);
  whoami_result_ = std::async(std::launch::async, &XLiveAPI::Getwhoami, this);
}

// Check connection to xenia web server.
sockaddr_in XLiveAPI::Getwhoami() {
  std::unique_ptr<HTTPResponseObjectJSON> response =
      Get(BuildEndpoint("whoami"));

  sockaddr_in addr{};

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    return addr;
  }

  Document doc;
  doc.Parse(response->RawResponse().response);

  XELOGI("Requesting Public IP");

  if (doc.HasParseError() || !doc.IsObject()) {
    XELOGW("Getwhoami: malformed response");
    return addr;
  }

  const auto address = doc.FindMember("address");

  if (address == doc.MemberEnd() || !address->value.IsString()) {
    XELOGW("Getwhoami: no usable address in response");
    return addr;
  }

  addr = ip_to_sockaddr(address->value.GetString());

  return addr;
}

void XLiveAPI::DownloadPortMappings() {
  // The previous title's mappings must not outlive it, even when this title
  // has no ports.json at all.
  if (const auto upnp = kernel_state()->emulator()->GetUPnP()) {
    upnp->ClearMappedPorts();
  }

  std::string endpoint = BuildEndpoint(
      fmt::format("title/{:08X}/ports", kernel_state()->title_id()));

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    assert_always();
    return;
  }

  Document doc;
  doc.Parse(response->RawResponse().response);

  const auto upnp = kernel_state()->emulator()->GetUPnP();

  if (!upnp) {
    return;
  }

  if (doc.HasMember("connect")) {
    for (const auto& port : doc["connect"].GetArray()) {
      upnp->AddMappedConnectPort(port["port"].GetUint(),
                                 port["mappedTo"].GetUint());
    }
  }

  if (doc.HasMember("bind")) {
    for (const auto& port : doc["bind"].GetArray()) {
      const auto upnp = kernel_state()->emulator()->GetUPnP();
      upnp->AddMappedBindPort(port["port"].GetUint(),
                              port["mappedTo"].GetUint());
    }

    // Seed the advertised player port from the hub's first bind entry so we
    // register on a port this title actually uses, instead of a hardcoded
    // guess. XSocket::Bind overwrites this with the real bound port once the
    // guest binds - ports.json does not say which entry is the player socket.
    const auto& bind_ports = doc["bind"].GetArray();
    if (!player_port_ && !bind_ports.Empty()) {
      player_port_ = static_cast<uint16_t>(bind_ports[0]["port"].GetUint());
      XELOGD("Player port: seeded {} from ports.json", player_port_);
    }
  }

  XELOGI("Requested Port Mappings");
  return;
}

// Register player on the backend
// xuid + ip + mac = unique player on a network
std::unique_ptr<HTTPResponseObjectJSON> XLiveAPI::RegisterPlayer(
    uint64_t xuid) {
  std::unique_ptr<HTTPResponseObjectJSON> response = {};

  const auto user_profile = kernel_state()->xam_state()->GetUserProfile(xuid);

  if (!user_profile) {
    XELOGE("Cancelled registering profile, profile not signed in!");
    return response;
  }

  if (GetConsoleMacAddress().to_uint64() == 0) {
    XELOGE("Cancelled registering profile!");
    return response;
  }

  if (kernel_state()->xam_state()->user_tracker()->LoggedInToLive() &&
      !user_profile->IsLiveEnabled()) {
    XELOGE("Cancelled registering profile, profile is not live enabled!");
    return response;
  }

  uint64_t registered_xuid = user_profile->GetOnlineXUID();

  // Register offline profile for systemlink usage
  if (cvars::network_mode == NETWORK_MODE::LAN &&
      !user_profile->IsLiveEnabled()) {
    registered_xuid = user_profile->xuid();

    XELOGI("Registering offline profile {:016X} for systemlink usage",
           registered_xuid);
  }

  std::map<uint32_t, std::vector<xam::UserSetting>> settings;

  const auto dashboard_settings =
      kernel_state()->xam_state()->user_tracker()->GetSettingIds(user_profile,
                                                                 kDashboardID);

  const auto title_settings =
      kernel_state()->xam_state()->user_tracker()->GetSettingIds(
          user_profile, kernel_state()->title_id());

  for (const xam::UserSettingId setting_id : dashboard_settings) {
    const auto setting =
        kernel_state()->xam_state()->user_tracker()->GetSetting(
            user_profile, kDashboardID, static_cast<uint32_t>(setting_id));

    if (setting.has_value()) {
      settings[kDashboardID].push_back(setting.value());
    }
  }

  for (const xam::UserSettingId setting_id : title_settings) {
    const uint32_t title_id = kernel_state()->title_id();

    const auto setting =
        kernel_state()->xam_state()->user_tracker()->GetSetting(
            user_profile, title_id, static_cast<uint32_t>(setting_id));

    if (setting.has_value()) {
      settings[title_id].push_back(setting.value());
    }
  }

  PlayerObjectJSON player = PlayerObjectJSON();

  MacAddress mac_address = GetConsoleMacAddress();

  // Must happen BEFORE HostAddress below: on the transport the advertised
  // address is derived from this XUID, and setting it afterwards published the
  // real public IP - which two instances on one connection share, collapsing
  // every IP-keyed peer cache onto a single player.
  local_online_xuid = registered_xuid;

  player.XUID(registered_xuid);
  player.Gamertag(user_profile->name());
  player.MachineID(GetLocalMachineId(mac_address));
  player.HostAddress(OnlineIP_str());
  player.MacAddress(mac_address.to_uint64());
  player.Port(GetPlayerPort());
  player.Settings(settings);
  player.AccountToken(LocalAccountToken(registered_xuid));

  std::string player_output;
  bool valid = player.Serialize(player_output);
  assert_true(valid);

  std::string endpoint = BuildEndpoint("players");

  const uint8_t* player_register =
      reinterpret_cast<const uint8_t*>(player_output.c_str());

  response = Post(endpoint, player_register);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    std::string refusal;
    if (response->RawResponse().response) {
      Document doc;
      doc.Parse(response->RawResponse().response);
      if (!doc.HasParseError() && doc.IsObject() && doc.HasMember("reason") &&
          doc["reason"].IsString()) {
        refusal = doc["reason"].GetString();
      }
    }
    {
      std::lock_guard<std::mutex> lock(hub_session_mutex_);
      register_refusal_ = refusal;
    }
    if (refusal == "account") {
      XELOGE(
          "Nexia Hub: {} is a claimed account and this console has no valid "
          "token for it. Recover it in Settings > Account with its password.",
          user_profile->name());
    } else if (refusal == "gamertag") {
      XELOGE(
          "Nexia Hub: the gamertag {} has been claimed by another player. "
          "Change your gamertag in Settings > Profile.",
          user_profile->name());
    } else {
      assert_always();
    }
    return response;
  }

  {
    std::lock_guard<std::mutex> lock(hub_session_mutex_);
    register_refusal_.clear();
  }

  XELOGI("POST Success");

  if (response->RawResponse().response) {
    Document doc;
    doc.Parse(response->RawResponse().response);
    if (!doc.HasParseError() && doc.IsObject() &&
        doc.HasMember("nexiaSession") && doc["nexiaSession"].IsString()) {
      std::lock_guard<std::mutex> lock(hub_session_mutex_);
      hub_session_token_ = doc["nexiaSession"].GetString();
    }
  }

  NexiaParty::Get().Refresh(this);

  // The friend list goes up after registering, so the hub's record of this
  // player carries it from the start (dash Friends, friends of friends).
  if (user_profile->IsLiveEnabled()) {
    const auto tile = user_profile->GetProfileIcon(xam::XTileType::kGamerTile);
    std::vector<uint8_t> gamerpic(tile.begin(), tile.end());

    std::thread([this, xuid, registered_xuid,
                 gamerpic = std::move(gamerpic)]() {
      PublishFriendList(xuid);
      UploadGamerpic(registered_xuid, gamerpic);
    }).detach();
  }

  // Advertise our net-protocol version if the hub supports the in-packet tag.
  // Capabilities are probed when a mode reaches Success (RefreshNetworkMode).
  if (server_supports_tag) {
    Document cv;
    cv.SetObject();
    auto& cv_alloc = cv.GetAllocator();
    const std::string xuid_str = fmt::format("{:016X}", registered_xuid);
    cv.AddMember("xuid", Value(xuid_str.c_str(), cv_alloc).Move(), cv_alloc);
    cv.AddMember("version", kNexiaNetProtocolVersion, cv_alloc);

    rapidjson::StringBuffer cv_buf;
    rapidjson::PrettyWriter<rapidjson::StringBuffer> cv_writer(cv_buf);
    cv.Accept(cv_writer);

    Post(BuildEndpoint("players/clientVersion"),
         reinterpret_cast<const uint8_t*>(cv_buf.GetString()));
  }

  // Confirm the hub stored OUR record — keyed on the unique xuid, NOT the IP.
  // Two consoles behind one public IP each read back their own record instead
  // of colliding on hostAddress, so this no longer false-triggers.
  auto player_lookup = FindPlayerByXuid(registered_xuid);

  if (player_lookup->XUID().get() != registered_xuid) {
    XELOGI("XLiveAPI:: {} XUID mismatch!", player.Gamertag());
    xuid_mismatch_ = true;
  } else {
    xuid_mismatch_ = false;
  }

  return response;
}

const std::map<uint64_t, std::string> XLiveAPI::DeleteMyProfiles() {
  std::string endpoint = BuildEndpoint("players/deletemyprofiles");

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  if (!response->RawResponse().response) {
    return {};
  }

  const auto deleted_profiles =
      response->Deserialize<DeleteMyProfilesObjectJSON>();

  return deleted_profiles->GetDeletedProfiles();
}

// Request clients player info via IP address
std::unique_ptr<PlayerObjectJSON> XLiveAPI::FindPlayerByXuid(uint64_t xuid) {
  std::unique_ptr<PlayerObjectJSON> player =
      std::make_unique<PlayerObjectJSON>();

  Document doc;
  doc.SetObject();
  std::string xuid_str = fmt::format("{:016X}", xuid);
  doc.AddMember("xuid", xuid_str, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  const uint8_t* find_data =
      reinterpret_cast<const uint8_t*>(buffer.GetString());

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/findByXuid"), find_data);

  // A miss is legitimate (record not visible yet); no assert, return empty.
  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    return player;
  }

  player = response->Deserialize<PlayerObjectJSON>();
  return player;
}

std::unique_ptr<PlayerObjectJSON> XLiveAPI::FindPlayer(std::string ip) {
  std::unique_ptr<PlayerObjectJSON> player =
      std::make_unique<PlayerObjectJSON>();

  Document doc;
  doc.SetObject();
  doc.AddMember("hostAddress", ip, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  const uint8_t* find_players_data =
      reinterpret_cast<const uint8_t*>(buffer.GetString());

  // POST & receive.
  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/find"), find_players_data);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("FindPlayers error message: {}", response->Message());
    assert_always();

    return player;
  }

  player = response->Deserialize<PlayerObjectJSON>();

  XELOGI("Requesting {:016X} player details.", player->XUID().get());

  return player;
}

bool XLiveAPI::UpdateQoSCache(const uint64_t sessionId,
                              const std::vector<uint8_t> qos_payload) {
  if (qos_payload_cache_[sessionId] != qos_payload) {
    qos_payload_cache_[sessionId] = qos_payload;

    XELOGI("Updated QoS Cache.");
    return true;
  }

  return false;
}

// Send QoS binary data to the server
void XLiveAPI::QoSPost(uint64_t sessionId, uint8_t* qosData, size_t qosLength) {
  std::string endpoint =
      BuildEndpoint(fmt::format("title/{:08X}/sessions/{:016x}/qos",
                                kernel_state()->title_id(), sessionId));

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, qosData, qosLength);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    assert_always();
    return;
  }

  XELOGI("Sent QoS data.");
}

void XLiveAPI::QoSPostAsync(uint64_t sessionId, std::vector<uint8_t> qosData) {
  std::lock_guard lock(qos_mutex_);

  if (qos_thread_stopping_) {
    return;
  }

  // Started on first use, so a session that never advertises QoS costs
  // nothing.
  if (!qos_thread_started_) {
    qos_thread_started_ = true;
    qos_thread_ = std::thread(&XLiveAPI::QoSWorkerMain, this);
  }

  // Replaces any unsent payload for this session rather than queueing behind
  // it - this is the coalescing that turns a burst of re-arms into one upload.
  qos_pending_[sessionId] = std::move(qosData);
  qos_cv_.notify_one();
}

void XLiveAPI::QoSWorkerMain() {
  xe::threading::set_name("XLive QoS Upload");

  while (true) {
    uint64_t session_id = 0;
    std::vector<uint8_t> payload;

    {
      std::unique_lock lock(qos_mutex_);
      qos_cv_.wait(lock, [this]() {
        return qos_thread_stopping_ || !qos_pending_.empty();
      });

      if (qos_pending_.empty()) {
        // Stopping and drained.
        return;
      }

      auto it = qos_pending_.begin();
      session_id = it->first;
      payload = std::move(it->second);
      qos_pending_.erase(it);
    }

    // Outside the lock: this is a blocking HTTP round trip, and holding the
    // lock across it would stall the title's XNetQosListen calls.
    QoSPost(session_id, payload.data(), payload.size());
  }
}

void XLiveAPI::StopQoSWorker() {
  {
    std::lock_guard lock(qos_mutex_);
    if (!qos_thread_started_) {
      return;
    }
    qos_thread_stopping_ = true;
    // Anything still queued is abandoned - a QoS blob for a session being torn
    // down has no value, and posting it would delay shutdown by a round trip
    // each.
    qos_pending_.clear();
  }
  qos_cv_.notify_all();

  if (qos_thread_.joinable()) {
    qos_thread_.join();
  }
}

// Get QoS binary data from the server
response_data XLiveAPI::QoSGet(uint64_t sessionId) {
  std::string endpoint =
      BuildEndpoint(fmt::format("title/{:08X}/sessions/{:016x}/qos",
                                kernel_state()->title_id(), sessionId));

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK &&
      response->StatusCode() != HTTP_STATUS_CODE::HTTP_NO_CONTENT) {
    XELOGE("QoSGet error message: {}", response->Message());
    assert_always();

    return response->RawResponse();
  }

  XELOGI("Requesting QoS data.");

  return response->RawResponse();
}

void XLiveAPI::SessionModify(uint64_t sessionId, XGI_SESSION_MODIFY* data) {
  std::string endpoint =
      BuildEndpoint(fmt::format("title/{:08X}/sessions/{:016x}/modify",
                                kernel_state()->title_id(), sessionId));

  Document doc;
  doc.SetObject();

  doc.AddMember("flags", data->flags, doc.GetAllocator());
  doc.AddMember("publicSlotsCount", data->maxPublicSlots, doc.GetAllocator());
  doc.AddMember("privateSlotsCount", data->maxPrivateSlots, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, (uint8_t*)buffer.GetString());

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("Modify error message: {}", response->Message());
    assert_always();

    return;
  }

  XELOGI("Send Modify data.");
}

std::vector<std::unique_ptr<SessionObjectJSON>> XLiveAPI::GetTitleSessions(
    uint32_t title_id) {
  if (!title_id) {
    title_id = kernel_state()->title_id();
  }

  // Hosts on a different title update cannot be joined, so the browser asks
  // for its own version and the hub returns only those sessions.
  const std::string& title_version = kernel_state()->emulator()->title_version();

  std::string route = fmt::format("title/{:08X}/sessions/search", title_id);
  std::string separator = "?";

  if (!title_version.empty()) {
    route += separator + "version=" + title_version;
    separator = "&";
  }

  std::string endpoint = BuildEndpoint(route);

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  std::vector<std::unique_ptr<SessionObjectJSON>> sessions;

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("GetTitleSessions error message: {}", response->Message());
    assert_always();

    return sessions;
  }

  Document doc;
  doc.SetObject();

  doc.Swap(doc.Parse(response->RawResponse().response));

  const Value& sessionsJsonArray = doc.GetArray();

  for (Value::ConstValueIterator object_ptr = sessionsJsonArray.Begin();
       object_ptr != sessionsJsonArray.End(); ++object_ptr) {
    std::unique_ptr<SessionObjectJSON> session =
        std::make_unique<SessionObjectJSON>();
    bool valid = session->Deserialize(object_ptr->GetObj());
    assert_true(valid);

    sessions.push_back(std::move(session));
  }

  XELOGI("GetTitleSessions found {} sessions.", sessions.size());

  return sessions;
}

static std::vector<HubPlayer> UniqueByXuid(std::vector<HubPlayer> players) {
  std::vector<HubPlayer> unique;
  unique.reserve(players.size());
  for (auto& player : players) {
    auto kept = std::find_if(unique.begin(), unique.end(),
                             [&player](const HubPlayer& other) {
                               return other.xuid == player.xuid;
                             });
    if (kept == unique.end()) {
      unique.push_back(std::move(player));
    } else if (!kept->state && player.state) {
      *kept = std::move(player);
    }
  }
  return unique;
}

std::vector<HubPlayer> XLiveAPI::GetHubPlayers(const std::string& search,
                                               uint32_t limit) {
  std::vector<HubPlayer> players;

  std::string route = "players/list";
  std::string separator = "?";

  if (!search.empty()) {
    // Percent-encode anything that is not unreserved, so a gamertag with a
    // space or symbol cannot break the query string.
    std::string encoded;

    for (const unsigned char character : search) {
      if (std::isalnum(character) || character == '-' || character == '_' ||
          character == '.' || character == '~') {
        encoded += static_cast<char>(character);
      } else {
        encoded += fmt::format("%{:02X}", character);
      }
    }

    route += separator + "search=" + encoded;
    separator = "&";
  }

  if (limit) {
    route += separator + fmt::format("limit={}", limit);
  }

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(BuildEndpoint(route));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("GetHubPlayers error message: {}", response->Message());

    // Hub unreachable - show who we know about rather than an empty browser.
    return PlayersFromCache(limit);
  }

  Document doc;
  doc.Swap(doc.Parse(response->RawResponse().response));

  if (!doc.IsArray()) {
    return players;
  }

  for (Value::ConstValueIterator entry = doc.Begin(); entry != doc.End();
       ++entry) {
    if (!entry->IsObject()) {
      continue;
    }

    HubPlayer player = {};

    if (entry->HasMember("xuid") && (*entry)["xuid"].IsString()) {
      player.xuid = string_util::from_string<uint64_t>(
          (*entry)["xuid"].GetString(), true);
    }

    if (entry->HasMember("gamertag") && (*entry)["gamertag"].IsString()) {
      player.gamertag = (*entry)["gamertag"].GetString();
    }

    // Sent as an uppercase hex string.
    if (entry->HasMember("titleId") && (*entry)["titleId"].IsString()) {
      player.title_id = string_util::from_string<uint32_t>(
          (*entry)["titleId"].GetString(), true);
    }

    if (entry->HasMember("state") && (*entry)["state"].IsNumber()) {
      player.state = (*entry)["state"].GetUint();
    }

    if (entry->HasMember("richPresence") &&
        (*entry)["richPresence"].IsString()) {
      player.rich_presence = (*entry)["richPresence"].GetString();
    }

    if (entry->HasMember("gamerpic") && (*entry)["gamerpic"].IsString()) {
      player.gamerpic_url = (*entry)["gamerpic"].GetString();
    }

    if (player.xuid) {
      players.push_back(player);
    }
  }

  players = UniqueByXuid(std::move(players));

  XELOGD("GetHubPlayers found {} players.", players.size());

  RememberPlayers(players);

  return players;
}

std::future<std::vector<HubPlayer>> XLiveAPI::GetHubPlayersAsync(
    const std::string& search, uint32_t limit) {
  return std::async(std::launch::async, [this, search, limit]() {
    return GetHubPlayers(search, limit);
  });
}

namespace {
// The local copy of a player's friend-request setting, in
// Library/friend_privacy/<online xuid>: one digit, then "*" while the hub has
// not taken it yet. Kept beside the hub's, so the setting survives the hub
// being away and the Friends dialog and the dashboard's Privacy app read the
// same value either way. The pending mark is what stops a later read from
// replacing a change made offline with the hub's older value.
struct LocalPrivacy {
  XLiveAPI::FriendPrivacy value;
  bool pending;
};

std::filesystem::path LocalFriendPrivacyPath(uint64_t xuid) {
  return kernel_state()->emulator()->storage_root() / "Library" /
         "friend_privacy" / fmt::format("{:016X}", xuid);
}

std::optional<LocalPrivacy> LocalFriendPrivacy(uint64_t xuid) {
  std::ifstream file(LocalFriendPrivacyPath(xuid));
  std::string text;
  if (!(file >> text) || text.empty() || text[0] < '0' || text[0] > '2') {
    return std::nullopt;
  }
  return LocalPrivacy{static_cast<XLiveAPI::FriendPrivacy>(text[0] - '0'),
                      text.size() > 1 && text[1] == '*'};
}

void StoreLocalFriendPrivacy(uint64_t xuid, XLiveAPI::FriendPrivacy privacy,
                             bool pending) {
  const auto path = LocalFriendPrivacyPath(xuid);
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream file(path, std::ios::trunc);
  file << static_cast<uint32_t>(privacy) << (pending ? "*" : "");
  if (!file) {
    XELOGE("FriendPrivacy: could not store the local copy at {}",
           xe::path_to_utf8(path));
  }
}
}  // namespace

bool XLiveAPI::SetFriendPrivacy(uint64_t xuid, FriendPrivacy privacy) {
  StoreLocalFriendPrivacy(xuid, privacy, true);

  Document doc;
  doc.SetObject();
  doc.AddMember("xuid", fmt::format("{:016X}", xuid), doc.GetAllocator());
  doc.AddMember("privacy", static_cast<uint32_t>(privacy), doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/friendprivacy"),
           reinterpret_cast<const uint8_t*>(buffer.GetString()));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED &&
      response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("SetFriendPrivacy: hub did not take it: {}", response->Message());
    return false;
  }
  StoreLocalFriendPrivacy(xuid, privacy, false);
  return true;
}

bool XLiveAPI::PublishFriendPrivacy(uint64_t xuid, FriendPrivacy privacy,
                                    const std::vector<uint64_t>& friends) {
  StoreLocalFriendPrivacy(xuid, privacy, true);

  Document doc;
  doc.SetObject();

  const std::string xuid_str = fmt::format("{:016X}", xuid);

  doc.AddMember("xuid", xuid_str, doc.GetAllocator());
  doc.AddMember("privacy", static_cast<uint32_t>(privacy), doc.GetAllocator());

  Value friends_array(kArrayType);

  for (const uint64_t friend_xuid : friends) {
    Value entry(fmt::format("{:016X}", friend_xuid), doc.GetAllocator());
    friends_array.PushBack(entry.Move(), doc.GetAllocator());
  }

  doc.AddMember("friends", friends_array, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/friendprivacy"),
           reinterpret_cast<const uint8_t*>(buffer.GetString()));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED &&
      response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("PublishFriendPrivacy error message: {}", response->Message());
    return false;
  }
  StoreLocalFriendPrivacy(xuid, privacy, false);
  return true;
}

// The hub keeps no friend graph of its own: it shows (dash friends.xml) and
// judges (friends of friends) from the list each client publishes. Until now
// only changing the privacy setting in the Friends dialog published it, so a
// profile that never did had no friends on the hub at all.
bool XLiveAPI::PublishFriendList(uint64_t profile_xuid) {
  const auto profile = kernel_state()->xam_state()->GetUserProfile(profile_xuid);
  if (!profile) {
    return false;
  }
  const uint64_t online_xuid = profile->GetOnlineXUID();
  if (!online_xuid) {
    return false;
  }
  const auto friends =
      kernel_state()->friends_manager()->GetFriendsXUIDs(profile->xuid());
  return PublishFriendPrivacy(
      online_xuid, GetFriendPrivacy(online_xuid),
      std::vector<uint64_t>(friends.cbegin(), friends.cend()));
}

XLiveAPI::FriendPrivacy XLiveAPI::GetFriendPrivacy(uint64_t xuid) {
  const auto local = LocalFriendPrivacy(xuid);

  // Changed while the hub was away: this copy is the newer one, so it goes
  // up rather than being replaced by what the hub still has.
  if (local && local->pending) {
    SetFriendPrivacy(xuid, local->value);
    return local->value;
  }

  const FriendPrivacy fallback =
      local ? local->value : FriendPrivacy::kAnyone;

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(BuildEndpoint(
      fmt::format("players/friendprivacy/{:016X}", xuid)));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    return fallback;
  }

  Document doc;
  doc.Swap(doc.Parse(response->RawResponse().response));

  if (!doc.IsObject() || !doc.HasMember("privacy") ||
      !doc["privacy"].IsUint() || doc["privacy"].GetUint() > 2) {
    return fallback;
  }

  // The hub is the copy friend requests are judged against, so it wins; the
  // local one follows it.
  const auto remote = static_cast<FriendPrivacy>(doc["privacy"].GetUint());
  if (!local || local->value != remote) {
    StoreLocalFriendPrivacy(xuid, remote, false);
  }
  return remote;
}

namespace {
std::filesystem::path LocalAccountTokenPath(uint64_t xuid) {
  return kernel_state()->emulator()->storage_root() / "Library" /
         "hub_account" / fmt::format("{:016X}", xuid);
}

void StoreLocalAccountToken(uint64_t xuid, const std::string& token) {
  const auto path = LocalAccountTokenPath(xuid);
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream file(path, std::ios::trunc);
  file << token;
  if (!file) {
    XELOGE("Account: could not store the device token at {}",
           xe::path_to_utf8(path));
  }
}

std::string JsonText(const Document& doc) {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);
  return buffer.GetString();
}

std::string MemberString(const Document& doc, const char* name) {
  return doc.IsObject() && doc.HasMember(name) && doc[name].IsString()
             ? std::string(doc[name].GetString())
             : std::string();
}

uint64_t ParseXuid(const std::string& text) {
  if (text.size() != 16) {
    return 0;
  }
  return std::strtoull(text.c_str(), nullptr, 16);
}
}  // namespace

std::string XLiveAPI::LocalAccountToken(uint64_t online_xuid) {
  if (!online_xuid) {
    return {};
  }
  std::ifstream file(LocalAccountTokenPath(online_xuid));
  std::string token;
  if (!(file >> token)) {
    return {};
  }
  return token;
}

XLiveAPI::AccountState XLiveAPI::GetAccountState(uint64_t online_xuid) {
  AccountState state;
  if (!online_xuid) {
    return state;
  }

  Document request;
  request.SetObject();
  auto& alloc = request.GetAllocator();
  request.AddMember("xuid", Value(fmt::format("{:016X}", online_xuid), alloc),
                    alloc);
  request.AddMember("token", Value(LocalAccountToken(online_xuid), alloc),
                    alloc);
  const std::string body = JsonText(request);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/account/status"),
           reinterpret_cast<const uint8_t*>(body.c_str()));
  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK ||
      !response->RawResponse().response) {
    return state;
  }

  Document doc;
  doc.Parse(response->RawResponse().response);
  if (doc.HasParseError() || !doc.IsObject()) {
    return state;
  }
  state.reachable = true;
  state.claimed = doc.HasMember("claimed") && doc["claimed"].IsBool() &&
                  doc["claimed"].GetBool();
  state.token_valid = doc.HasMember("tokenValid") &&
                      doc["tokenValid"].IsBool() && doc["tokenValid"].GetBool();
  state.gamertag = MemberString(doc, "gamertag");
  return state;
}

XLiveAPI::AccountResult XLiveAPI::ClaimAccount(uint64_t online_xuid,
                                               const std::string& gamertag,
                                               const std::string& password) {
  AccountResult result;
  Document request;
  request.SetObject();
  auto& alloc = request.GetAllocator();
  request.AddMember("xuid", Value(fmt::format("{:016X}", online_xuid), alloc),
                    alloc);
  request.AddMember("gamertag", Value(gamertag, alloc), alloc);
  request.AddMember("password", Value(password, alloc), alloc);
  const std::string body = JsonText(request);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/account/claim"),
           reinterpret_cast<const uint8_t*>(body.c_str()));
  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK ||
      !response->RawResponse().response) {
    return result;
  }

  Document doc;
  doc.Parse(response->RawResponse().response);
  if (doc.HasParseError() || !doc.IsObject()) {
    return result;
  }
  result.outcome = MemberString(doc, "outcome");
  result.field = MemberString(doc, "field");
  if (result.outcome == "claimed") {
    const std::string token = MemberString(doc, "token");
    if (!token.empty()) {
      StoreLocalAccountToken(online_xuid, token);
    }
    result.xuid = online_xuid;
    result.gamertag = MemberString(doc, "gamertag");
  }
  return result;
}

XLiveAPI::AccountResult XLiveAPI::RecoverAccount(const std::string& gamertag,
                                                 const std::string& password) {
  AccountResult result;
  Document request;
  request.SetObject();
  auto& alloc = request.GetAllocator();
  request.AddMember("gamertag", Value(gamertag, alloc), alloc);
  request.AddMember("password", Value(password, alloc), alloc);
  const std::string body = JsonText(request);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/account/recover"),
           reinterpret_cast<const uint8_t*>(body.c_str()));
  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK ||
      !response->RawResponse().response) {
    return result;
  }

  Document doc;
  doc.Parse(response->RawResponse().response);
  if (doc.HasParseError() || !doc.IsObject()) {
    return result;
  }
  result.outcome = MemberString(doc, "outcome");
  if (result.outcome == "recovered") {
    result.xuid = ParseXuid(MemberString(doc, "xuid"));
    result.gamertag = MemberString(doc, "gamertag");
    const std::string token = MemberString(doc, "token");
    if (!result.xuid || token.empty()) {
      result.outcome = "invalid";
      return result;
    }
    StoreLocalAccountToken(result.xuid, token);
  }
  return result;
}

XLiveAPI::AccountResult XLiveAPI::ChangeAccountPassword(
    uint64_t online_xuid, const std::string& password,
    const std::string& new_password) {
  AccountResult result;
  Document request;
  request.SetObject();
  auto& alloc = request.GetAllocator();
  request.AddMember("xuid", Value(fmt::format("{:016X}", online_xuid), alloc),
                    alloc);
  request.AddMember("token", Value(LocalAccountToken(online_xuid), alloc),
                    alloc);
  request.AddMember("password", Value(password, alloc), alloc);
  request.AddMember("newPassword", Value(new_password, alloc), alloc);
  const std::string body = JsonText(request);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/account/password"),
           reinterpret_cast<const uint8_t*>(body.c_str()));
  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK ||
      !response->RawResponse().response) {
    return result;
  }

  Document doc;
  doc.Parse(response->RawResponse().response);
  if (doc.HasParseError() || !doc.IsObject()) {
    return result;
  }
  result.outcome = MemberString(doc, "outcome");
  result.field = MemberString(doc, "field");
  return result;
}

XLiveAPI::AccountResult XLiveAPI::RenameAccount(uint64_t online_xuid,
                                                const std::string& gamertag) {
  AccountResult result;
  Document request;
  request.SetObject();
  auto& alloc = request.GetAllocator();
  request.AddMember("xuid", Value(fmt::format("{:016X}", online_xuid), alloc),
                    alloc);
  request.AddMember("token", Value(LocalAccountToken(online_xuid), alloc),
                    alloc);
  request.AddMember("gamertag", Value(gamertag, alloc), alloc);
  const std::string body = JsonText(request);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/account/rename"),
           reinterpret_cast<const uint8_t*>(body.c_str()));
  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK ||
      !response->RawResponse().response) {
    return result;
  }

  Document doc;
  doc.Parse(response->RawResponse().response);
  if (doc.HasParseError() || !doc.IsObject()) {
    return result;
  }
  result.outcome = MemberString(doc, "outcome");
  result.field = MemberString(doc, "field");
  result.gamertag = MemberString(doc, "gamertag");
  return result;
}

std::optional<bool> XLiveAPI::IsGamertagAvailable(const std::string& gamertag) {
  std::string query;
  for (const char c : gamertag) {
    if (std::isalnum(static_cast<unsigned char>(c))) {
      query.push_back(c);
    } else if (c == ' ') {
      query += "%20";
    } else {
      return false;
    }
  }

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(BuildEndpoint(
      fmt::format("players/account/available?gamertag={}", query)));
  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK ||
      !response->RawResponse().response) {
    return std::nullopt;
  }
  Document doc;
  doc.Parse(response->RawResponse().response);
  if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("available") ||
      !doc["available"].IsBool()) {
    return std::nullopt;
  }
  return doc["available"].GetBool();
}

XLiveAPI::FriendRequestOutcome XLiveAPI::SendFriendRequest(uint64_t from_xuid,
                                                          uint64_t to_xuid) {
  Document doc;
  doc.SetObject();

  const std::string from_str = fmt::format("{:016X}", from_xuid);
  const std::string to_str = fmt::format("{:016X}", to_xuid);

  doc.AddMember("fromXuid", from_str, doc.GetAllocator());
  doc.AddMember("toXuid", to_str, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/friendrequest"),
           reinterpret_cast<const uint8_t*>(buffer.GetString()));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED &&
      response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("SendFriendRequest error message: {}", response->Message());

    // The hub could not be asked. Adding locally is the pre-existing
    // behaviour, and no approval rule is being bypassed - the hub simply has
    // no opinion to enforce.
    return FriendRequestOutcome::kAccepted;
  }

  Document result;
  result.Swap(result.Parse(response->RawResponse().response));

  if (result.IsObject() && result.HasMember("outcome") &&
      result["outcome"].IsString() &&
      std::string(result["outcome"].GetString()) == "pending") {
    return FriendRequestOutcome::kPending;
  }

  return FriendRequestOutcome::kAccepted;
}

std::vector<HubPlayer> XLiveAPI::GetIncomingFriendRequests(uint64_t xuid) {
  std::vector<HubPlayer> requests;

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(
      BuildEndpoint(fmt::format("players/friendrequests/{:016X}", xuid)));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    return requests;
  }

  Document doc;
  doc.Swap(doc.Parse(response->RawResponse().response));

  if (!doc.IsArray()) {
    return requests;
  }

  for (Value::ConstValueIterator entry = doc.Begin(); entry != doc.End();
       ++entry) {
    if (!entry->IsObject()) {
      continue;
    }

    HubPlayer requester = {};

    if (entry->HasMember("xuid") && (*entry)["xuid"].IsString()) {
      requester.xuid = string_util::from_string<uint64_t>(
          (*entry)["xuid"].GetString(), true);
    }

    if (entry->HasMember("gamertag") && (*entry)["gamertag"].IsString()) {
      requester.gamertag = (*entry)["gamertag"].GetString();
    }

    if (entry->HasMember("gamerpic") && (*entry)["gamerpic"].IsString()) {
      requester.gamerpic_url = (*entry)["gamerpic"].GetString();
    }

    if (requester.xuid) {
      requests.push_back(requester);
    }
  }

  requests = UniqueByXuid(std::move(requests));

  RememberPlayers(requests);

  return requests;
}

std::future<std::vector<HubPlayer>> XLiveAPI::GetIncomingFriendRequestsAsync(
    uint64_t xuid) {
  return std::async(std::launch::async,
                    [this, xuid]() { return GetIncomingFriendRequests(xuid); });
}

std::future<std::vector<uint64_t>> XLiveAPI::DrainFriendApprovalsAsync(
    uint64_t xuid) {
  return std::async(std::launch::async,
                    [this, xuid]() { return DrainFriendApprovals(xuid); });
}

void XLiveAPI::RespondToFriendRequest(uint64_t xuid, uint64_t from_xuid,
                                      bool approve) {
  Document doc;
  doc.SetObject();

  const std::string xuid_str = fmt::format("{:016X}", xuid);
  const std::string from_str = fmt::format("{:016X}", from_xuid);

  doc.AddMember("xuid", xuid_str, doc.GetAllocator());
  doc.AddMember("fromXuid", from_str, doc.GetAllocator());
  doc.AddMember("approve", approve, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/friendrequest/respond"),
           reinterpret_cast<const uint8_t*>(buffer.GetString()));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED &&
      response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("RespondToFriendRequest error message: {}", response->Message());
  }
}

void XLiveAPI::BlockPlayer(uint64_t xuid, uint64_t target_xuid, bool block) {
  Document doc;
  doc.SetObject();

  const std::string xuid_str = fmt::format("{:016X}", xuid);
  const std::string target_str = fmt::format("{:016X}", target_xuid);

  doc.AddMember("xuid", xuid_str, doc.GetAllocator());
  doc.AddMember("targetXuid", target_str, doc.GetAllocator());
  doc.AddMember("block", block, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/block"),
           reinterpret_cast<const uint8_t*>(buffer.GetString()));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED &&
      response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("BlockPlayer error message: {}", response->Message());
  }
}

std::vector<HubPlayer> XLiveAPI::GetBlockedPlayers(uint64_t xuid) {
  std::vector<HubPlayer> blocked;

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Get(BuildEndpoint(fmt::format("players/blocked/{:016X}", xuid)));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    return blocked;
  }

  Document doc;
  doc.Swap(doc.Parse(response->RawResponse().response));

  if (!doc.IsArray()) {
    return blocked;
  }

  for (Value::ConstValueIterator entry = doc.Begin(); entry != doc.End();
       ++entry) {
    if (!entry->IsObject()) {
      continue;
    }

    HubPlayer player = {};

    if (entry->HasMember("xuid") && (*entry)["xuid"].IsString()) {
      player.xuid = string_util::from_string<uint64_t>(
          (*entry)["xuid"].GetString(), true);
    }

    if (entry->HasMember("gamertag") && (*entry)["gamertag"].IsString()) {
      player.gamertag = (*entry)["gamertag"].GetString();
    }

    if (entry->HasMember("gamerpic") && (*entry)["gamerpic"].IsString()) {
      player.gamerpic_url = (*entry)["gamerpic"].GetString();
    }

    if (player.xuid) {
      blocked.push_back(player);
    }
  }

  blocked = UniqueByXuid(std::move(blocked));

  RememberPlayers(blocked);

  return blocked;
}

std::vector<HubPlayer> XLiveAPI::GetRecentPlayers(uint64_t xuid) {
  std::vector<HubPlayer> recent;

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Get(BuildEndpoint(fmt::format("players/recentplayers/{:016X}", xuid)));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    // Hub unreachable. The saved players are not the same thing as "played
    // with in the last 48 hours" - that window is the hub's to know - but
    // they are the people this console has actually met, which is far more
    // use than nothing.
    return PlayersFromCache();
  }

  Document doc;
  doc.Swap(doc.Parse(response->RawResponse().response));

  if (!doc.IsArray()) {
    return recent;
  }

  for (Value::ConstValueIterator entry = doc.Begin(); entry != doc.End();
       ++entry) {
    if (!entry->IsObject()) {
      continue;
    }

    HubPlayer player = {};

    if (entry->HasMember("xuid") && (*entry)["xuid"].IsString()) {
      player.xuid = string_util::from_string<uint64_t>(
          (*entry)["xuid"].GetString(), true);
    }

    if (entry->HasMember("gamertag") && (*entry)["gamertag"].IsString()) {
      player.gamertag = (*entry)["gamertag"].GetString();
    }

    if (entry->HasMember("gamerpic") && (*entry)["gamerpic"].IsString()) {
      player.gamerpic_url = (*entry)["gamerpic"].GetString();
    }

    if (entry->HasMember("titleId") && (*entry)["titleId"].IsString()) {
      player.title_id = string_util::from_string<uint32_t>(
          (*entry)["titleId"].GetString(), true);
    }

    // Reused to carry when they were last seen, so the row can say so.
    if (entry->HasMember("lastSeen") && (*entry)["lastSeen"].IsString()) {
      player.rich_presence = (*entry)["lastSeen"].GetString();
    }

    if (player.xuid) {
      recent.push_back(player);
    }
  }

  recent = UniqueByXuid(std::move(recent));

  RememberPlayers(recent);

  return recent;
}

std::future<std::vector<HubPlayer>> XLiveAPI::GetRecentPlayersAsync(
    uint64_t xuid) {
  return std::async(std::launch::async,
                    [this, xuid]() { return GetRecentPlayers(xuid); });
}

std::future<std::vector<HubPlayer>> XLiveAPI::GetBlockedPlayersAsync(
    uint64_t xuid) {
  return std::async(std::launch::async,
                    [this, xuid]() { return GetBlockedPlayers(xuid); });
}

// ---- Offline identity cache ---------------------------------------------

void XLiveAPI::RememberPlayers(const std::vector<HubPlayer>& players) {
  if (players.empty() || !kernel_state() || !kernel_state()->xam_state()) {
    return;
  }

  auto* db = kernel_state()->xam_state()->friends_db();

  if (!db || !db->is_open()) {
    return;
  }

  for (const auto& player : players) {
    if (!player.xuid) {
      continue;
    }

    db->RecordSeenPlayer(player.xuid, player.gamertag);
  }
}

std::vector<HubPlayer> XLiveAPI::PlayersFromCache(size_t limit) {
  std::vector<HubPlayer> players;

  if (!kernel_state() || !kernel_state()->xam_state()) {
    return players;
  }

  auto* db = kernel_state()->xam_state()->friends_db();

  if (!db || !db->is_open()) {
    return players;
  }

  for (const auto& record : db->GetSeenPlayers(limit)) {
    HubPlayer player = {};
    player.xuid = record.xuid;
    player.gamertag = record.gamertag;

    // Presence is live state - the hub is the only source for it, so a cached
    // row deliberately reports none rather than a stale title or status.
    players.push_back(std::move(player));
  }

  if (!players.empty()) {
    XELOGI("Hub unavailable: {} player(s) from the local cache",
           players.size());
  }

  return players;
}

// ---- Messages -----------------------------------------------------------

SendMessageOutcome XLiveAPI::SendTextMessage(uint64_t from_xuid,
                                            uint64_t to_xuid,
                                            const std::string& text) {
  Document doc;
  doc.SetObject();

  const std::string from_str = fmt::format("{:016X}", from_xuid);
  const std::string to_str = fmt::format("{:016X}", to_xuid);

  doc.AddMember("xuid", from_str, doc.GetAllocator());
  doc.AddMember("targetXuid", to_str, doc.GetAllocator());
  doc.AddMember("kind", std::string("text"), doc.GetAllocator());
  doc.AddMember("text", text, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/message"),
           reinterpret_cast<const uint8_t*>(buffer.GetString()));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED &&
      response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("SendTextMessage error message: {}", response->Message());
    return SendMessageOutcome::kInvalid;
  }

  Document result;
  result.Swap(result.Parse(response->RawResponse().response));

  if (result.IsObject() && result.HasMember("outcome") &&
      result["outcome"].IsString()) {
    const std::string outcome = result["outcome"].GetString();

    if (outcome == "denied") {
      return SendMessageOutcome::kDenied;
    }

    if (outcome == "invalid") {
      return SendMessageOutcome::kInvalid;
    }
  }

  return SendMessageOutcome::kSent;
}

SendMessageOutcome XLiveAPI::SendVoiceMessage(uint64_t from_xuid,
                                              uint64_t to_xuid,
                                              const std::vector<int16_t>& pcm,
                                              uint32_t sample_rate) {
  if (pcm.empty() || !sample_rate) {
    return SendMessageOutcome::kInvalid;
  }

  const int pcm_bytes = static_cast<int>(pcm.size() * sizeof(int16_t));

  // Base64 of the raw samples. AV_BASE64_SIZE covers the padding and the
  // terminator, so the buffer is never short.
  const int encoded_size = AV_BASE64_SIZE(pcm_bytes);
  std::vector<char> encoded(encoded_size);

  if (!av_base64_encode(encoded.data(), encoded_size,
                        reinterpret_cast<const uint8_t*>(pcm.data()),
                        pcm_bytes)) {
    return SendMessageOutcome::kInvalid;
  }

  const std::string audio(encoded.data());

  const uint32_t duration_ms =
      static_cast<uint32_t>((pcm.size() * 1000ull) / sample_rate);

  Document doc;
  doc.SetObject();

  const std::string from_str = fmt::format("{:016X}", from_xuid);
  const std::string to_str = fmt::format("{:016X}", to_xuid);

  doc.AddMember("xuid", from_str, doc.GetAllocator());
  doc.AddMember("targetXuid", to_str, doc.GetAllocator());
  doc.AddMember("kind", std::string("voice"), doc.GetAllocator());
  doc.AddMember("audio", audio, doc.GetAllocator());
  doc.AddMember("sampleRate", sample_rate, doc.GetAllocator());
  doc.AddMember("durationMs", duration_ms, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  Writer<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/message"),
           reinterpret_cast<const uint8_t*>(buffer.GetString()));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED &&
      response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("SendVoiceMessage error message: {}", response->Message());
    return SendMessageOutcome::kInvalid;
  }

  Document result;
  result.Swap(result.Parse(response->RawResponse().response));

  if (result.IsObject() && result.HasMember("outcome") &&
      result["outcome"].IsString()) {
    const std::string outcome = result["outcome"].GetString();

    if (outcome == "denied") {
      return SendMessageOutcome::kDenied;
    }

    if (outcome == "invalid") {
      return SendMessageOutcome::kInvalid;
    }
  }

  return SendMessageOutcome::kSent;
}

std::vector<HubMessage> XLiveAPI::GetMessages(uint64_t xuid,
                                              const std::string& kind) {
  std::vector<HubMessage> messages;

  std::string route = fmt::format("players/messages/{:016X}", xuid);

  if (!kind.empty()) {
    route += fmt::format("?kind={}", kind);
  }

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(BuildEndpoint(route));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    return messages;
  }

  Document doc;
  doc.Swap(doc.Parse(response->RawResponse().response));

  if (!doc.IsArray()) {
    return messages;
  }

  for (Value::ConstValueIterator entry = doc.Begin(); entry != doc.End();
       ++entry) {
    if (!entry->IsObject()) {
      continue;
    }

    HubMessage message = {};

    if (entry->HasMember("id") && (*entry)["id"].IsString()) {
      message.id = (*entry)["id"].GetString();
    }

    if (entry->HasMember("fromXuid") && (*entry)["fromXuid"].IsString()) {
      message.from_xuid = string_util::from_string<uint64_t>(
          (*entry)["fromXuid"].GetString(), true);
    }

    if (entry->HasMember("fromName") && (*entry)["fromName"].IsString()) {
      message.from_name = (*entry)["fromName"].GetString();
    }

    if (entry->HasMember("kind") && (*entry)["kind"].IsString()) {
      message.voice = std::string((*entry)["kind"].GetString()) == "voice";
    }

    if (entry->HasMember("text") && (*entry)["text"].IsString()) {
      message.text = (*entry)["text"].GetString();
    }

    if (entry->HasMember("durationMs") && (*entry)["durationMs"].IsUint()) {
      message.duration_ms = (*entry)["durationMs"].GetUint();
    }

    if (entry->HasMember("read") && (*entry)["read"].IsBool()) {
      message.read = (*entry)["read"].GetBool();
    }

    if (entry->HasMember("createdAt") && (*entry)["createdAt"].IsString()) {
      message.created_at = (*entry)["createdAt"].GetString();
    }

    if (message.id.empty()) {
      continue;
    }

    messages.push_back(message);
  }

  return messages;
}

std::future<std::vector<HubMessage>> XLiveAPI::GetMessagesAsync(
    uint64_t xuid, const std::string& kind) {
  return std::async(std::launch::async,
                    [this, xuid, kind]() { return GetMessages(xuid, kind); });
}

void XLiveAPI::MarkMessageUnread(uint64_t xuid, const std::string& id) {
  Get(BuildEndpoint(
      fmt::format("players/message/{:016X}/{}/unread", xuid, id)));
}

std::optional<HubPlayerCard> XLiveAPI::GetPlayerCard(uint64_t xuid) {
  auto* friends_db = kernel_state()->xam_state()->friends_db();
  const bool has_db = friends_db && friends_db->is_open();

  const auto saved_card = [&]() -> std::optional<HubPlayerCard> {
    auto saved = has_db ? friends_db->GetPlayerCard(xuid) : std::nullopt;
    if (!saved) {
      return std::nullopt;
    }
    HubPlayerCard card = {};
    card.gamertag = std::move(saved->gamertag);
    card.rep = saved->rep;
    card.gamerscore = saved->gamerscore;
    card.zone = std::move(saved->zone);
    card.gamerpic = std::move(saved->gamerpic);
    return card;
  };

  if (!IsConnectedToServer()) {
    return saved_card();
  }

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Get(BuildEndpoint(fmt::format("players/{:016X}/card", xuid)));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    return saved_card();
  }

  Document doc;
  doc.Swap(doc.Parse(response->RawResponse().response));

  if (!doc.IsObject() || !doc.HasMember("found") || !doc["found"].IsBool() ||
      !doc["found"].GetBool()) {
    return saved_card();
  }

  HubPlayerCard card = {};

  if (doc.HasMember("gamertag") && doc["gamertag"].IsString()) {
    card.gamertag = doc["gamertag"].GetString();
  }
  if (doc.HasMember("rep") && doc["rep"].IsNumber()) {
    card.rep = static_cast<float>(doc["rep"].GetDouble());
  }
  if (doc.HasMember("gamerscore") && doc["gamerscore"].IsNumber()) {
    card.gamerscore = static_cast<uint32_t>(doc["gamerscore"].GetDouble());
  }
  if (doc.HasMember("zone") && doc["zone"].IsString()) {
    card.zone = doc["zone"].GetString();
  }

  card.gamerpic = GetUserGamerpicTile(xuid, false);

  if (has_db) {
    friends_db->SetPlayerCard(xuid, {.gamertag = card.gamertag,
                                     .rep = card.rep,
                                     .gamerscore = card.gamerscore,
                                     .zone = card.zone,
                                     .gamerpic = card.gamerpic});
    if (card.gamertag.empty() || card.gamerpic.empty()) {
      return saved_card();
    }
  }
  return card;
}

std::future<std::optional<HubPlayerCard>> XLiveAPI::GetPlayerCardAsync(
    uint64_t xuid) {
  return std::async(std::launch::async,
                    [this, xuid]() { return GetPlayerCard(xuid); });
}

bool XLiveAPI::GetMessageAudio(uint64_t xuid, const std::string& id,
                               std::vector<int16_t>& pcm_out,
                               uint32_t& sample_rate) {
  pcm_out.clear();
  sample_rate = 0;

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(BuildEndpoint(
      fmt::format("players/message/{:016X}/{}/audio", xuid, id)));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    return false;
  }

  Document doc;
  doc.Swap(doc.Parse(response->RawResponse().response));

  if (!doc.IsObject() || !doc.HasMember("audio") || !doc["audio"].IsString()) {
    return false;
  }

  if (doc.HasMember("sampleRate") && doc["sampleRate"].IsUint()) {
    sample_rate = doc["sampleRate"].GetUint();
  }

  const char* encoded = doc["audio"].GetString();
  const rapidjson::SizeType encoded_length = doc["audio"].GetStringLength();

  // Decoded output is always smaller than its base64; 3 bytes per 4 chars.
  std::vector<uint8_t> decoded((encoded_length / 4) * 3 + 4);

  const int decoded_size = av_base64_decode(
      decoded.data(), encoded, static_cast<int>(decoded.size()));

  if (decoded_size <= 0) {
    return false;
  }

  pcm_out.resize(decoded_size / sizeof(int16_t));
  std::memcpy(pcm_out.data(), decoded.data(),
              pcm_out.size() * sizeof(int16_t));

  return !pcm_out.empty();
}

MessageCounts XLiveAPI::GetMessageCounts(uint64_t xuid) {
  MessageCounts counts = {};

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Get(BuildEndpoint(fmt::format("players/messagecounts/{:016X}", xuid)));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    return counts;
  }

  Document doc;
  doc.Swap(doc.Parse(response->RawResponse().response));

  if (!doc.IsObject()) {
    return counts;
  }

  if (doc.HasMember("text") && doc["text"].IsUint()) {
    counts.text = doc["text"].GetUint();
  }

  if (doc.HasMember("voice") && doc["voice"].IsUint()) {
    counts.voice = doc["voice"].GetUint();
  }

  std::map<std::string, std::string> party_invites;
  if (doc.HasMember("partyInvites") && doc["partyInvites"].IsArray()) {
    for (const auto& invite : doc["partyInvites"].GetArray()) {
      if (invite.IsObject() && invite.HasMember("id") &&
          invite["id"].IsString() && invite.HasMember("from") &&
          invite["from"].IsString()) {
        party_invites[invite["id"].GetString()] = invite["from"].GetString();
      }
    }
  }
  NexiaParty::Get().SetInvites(std::move(party_invites));

  return counts;
}

void XLiveAPI::MarkMessageRead(uint64_t xuid, const std::string& id) {
  Document doc;
  doc.SetObject();

  const std::string xuid_str = fmt::format("{:016X}", xuid);

  doc.AddMember("xuid", xuid_str, doc.GetAllocator());
  doc.AddMember("id", id, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  Post(BuildEndpoint("players/message/read"),
       reinterpret_cast<const uint8_t*>(buffer.GetString()));
}

void XLiveAPI::DeleteMessage(uint64_t xuid, const std::string& id) {
  Document doc;
  doc.SetObject();

  const std::string xuid_str = fmt::format("{:016X}", xuid);

  doc.AddMember("xuid", xuid_str, doc.GetAllocator());
  doc.AddMember("id", id, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  Post(BuildEndpoint("players/message/delete"),
       reinterpret_cast<const uint8_t*>(buffer.GetString()));
}

void XLiveAPI::SetMessageCountsCallback(std::function<void()> callback) {
  std::lock_guard<std::mutex> lock(message_poll_mutex_);
  counts_callback_ = std::move(callback);
}

void XLiveAPI::StartMessageNotifications() {
  {
    std::lock_guard<std::mutex> lock(message_poll_mutex_);

    if (message_poll_running_) {
      return;
    }

    message_poll_running_ = true;
    message_poll_wake_ = true;
  }

  message_poll_thread_ =
      std::thread([this]() { this->MessageNotificationMain(); });
}

void XLiveAPI::StopMessageNotifications() {
  {
    std::lock_guard<std::mutex> lock(message_poll_mutex_);

    if (!message_poll_running_) {
      return;
    }

    message_poll_running_ = false;
  }

  message_poll_cv_.notify_all();

  if (message_poll_thread_.joinable()) {
    message_poll_thread_.join();
  }

  // Signed out: nothing is waiting for anybody, so the badge must go.
  watched_xuid_.store(0, std::memory_order_relaxed);
  unread_text_.store(0, std::memory_order_relaxed);
  unread_voice_.store(0, std::memory_order_relaxed);
  counts_revision_.fetch_add(1, std::memory_order_relaxed);
}

void XLiveAPI::RefreshMessageCounts() {
  {
    std::lock_guard<std::mutex> lock(message_poll_mutex_);
    message_poll_wake_ = true;
  }

  message_poll_cv_.notify_all();
}

void XLiveAPI::MessageNotificationMain() {
  xe::threading::set_name("Nexia Message Notifications");

  // Slow on purpose. Mail is not latency sensitive and this runs for the whole
  // session, including while a game is being played.
  constexpr auto kPollInterval = std::chrono::seconds(15);

  while (true) {
    std::function<void()> callback;

    {
      std::unique_lock<std::mutex> lock(message_poll_mutex_);

      if (!message_poll_running_) {
        return;
      }

      // A manual refresh sets wake_ and skips the wait entirely.
      if (!message_poll_wake_) {
        message_poll_cv_.wait_for(lock, kPollInterval, [this]() {
          return !message_poll_running_ || message_poll_wake_;
        });
      }

      if (!message_poll_running_) {
        return;
      }

      message_poll_wake_ = false;
      callback = counts_callback_;
    }

    // Resolved every tick: signing in, signing out and switching profiles all
    // just change what comes back here.
    uint64_t xuid = 0;

    if (kernel_state() && kernel_state()->xam_state()) {
      const auto profile = kernel_state()->xam_state()->GetUserProfile(
          static_cast<uint32_t>(0));

      if (profile) {
        xuid = profile->GetOnlineXUID();
      }
    }

    watched_xuid_.store(xuid, std::memory_order_relaxed);

    const MessageCounts counts = xuid ? GetMessageCounts(xuid) : MessageCounts{};

    const uint32_t previous_text =
        unread_text_.exchange(counts.text, std::memory_order_relaxed);
    const uint32_t previous_voice =
        unread_voice_.exchange(counts.voice, std::memory_order_relaxed);

    if (previous_text != counts.text || previous_voice != counts.voice) {
      counts_revision_.fetch_add(1, std::memory_order_relaxed);

      if (callback) {
        callback();
      }
    }
  }
}

std::vector<uint64_t> XLiveAPI::DrainFriendApprovals(uint64_t xuid) {
  std::vector<uint64_t> approvals;

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(
      BuildEndpoint(fmt::format("players/friendresponses/{:016X}", xuid)));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    return approvals;
  }

  Document doc;
  doc.Swap(doc.Parse(response->RawResponse().response));

  if (!doc.IsArray()) {
    return approvals;
  }

  for (Value::ConstValueIterator entry = doc.Begin(); entry != doc.End();
       ++entry) {
    if (!entry->IsObject() || !entry->HasMember("xuid") ||
        !(*entry)["xuid"].IsString()) {
      continue;
    }

    const uint64_t approver = string_util::from_string<uint64_t>(
        (*entry)["xuid"].GetString(), true);

    if (approver) {
      approvals.push_back(approver);
    }
  }

  return approvals;
}

const std::vector<std::unique_ptr<SessionObjectJSON>> XLiveAPI::SessionSearch(
    XGI_SESSION_SEARCH* data, uint32_t num_users) {
  std::string endpoint = BuildEndpoint(
      fmt::format("title/{:08X}/sessions/search", kernel_state()->title_id()));

  const auto user_profile =
      kernel_state()->xam_state()->GetUserProfile(data->user_index);

  Document doc;
  doc.SetObject();

  doc.AddMember("searchIndex", data->proc_index, doc.GetAllocator());
  doc.AddMember("resultsCount", data->num_results, doc.GetAllocator());
  doc.AddMember("numUsers", num_users, doc.GetAllocator());

  // Hosts on a different title update cannot play together, so the hub is
  // asked for our version only. Read after the title update is applied, so it
  // is the updated executable's version.
  const std::string& title_version = kernel_state()->emulator()->title_version();

  if (!title_version.empty()) {
    Value version_value;
    version_value.SetString(
        title_version.c_str(),
        static_cast<rapidjson::SizeType>(title_version.size()),
        doc.GetAllocator());

    doc.AddMember("version", version_value, doc.GetAllocator());
  }

  const xam::XUSER_CONTEXT* contexts_ptr =
      kernel_memory()->TranslateVirtual<xam::XUSER_CONTEXT*>(data->ctx_ptr);

  const xam::XUSER_PROPERTY* properties_ptr =
      kernel_memory()->TranslateVirtual<xam::XUSER_PROPERTY*>(data->props_ptr);

  std::vector<xam::XUSER_CONTEXT> guest_contexts(contexts_ptr,
                                                 contexts_ptr + data->num_ctx);

  std::vector<xam::XUSER_PROPERTY> guest_properties(
      properties_ptr, properties_ptr + data->num_props);

  std::vector<xam::Property> property_filters;
  std::vector<std::string> serialized_property_filters;

  for (const auto& guest_context : guest_contexts) {
    const xam::Property context(guest_context.context_id, guest_context.value);

    if (context.IsContext()) {
      property_filters.push_back(context);
    }
  }

  for (const auto& guest_property : guest_properties) {
    const xam::Property property(guest_property.property_id.get(),
                                 guest_property.data);

    if (!property.IsContext()) {
      property_filters.push_back(property);
    }
  }

  for (const auto& property : property_filters) {
    const auto serialize_prop = property.SerializeToBase64();

    if (serialize_prop.has_value()) {
      serialized_property_filters.push_back(serialize_prop.value());
    }
  }

  // Filter own sessions from search.
  if (user_profile) {
    const std::string searcher_xuid_str =
        fmt::format("{:016X}", user_profile->GetOnlineXUID());

    doc.AddMember("searcher_xuid", searcher_xuid_str, doc.GetAllocator());
  }

  Value properties_array(kArrayType);

  for (const auto& serialized_property : serialized_property_filters) {
    Value serialized_value(serialized_property, doc.GetAllocator());

    properties_array.PushBack(serialized_value.Move(), doc.GetAllocator());
  }

  doc.AddMember("filters", properties_array, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, reinterpret_cast<const uint8_t*>(buffer.GetString()));

  std::vector<std::unique_ptr<SessionObjectJSON>> sessions;

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("SessionSearch error message: {}", response->Message());
    assert_always();

    return sessions;
  }

  doc.Swap(doc.Parse(response->RawResponse().response));

  const Value& sessionsJsonArray = doc.GetArray();

  for (Value::ConstValueIterator object_ptr = sessionsJsonArray.Begin();
       object_ptr != sessionsJsonArray.End(); ++object_ptr) {
    std::unique_ptr<SessionObjectJSON> session =
        std::make_unique<SessionObjectJSON>();
    bool valid = session->Deserialize(object_ptr->GetObj());
    assert_true(valid);

    sessions.push_back(std::move(session));
  }

  XELOGI("SessionSearch found {} sessions.", sessions.size());

  return sessions;
}

const std::unique_ptr<SessionObjectJSON> XLiveAPI::SessionDetails(
    uint64_t sessionId) {
  std::string endpoint =
      BuildEndpoint(fmt::format("title/{:08X}/sessions/{:016x}/details",
                                kernel_state()->title_id(), sessionId));

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  std::unique_ptr<SessionObjectJSON> session =
      std::make_unique<SessionObjectJSON>();

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("SessionDetails error message: {}", response->Message());
    assert_always();

    return session;
  }

  session = response->Deserialize<SessionObjectJSON>();

  XELOGI("Requesting Session Details.");

  return session;
}

std::unique_ptr<SessionObjectJSON> XLiveAPI::XSessionMigration(
    uint64_t sessionId, XGI_SESSION_MIGRATE* data) {
  std::string endpoint =
      BuildEndpoint(fmt::format("title/{:08X}/sessions/{:016x}/migrate",
                                kernel_state()->title_id(), sessionId));

  Document doc;
  doc.SetObject();

  uint64_t xuid = 0;

  const auto profile =
      kernel_state()->xam_state()->GetUserProfile(data->user_index);

  if (profile) {
    xuid = profile->GetOnlineXUID();
  } else {
    XELOGI("New host is remote.");
  }

  const std::string xuid_str = fmt::format("{:016X}", xuid);

  doc.AddMember("xuid", xuid_str, doc.GetAllocator());
  doc.AddMember("hostAddress", OnlineIP_str(), doc.GetAllocator());
  doc.AddMember("macAddress", GetConsoleMacAddress().to_string(),
                doc.GetAllocator());
  doc.AddMember("port", GetPlayerPort(), doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, (uint8_t*)buffer.GetString());

  std::unique_ptr<SessionObjectJSON> session =
      std::make_unique<SessionObjectJSON>();

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("XSessionMigration error message: {}", response->Message());

    assert_always();

    if (response->StatusCode() == HTTP_STATUS_CODE::HTTP_NOT_FOUND) {
      XELOGE("Cannot migrate session {:016X} not found.", sessionId);
    }

    return session;
  }

  session = response->Deserialize<SessionObjectJSON>();

  XELOGI("Sent XSessionMigration data.");

  return session;
}

std::unique_ptr<ArbitrationObjectJSON> XLiveAPI::XSessionArbitration(
    uint64_t sessionId) {
  std::string endpoint =
      BuildEndpoint(fmt::format("title/{:08X}/sessions/{:016x}/arbitration",
                                kernel_state()->title_id(), sessionId));

  std::unique_ptr<ArbitrationObjectJSON> arbitration =
      std::make_unique<ArbitrationObjectJSON>();

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("XSessionArbitration error message: {}", response->Message());
    assert_always();

    return arbitration;
  }

  arbitration = response->Deserialize<ArbitrationObjectJSON>();

  return arbitration;
}

bool XLiveAPI::SessionFlushStats(uint64_t sessionId,
                                 view_properties_unordered_map stats) {
  std::string endpoint =
      BuildEndpoint(fmt::format("title/{:08X}/sessions/{:016x}/leaderboards",
                                kernel_state()->title_id(), sessionId));

  if (stats.empty()) {
    return true;
  }

  LeaderboardObjectJSON leaderboard = LeaderboardObjectJSON(stats);

  std::string output;
  bool valid = leaderboard.Serialize(output);
  assert_true(valid);

  if (cvars::logging) {
    XELOGI("{}:\n\n{}", __func__, output);
  }

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, (uint8_t*)output.c_str());

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("{} error message: {}", __func__, response->Message());
    // assert_always();

    return false;
  }

  return true;
}

std::unique_ptr<LeaderboardObjectJSON> XLiveAPI::LeaderboardsFind(
    const XGI_XUSER_READ_STATS stats) {
  std::string endpoint = BuildEndpoint(fmt::format("leaderboards/find"));

  auto read_stats = ReadUserStatsObjectJSON(stats);

  std::string read_user_stats_json = "";
  bool valid = read_stats.Serialize(read_user_stats_json);
  assert_true(valid);

  std::unique_ptr<LeaderboardObjectJSON> leaderboards =
      std::make_unique<LeaderboardObjectJSON>();

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, reinterpret_cast<uint8_t*>(read_user_stats_json.data()));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("LeaderboardsFind error message: {}", response->Message());
    assert_always();

    return leaderboards;
  }

  leaderboards = response->Deserialize<LeaderboardObjectJSON>();

  return leaderboards;
}

std::unique_ptr<LeaderboardObjectJSON> XLiveAPI::LeaderboardsEnumerate(
    uint32_t title_id, X_STATS_ENUMERATOR_TYPE type, uint64_t pivot,
    uint32_t rows, std::span<const X_USER_STATS_SPEC> specs) {
  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);

  writer.StartObject();
  writer.String("titleId");
  writer.String(fmt::format("{:08x}", title_id));

  writer.String("by");
  switch (type) {
    case X_STATS_ENUMERATOR_TYPE::XUID:
      writer.String("xuid");
      writer.String("pivot");
      writer.String(fmt::format("{:016X}", pivot));
      break;
    case X_STATS_ENUMERATOR_TYPE::BY_RATING:
      writer.String("rating");
      writer.String("pivot");
      writer.String(fmt::format("{}", static_cast<int64_t>(pivot)));
      break;
    default:
      writer.String("rank");
      writer.String("pivot");
      writer.String(fmt::format("{}", pivot));
      break;
  }

  writer.String("rows");
  writer.Uint(rows);

  writer.String("queries");
  writer.StartArray();
  for (const auto& spec : specs) {
    writer.StartObject();
    writer.String("id");
    writer.Uint(spec.view_id);
    writer.String("statisticIds");
    writer.StartArray();
    const uint32_t num_column_ids = std::min<uint32_t>(
        spec.num_column_ids, X_USER_STATS_ATTRIBUTES_IN_SPEC);
    for (uint32_t i = 0; i < num_column_ids; i++) {
      writer.Uint(spec.column_ids[i]);
    }
    writer.EndArray();
    writer.EndObject();
  }
  writer.EndArray();
  writer.EndObject();

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("leaderboards/enumerate"),
           reinterpret_cast<const uint8_t*>(buffer.GetString()));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("LeaderboardsEnumerate error message: {}", response->Message());
    return std::make_unique<LeaderboardObjectJSON>();
  }

  return response->Deserialize<LeaderboardObjectJSON>();
}

bool XLiveAPI::LeaderboardReset(uint32_t view_id) {
  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);

  writer.StartObject();
  writer.String("titleId");
  writer.String(fmt::format("{:08x}", kernel_state()->title_id()));
  writer.String("id");
  writer.Uint(view_id);
  writer.EndObject();

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("leaderboards/reset"),
           reinterpret_cast<const uint8_t*>(buffer.GetString()));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("LeaderboardReset error message: {}", response->Message());
    return false;
  }

  return true;
}

void XLiveAPI::DeleteSession(uint64_t sessionId) {
  // Identify ourselves ONLY to a hub that advertises "hostXuidDelete", so it
  // can authorise the delete against the session host's XUID. Keying that on
  // the client IP (what every other hub does) lets two players behind one
  // public IP - or two instances on one machine - wipe each other's sessions.
  // Against a hub without the capability we send no xuid and it keeps using
  // the IP check, exactly as before.
  std::string endpoint = BuildEndpoint(fmt::format(
      "title/{:08X}/sessions/{:016x}", kernel_state()->title_id(), sessionId));

  if (server_supports_host_xuid_delete && local_online_xuid) {
    endpoint += fmt::format("?xuid={:016X}", local_online_xuid);
  }

  std::unique_ptr<HTTPResponseObjectJSON> response = Delete(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("Failed to delete session {:08X}", sessionId);
    XELOGE("DeleteSession error message: {}", response->Message());
    // assert_always();
  }

  clearXnaddrCache();
  qos_payload_cache_.erase(sessionId);
}

void XLiveAPI::DeleteMySessions() {
  // Only THIS console's sessions, keyed on the unique online XUID — never IP or
  // MAC, which two Nexia instances on one machine share.
  const auto profile =
      kernel_state()->xam_state()->GetUserProfile(static_cast<uint32_t>(0));
  if (!profile) {
    return;
  }

  const uint64_t xuid = profile->GetOnlineXUID();
  const std::string endpoint =
      BuildEndpoint(fmt::format("DeleteSessions/xuid/{:016X}", xuid));

  std::unique_ptr<HTTPResponseObjectJSON> response = Delete(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("Failed to delete my sessions");
  }
}

void XLiveAPI::DeleteAllSessionsByMac() {
  const std::string endpoint = BuildEndpoint(
      fmt::format("DeleteSessions/{}", GetConsoleMacAddress().to_string()));

  // Since we usually delete on close, we don't want to block main thread on
  // close.
  if (!IsConnectedToServer()) {
    return;
  }

  std::unique_ptr<HTTPResponseObjectJSON> response = Delete(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("Failed to delete all sessions");
  }
}

void XLiveAPI::DeleteAllSessions() {
  const std::string endpoint = BuildEndpoint(fmt::format("DeleteSessions"));

  std::unique_ptr<HTTPResponseObjectJSON> response = Delete(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("Failed to delete all sessions");
  }
}

void XLiveAPI::XSessionCreate(uint64_t sessionId, XGI_SESSION_CREATE* data) {
  std::string endpoint = BuildEndpoint(
      fmt::format("title/{:08X}/sessions", kernel_state()->title_id()));

  std::string sessionId_str = fmt::format("{:016x}", sessionId);
  assert_true(sessionId_str.size() == 16);

  std::string mediaId_str = kernel_state()->emulator()->media_id();
  const auto executable = kernel_state()->GetExecutableModule();
  if (executable && executable->xex_module() &&
      executable->xex_module()->opt_execution_info()) {
    mediaId_str = fmt::format(
        "{:08X}",
        executable->xex_module()->opt_execution_info()->media_id.get());
  }
  if (mediaId_str.empty()) {
    mediaId_str = "00000000";
  }

  xe::be<uint64_t> xuid = 0;

  if (kernel_state()->xam_state()->IsUserSignedIn(data->user_index)) {
    const auto& profile =
        kernel_state()->xam_state()->GetUserProfile(data->user_index);

    xuid = profile->GetOnlineXUID();
  }

  const std::string xuid_str = fmt::format("{:016X}", xuid.get());

  // Technically we could just send the matchmaking query instead of complete
  // XLast source.
  std::optional<std::string> xlast_source_base64;

  const auto* game_info = kernel_state()->emulator()->game_info_database();
  if (game_info && game_info->IsValid()) {
    const auto xlast = game_info->GetXLast();

    if (xlast) {
      xlast_source_base64 = xlast->SerializeSourceToBase64();
    }
  }

  SessionObjectJSON session;

  session.SessionID(sessionId_str);
  session.XUID(xuid_str);
  session.Title(kernel_state()->emulator()->presence_title_name());
  session.MediaID(mediaId_str);
  session.Version(kernel_state()->emulator()->title_version());
  session.Flags(data->flags);
  session.PublicSlotsCount(data->num_slots_public);
  session.PrivateSlotsCount(data->num_slots_private);
  session.UserIndex(data->user_index);
  session.HostAddress(OnlineIP_str());
  session.MacAddress(GetConsoleMacAddress().to_string());
  session.Port(GetPlayerPort());

  if (xlast_source_base64.has_value()) {
    session.XLast(xlast_source_base64.value());
  }

  {
    const std::vector<uint8_t> icon =
        kernel_state()->emulator()->xna_game_icon();
    if (!icon.empty()) {
      std::vector<char> encoded(AV_BASE64_SIZE(icon.size()));
      if (av_base64_encode(encoded.data(), static_cast<int>(encoded.size()),
                           icon.data(), static_cast<int>(icon.size()))) {
        session.Icon(std::string("data:image/png;base64,") + encoded.data());
      }
    }
  }

  std::string session_output;
  bool valid = session.Serialize(session_output);
  assert_true(valid);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, (uint8_t*)session_output.c_str());

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("XSessionCreate error message: {}", response->Message());
    assert_always();

    return;
  }

  XELOGI("XSessionCreate POST Success");
}

// 4D5308AB doesn't contain XPROPERTY_GAMER_HOSTNAME in XMAT but nevertheless is
// required to discover sessions.
// Include XPROPERTY_GAMER_PUID anyway, it's useful information to have on the
// backend.
const std::set<uint32_t> default_system_matchmaking_properties = {
    XPROPERTY_GAMER_PUID, XPROPERTY_GAMER_HOSTNAME};

bool XLiveAPI::SessionPropertiesSet(uint64_t session_id, uint64_t xuid,
                                    bool* removed_from_hub) {
  std::string endpoint =
      BuildEndpoint(fmt::format("title/{:08X}/sessions/{:016x}/properties",
                                kernel_state()->title_id(), session_id));

  std::unique_ptr<PropertiesObjectJSON> properties_json =
      std::make_unique<PropertiesObjectJSON>();

  const auto user_profile = kernel_state()->xam_state()->GetUserProfile(xuid);

  const auto propertie_ids =
      kernel_state()->xam_state()->user_tracker()->GetUserPropertyIds(
          user_profile->xuid());

  std::vector<xam::Property> properties = {};

  // XMAT Filtering:
  // We do not filter returned properties via XSessionSearch procedure index
  // which is defined in XLAST. In the meantime we can filter by XMAT instead.
  //
  // This prevents 4D5307D5 trying to set property XPROPERTY_GAMER_MU and
  // XPROPERTY_GAMER_SIGMA without data_address in XGIUserSetPropertyEx when
  // joining a session via custom search.
  //
  // 4E4D07DC will sometimes fail to find friends sessions, filtering
  // properties by XMAT fixes session discovery inconsistency.
  //
  // 545107D4 doesn't contain many system matchmaking properties in SPA.
  for (const auto& property_attribute : propertie_ids) {
    const auto property =
        kernel_state()->emulator()->game_info_database()->GetProperty(
            property_attribute.value);

    // 545107D4
    if (!property.has_value()) {
      XELOGI("{}: Property {:08X} not found in SPA!", __func__,
             property_attribute.value);
    }

    if ((property.has_value() && property->is_matchmaking) ||
        default_system_matchmaking_properties.contains(
            property_attribute.value)) {
      const xam::Property* property =
          kernel_state()->xam_state()->user_tracker()->GetProperty(
              user_profile->xuid(), property_attribute.value);

      if (property) {
        properties.push_back(*property);
      } else {
        XELOGI("{}: Property {:08X} is unset!", __func__,
               property_attribute.value);
      }
    } else {
      std::string description;

      if (property.has_value()) {
        description =
            string_util::remove_eol(string_util::trim(property->description));
      }

      if (description.empty()) {
        XELOGI("{}: Skipping non-matchmaking property: {:08X}", __func__,
               property_attribute.value);
      } else {
        XELOGI("{}: Skipping non-matchmaking property: {} - {:08X}", __func__,
               description, property_attribute.value);
      }
    }
  }

  const auto contexts_ids =
      kernel_state()->xam_state()->user_tracker()->GetUserContextIds(
          user_profile->xuid());

  // XMAT Filtering:
  // We do not filter returned contexts via XSessionSearch procedure index which
  // is defined in XLAST. In the mean time we can filter by XMAT instead.
  for (const auto& context_attribute : contexts_ids) {
    const auto context_property =
        kernel_state()->emulator()->game_info_database()->GetContext(
            context_attribute.value);

    if (context_property.has_value()) {
      if (context_property->is_matchmaking) {
        const xam::Property* property =
            kernel_state()->xam_state()->user_tracker()->GetProperty(
                user_profile->xuid(), context_attribute.value);

        if (property) {
          properties.push_back(*property);
        } else {
          XELOGI("{}: Context {:08X} is unset!", __func__,
                 context_attribute.value);
        }
      } else {
        const std::string description = string_util::remove_eol(
            string_util::trim(context_property->description));

        if (description.empty()) {
          XELOGI("{}: Skipping non-matchmaking context: {:08X}", __func__,
                 context_attribute.value);
        } else {
          XELOGI("{}: Skipping non-matchmaking context: {} {:08X}", __func__,
                 description, context_attribute.value);
        }
      }
    } else {
      XELOGI("{}: Context {:08X} not found in SPA!", __func__,
             context_attribute.value);
    }
  }

  properties_json->Properties(properties);

  std::string properties_seralized;
  bool valid = properties_json->Serialize(properties_seralized);
  assert_true(valid);

  auto const post_data =
      reinterpret_cast<const uint8_t*>(properties_seralized.c_str());

  std::unique_ptr<HTTPResponseObjectJSON> response = Post(endpoint, post_data);

  if (removed_from_hub &&
      response->StatusCode() == HTTP_STATUS_CODE::HTTP_NOT_FOUND) {
    *removed_from_hub = true;
    XELOGI("Session {:016X} is no longer on the hub", session_id);
    return false;
  }

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("SessionPropertiesAdd error message: {}", response->Message());
    assert_always();
    return false;
  }

  return true;
}

const std::vector<xam::Property> XLiveAPI::SessionPropertiesGet(
    uint64_t session_id) {
  std::string endpoint =
      BuildEndpoint(fmt::format("title/{:08X}/sessions/{:016x}/properties",
                                kernel_state()->title_id(), session_id));

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("SessionPropertiesGet error message: {}", response->Message());
    assert_always();

    return {};
  }

  const auto properties = response->Deserialize<PropertiesObjectJSON>();

  return properties->Properties();
}

SessionObjectJSON XLiveAPI::XSessionGet(uint64_t sessionId, uint32_t title_id) {
  std::string endpoint = BuildEndpoint(
      fmt::format("title/{:08X}/sessions/{:016x}",
                  title_id ? title_id : kernel_state()->title_id(), sessionId));

  std::unique_ptr<SessionObjectJSON> session =
      std::make_unique<SessionObjectJSON>();

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("XSessionGet error message: {}", response->Message());
    assert_always();

    return *session;
  }

  session = response->Deserialize<SessionObjectJSON>();

  return *session;
}

std::vector<X_TITLE_SERVER> XLiveAPI::GetServers() {
  std::string endpoint = BuildEndpoint(
      fmt::format("title/{:08X}/servers", kernel_state()->title_id()));

  if (!kernel_state()->xam_state()->user_tracker()->LoggedInToLive()) {
    return {};
  }

  if (xlsp_servers_cached_) {
    return xlsp_servers_;
  }

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("GetServers error message: {}", response->Message());
    assert_always();

    return xlsp_servers_;
  }

  xlsp_servers_cached_ = true;

  Document doc;
  doc.Parse(response->RawResponse().response);

  // Every accessor below is type checked. rapidjson's GetString/GetInt are
  // guarded only by RAPIDJSON_ASSERT, which is compiled out in release, so a
  // field of the wrong type hands back a garbage pointer instead of failing.
  if (doc.HasParseError() || !doc.IsArray()) {
    XELOGE("GetServers: malformed server list for title {:08X}",
           kernel_state()->title_id());
    return xlsp_servers_;
  }

  for (const auto& server_data : doc.GetArray()) {
    if (!server_data.IsObject()) {
      XELOGE("GetServers: skipping non-object server entry");
      continue;
    }

    X_TITLE_SERVER server{};

    // A server without a usable address cannot be reached, so it is dropped
    // rather than published to the title as an entry pointing at 0.0.0.0.
    const auto address = server_data.FindMember("address");
    if (address == server_data.MemberEnd() || !address->value.IsString()) {
      XELOGE("GetServers: skipping server entry with no usable address");
      continue;
    }

    server.server_address = ip_to_in_addr(address->value.GetString());

    const auto flags = server_data.FindMember("flags");
    if (flags != server_data.MemberEnd() && flags->value.IsInt()) {
      server.flags = flags->value.GetInt();
    }

    const auto description = server_data.FindMember("description");
    if (description != server_data.MemberEnd() &&
        description->value.IsString()) {
      xe::string_util::copy_truncating(server.server_description,
                                       description->value.GetString(),
                                       sizeof(server.server_description));
    }

    xlsp_servers_.push_back(server);
  }

  return xlsp_servers_;
}

bool XLiveAPI::IsTitleServerAddress(uint32_t address) const {
  for (const auto& server : xlsp_servers_) {
    if (server.server_address.s_addr == address) {
      return true;
    }
  }
  return false;
}

std::unique_ptr<ServicesObjectJSON> XLiveAPI::GetServices() {
  std::string endpoint = BuildEndpoint(
      fmt::format("title/{:08X}/services", kernel_state()->title_id()));

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  std::unique_ptr<ServicesObjectJSON> services =
      std::make_unique<ServicesObjectJSON>();

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("GetServices error message: {}", response->Message());
    assert_always();

    return services;
  }

  services = response->Deserialize<ServicesObjectJSON>();

  return services;
}

bool XLiveAPI::Heartbeat() const {
  CURL* curl = curl_easy_init();

  if (!curl) {
    return false;
  }

  std::string endpoint = GetApiAddress();
  bool accessible = false;

  curl_easy_setopt(curl, CURLOPT_URL, endpoint.c_str());
  curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);

  CURLcode result = curl_easy_perform(curl);

  if (result == CURLE_OK) {
    long response_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);

    if (response_code >= HTTP_STATUS_CODE::HTTP_OK &&
        response_code < HTTP_STATUS_CODE::HTTP_BAD_REQUEST) {
      accessible = true;
    }
  }

  curl_easy_cleanup(curl);

  return accessible;
}

void XLiveAPI::SessionJoinRemote(uint64_t sessionId,
                                 std::unordered_map<uint64_t, bool> members) {
  std::string endpoint =
      BuildEndpoint(fmt::format("title/{:08X}/sessions/{:016x}/join",
                                kernel_state()->title_id(), sessionId));

  Document doc;
  doc.SetObject();

  Value xuidsJsonArray = Value(kArrayType);
  Value privateSlotsJsonArray = Value(kArrayType);

  for (const auto& [xuid, is_private] : members) {
    const std::string xuid_str = string_util::to_hex_string(xuid);

    Value xuid_value = Value(xuid_str.c_str(), 16, doc.GetAllocator());

    Value is_private_value = Value(is_private);

    xuidsJsonArray.PushBack(xuid_value.Move(), doc.GetAllocator());
    privateSlotsJsonArray.PushBack(is_private_value.Move(), doc.GetAllocator());
  }

  doc.AddMember("xuids", xuidsJsonArray, doc.GetAllocator());
  doc.AddMember("privateSlots", privateSlotsJsonArray, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, (uint8_t*)buffer.GetString());

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("SessionJoinRemote error message: {}", response->Message());
    assert_always();
  }
}

void XLiveAPI::SessionLeaveRemote(uint64_t sessionId,
                                  const std::vector<xe::be<uint64_t>> xuids) {
  std::string endpoint =
      BuildEndpoint(fmt::format("title/{:08X}/sessions/{:016x}/leave",
                                kernel_state()->title_id(), sessionId));

  Document doc;
  doc.SetObject();

  Value xuidsJsonArray(kArrayType);

  for (const auto& xuid : xuids) {
    const std::string xuid_str = string_util::to_hex_string(xuid);

    Value xuid_value = Value(xuid_str.c_str(), 16, doc.GetAllocator());

    xuidsJsonArray.PushBack(xuid_value.Move(), doc.GetAllocator());
  }

  doc.AddMember("xuids", xuidsJsonArray, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  PrettyWriter<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, (uint8_t*)buffer.GetString());

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("SessionLeaveRemote error message: {}", response->Message());
    assert_always();
  }
}

void XLiveAPI::SessionPreJoin(uint64_t sessionId,
                              const std::set<uint64_t>& xuids) {
  std::string endpoint =
      BuildEndpoint(fmt::format("title/{:08X}/sessions/{:016X}/prejoin",
                                kernel_state()->title_id(), sessionId));

  Document doc;
  doc.SetObject();

  Value xuids_array(kArrayType);

  for (const auto& xuid : xuids) {
    const std::string xuid_str = xe::string_util::to_hex_string(xuid);

    Value xuid_value = Value(xuid_str.c_str(), 16, doc.GetAllocator());
    xuids_array.PushBack(xuid_value.Move(), doc.GetAllocator());
  }

  doc.AddMember("xuids", xuids_array, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  Writer<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, reinterpret_cast<const uint8_t*>(buffer.GetString()));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("SessionPreJoin error message: {}", response->Message());
    assert_always();
  }
}

bool XLiveAPI::InviteSend(uint64_t inviter_xuid,
                          const std::set<uint64_t>& invitees,
                          uint64_t session_id) {
  if (invitees.empty() || !session_id) {
    return false;
  }

  const std::string endpoint = BuildEndpoint(
      fmt::format("players/{:016X}/invites", inviter_xuid));

  Document doc;
  doc.SetObject();

  Value invitees_array(kArrayType);

  for (const auto& xuid : invitees) {
    const std::string xuid_str = xe::string_util::to_hex_string(xuid);

    Value xuid_value = Value(xuid_str.c_str(), 16, doc.GetAllocator());
    invitees_array.PushBack(xuid_value.Move(), doc.GetAllocator());
  }

  doc.AddMember("invitees", invitees_array, doc.GetAllocator());

  const std::string title_id_str =
      fmt::format("{:08X}", kernel_state()->title_id());
  Value title_id_value(title_id_str.c_str(),
                       static_cast<rapidjson::SizeType>(title_id_str.size()),
                       doc.GetAllocator());
  doc.AddMember("titleId", title_id_value, doc.GetAllocator());

  const std::string session_id_str = fmt::format("{:016X}", session_id);
  Value session_id_value(
      session_id_str.c_str(),
      static_cast<rapidjson::SizeType>(session_id_str.size()),
      doc.GetAllocator());
  doc.AddMember("sessionId", session_id_value, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  Writer<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, reinterpret_cast<const uint8_t*>(buffer.GetString()));

  // The hub answers 201 on create; some proxies normalise an empty body to
  // 200, so accept both rather than failing an invite that was really stored.
  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED &&
      response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("InviteSend error message: {}", response->Message());
    return false;
  }

  return true;
}

std::vector<XLiveAPI::InviteRecord> XLiveAPI::InviteDrain(
    uint64_t invitee_xuid) {
  std::vector<InviteRecord> invites;

  if (!invitee_xuid) {
    return invites;
  }

  const std::string endpoint =
      BuildEndpoint(fmt::format("players/{:016X}/invites", invitee_xuid));

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    // No invites is the common case and must stay silent - this runs on the
    // presence poll.
    return invites;
  }

  // An empty mailbox is the normal case and can come back as a zero-length
  // body; parsing that would just be a parse error every poll.
  if (!response->RawResponse().response || !response->RawResponse().size) {
    return invites;
  }

  Document doc;
  doc.Parse(response->RawResponse().response);

  if (doc.HasParseError() || !doc.IsArray()) {
    return invites;
  }

  for (const auto& entry : doc.GetArray()) {
    if (!entry.IsObject()) {
      continue;
    }

    InviteRecord invite = {};

    if (entry.HasMember("inviter") && entry["inviter"].IsString()) {
      invite.inviter_xuid =
          xe::string_util::from_string<uint64_t>(entry["inviter"].GetString(),
                                                 true);
    }

    if (entry.HasMember("sessionId") && entry["sessionId"].IsString()) {
      invite.session_id = xe::string_util::from_string<uint64_t>(
          entry["sessionId"].GetString(), true);
    }

    if (entry.HasMember("titleId") && entry["titleId"].IsString()) {
      invite.title_id = xe::string_util::from_string<uint32_t>(
          entry["titleId"].GetString(), true);
    }

    const auto text = [&entry](const char* name) {
      return entry.HasMember(name) && entry[name].IsString()
                 ? std::string(entry[name].GetString())
                 : std::string();
    };
    invite.gamertag = text("gamertag");
    invite.title_name = text("titleName");
    invite.title_update = text("titleUpdate");
    invite.title_update_hash = text("titleUpdateHash");

    if (invite.inviter_xuid && invite.session_id) {
      invites.push_back(invite);
    }
  }

  return invites;
}

std::unique_ptr<FriendsPresenceObjectJSON> XLiveAPI::GetFriendsPresence(
    const std::set<uint64_t>& xuids) {
  const std::string endpoint = BuildEndpoint("players/presence");

  std::unique_ptr<FriendsPresenceObjectJSON> friends =
      std::make_unique<FriendsPresenceObjectJSON>();

  if (xuids.empty()) {
    return friends;
  }

  friends->XUIDs(xuids);

  std::string xuids_list;
  bool valid = friends->Serialize(xuids_list);
  assert_true(valid);

  const uint8_t* xuids_data =
      reinterpret_cast<const uint8_t*>(xuids_list.c_str());

  std::unique_ptr<HTTPResponseObjectJSON> response = Post(endpoint, xuids_data);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("FriendsPresence error message: {}", response->Message());
    assert_always();

    return friends;
  }

  friends = response->Deserialize<FriendsPresenceObjectJSON>();

  return friends;
}

X_STORAGE_BUILD_SERVER_PATH_RESULT XLiveAPI::XStorageBuildServerPath(
    std::string server_path) {
  std::string endpoint = server_path;

  X_STORAGE_BUILD_SERVER_PATH_RESULT result =
      X_STORAGE_BUILD_SERVER_PATH_RESULT::Invalid;

  std::unique_ptr<HTTPResponseObjectJSON> response = Post(endpoint, nullptr);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("{}: {}", __func__, response->Message());
    return result;
  }

  if (response->RawResponse().response) {
    result = static_cast<X_STORAGE_BUILD_SERVER_PATH_RESULT>(
        xe::string_util::from_string<int32_t>(response->RawResponse().response,
                                              false));
  }

  switch (result) {
    case kernel::Created:
      XELOGI("{}: Created Path: {}", __func__, server_path);
      break;
    case kernel::Found:
      XELOGI("{}: Found Path: {}", __func__, server_path);
      break;
    case kernel::Invalid:
    default:
      XELOGW("{}: Failed to create path: {}", __func__, server_path);
      break;
  }

  return result;
}

bool XLiveAPI::XStorageDelete(std::string server_path) {
  std::string endpoint = server_path;

  std::unique_ptr<HTTPResponseObjectJSON> response = Delete(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("XStorageDelete: {}", response->Message());
    assert_always();

    return false;
  }

  return true;
}

std::vector<uint8_t> XLiveAPI::XStorageDownload(std::string server_path) {
  std::string endpoint = server_path;

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  std::vector<uint8_t> buffer = {};

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK &&
      response->StatusCode() != HTTP_STATUS_CODE::HTTP_NO_CONTENT) {
    XELOGE("XStorageDownload: {}", response->Message());
    assert_always();

    return buffer;
  }

  if (response->RawResponse().response) {
    const uint32_t size = static_cast<uint32_t>(response->RawResponse().size);
    const uint8_t* downloaded_data =
        reinterpret_cast<const uint8_t*>(response->RawResponse().response);

    buffer = std::vector<uint8_t>(downloaded_data, downloaded_data + size);
  }

  return buffer;
}

X_STORAGE_UPLOAD_RESULT XLiveAPI::XStorageUpload(std::string server_path,
                                                 std::span<uint8_t> buffer) {
  std::string endpoint = server_path;

  X_STORAGE_UPLOAD_RESULT result = X_STORAGE_UPLOAD_RESULT::UPLOAD_ERROR;

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, buffer.data(), buffer.size());

  if (response->StatusCode() == HTTP_STATUS_CODE::HTTP_PAYLOAD_TOO_LARGE) {
    return X_STORAGE_UPLOAD_RESULT::PAYLOAD_TOO_LARGE;
  }

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("XStorageUpload: {}", response->Message());
    assert_always();

    return result;
  }

  if (response->RawResponse().response) {
    result = static_cast<X_STORAGE_UPLOAD_RESULT>(
        xe::string_util::from_string<int32_t>(response->RawResponse().response,
                                              false));
  }

  return result;
}

std::pair<std::unique_ptr<XStorageFilesInfoObjectJSON>, bool>
XLiveAPI::XStorageEnumerate(std::string server_path, uint32_t max_items) {
  CURL* curl = curl_easy_init();

  if (!curl) {
    return {};
  }

  char* encoded_url = curl_easy_escape(curl, server_path.c_str(),
                                       static_cast<int>(server_path.size()));

  if (!encoded_url) {
    curl_easy_cleanup(curl);
    return {};
  }

  std::string endpoint =
      BuildEndpoint(fmt::format("xstorage/enumerate/{}", encoded_url));

  curl_free(encoded_url);
  curl_easy_cleanup(curl);

  std::pair<std::unique_ptr<XStorageFilesInfoObjectJSON>, bool>
      enumeration_result = {};

  std::unique_ptr<XStorageFilesInfoObjectJSON> enumerate_xstorage =
      std::make_unique<XStorageFilesInfoObjectJSON>();

  enumerate_xstorage->MaxItems(max_items);

  std::string enumerate_limit;
  bool valid = enumerate_xstorage->Serialize(enumerate_limit);
  assert_true(valid);

  const uint8_t* enumerate_limit_data_ptr =
      reinterpret_cast<const uint8_t*>(enumerate_limit.c_str());

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, enumerate_limit_data_ptr);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("XStorageEnumerate: {}", response->Message());

    assert_always();

    enumeration_result.first = std::move(enumerate_xstorage);
    enumeration_result.second = false;

    return enumeration_result;
  }

  enumerate_xstorage = response->Deserialize<XStorageFilesInfoObjectJSON>();

  enumeration_result.first = std::move(enumerate_xstorage);
  enumeration_result.second = true;

  return enumeration_result;
}

std::unique_ptr<FindUsersObjectJSON> XLiveAPI::GetFindUsers(
    const std::vector<FIND_USER_INFO>& find_users_info) {
  const std::string endpoint = BuildEndpoint("players/findusers");

  std::unique_ptr<FindUsersObjectJSON> find_users =
      std::make_unique<FindUsersObjectJSON>();

  find_users->SetFindUsers(find_users_info);

  std::string find_users_serialized;
  bool valid = find_users->Serialize(find_users_serialized);
  assert_true(valid);

  const uint8_t* find_users_data =
      reinterpret_cast<const uint8_t*>(find_users_serialized.c_str());

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, find_users_data);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("GetFindUsers error message: {}", response->Message());
    assert_always();

    return find_users;
  }

  find_users = response->Deserialize<FindUsersObjectJSON>();

  return find_users;
}

PresenceObjectJSON XLiveAPI::BuildRichPresenceRequest(
    std::set<uint64_t> xuids) {
  PresenceObjectJSON presence = {};

  for (const auto& xuid : xuids) {
    const auto user_profile =
        kernel_state()->xam_state()->GetUserProfileAny(xuid);

    if (!user_profile) {
      continue;
    }

    if (!user_profile->IsLiveEnabled()) {
      continue;
    }

    FriendPresenceObjectJSON profile_presence = {};

    profile_presence.XUID(user_profile->GetOnlineXUID());
    profile_presence.RichPresence(user_profile->GetPresenceString());

    // What is running, so friends see "Playing <game>", and which title
    // update it has active (its library entry's name: "TU-23" from the
    // downloader, or whatever the user named it; nothing for no update).
    if (const uint32_t title_id = kernel_state()->title_id()) {
      profile_presence.TitleID(fmt::format("{:08X}", title_id));
      profile_presence.TitleName(
          kernel_state()->emulator()->presence_title_name());
      if (auto* updates = kernel_state()->emulator()->title_update_manager()) {
        const std::string active = updates->GetActive(title_id);
        const bool selected =
            !active.empty() && active != util::kNoTitleUpdateId;
        if (selected && !kernel_state()->title_update_applied()) {
          profile_presence.TitleUpdate(
              kernel_state()->emulator()->title_version());
        } else if (selected) {
          std::string label = active;
          std::string hash;
          for (const auto& entry : updates->List(title_id)) {
            if (entry.id == active) {
              // The .xexp's version, not the library name: the name is
              // editable and differs per machine ("Title Update 4" here,
              // "TU4" there), so Join Game never matched on it.
              label = !entry.version.empty() ? entry.version : entry.name;
              hash = entry.hash;
              break;
            }
          }
          profile_presence.TitleUpdate(label);
          profile_presence.TitleUpdateHash(hash);
        }
      }
    }

    presence.AddPresence(profile_presence);
  }

  return presence;
}

void XLiveAPI::SetPresence(std::set<uint64_t> xuids) {
  const std::string endpoint = BuildEndpoint("players/setpresence");

  std::string player_presence;
  bool valid = BuildRichPresenceRequest(xuids).Serialize(player_presence);
  assert_true(valid);

  const uint8_t* player_presence_data =
      reinterpret_cast<const uint8_t*>(player_presence.c_str());

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, player_presence_data);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("SetPresence error message: {}", response->Message());
    assert_always();
  }
}

bool XLiveAPI::SetUsersSettings(user_settingids_map settings) {
  const std::string endpoint = BuildEndpoint("players/setsettings");

  user_settings_map users_settings = {};

  for (const auto& [xuid, titles] : settings) {
    for (const auto& [title_id, settings] : titles) {
      for (const auto& setting_id : settings) {
        const auto user_profile =
            kernel_state()->xam_state()->GetUserProfileAny(xuid);

        if (const auto setting =
                kernel_state()->xam_state()->user_tracker()->GetSetting(
                    user_profile, title_id,
                    static_cast<uint32_t>(setting_id))) {
          if (setting.has_value()) {
            users_settings[xuid][title_id].push_back(setting.value());
          }
        }
      }
    }
  }

  SetUserSettingsObjectJSON user_settingsObj = {};
  user_settingsObj.Settings(users_settings);

  std::string user_settings_json;
  bool valid = user_settingsObj.Serialize(user_settings_json);
  assert_true(valid);

  const uint8_t* user_settings_data =
      reinterpret_cast<const uint8_t*>(user_settings_json.c_str());

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, user_settings_data);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("{} error message: {}", __func__, response->Message());
    assert_always();

    return false;
  }

  return true;
}

user_settings_map XLiveAPI::GetUsersSettings(user_settingids_map settings) {
  const std::string endpoint = BuildEndpoint("players/getsettings");

  GetUserSettingsObjectJSON user_settingsObj = {};
  user_settingsObj.SettingIds(settings);

  std::string user_settings_json;
  bool valid = user_settingsObj.Serialize(user_settings_json);
  assert_true(valid);

  const uint8_t* user_settings_data =
      reinterpret_cast<const uint8_t*>(user_settings_json.c_str());

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(endpoint, user_settings_data);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED) {
    XELOGE("{} error message: {}", __func__, response->Message());
    // assert_always();

    return {};
  }

  auto result = response->Deserialize<GetUserSettingsObjectJSON>();

  return result->Settings();
}

std::optional<PartyStatus> XLiveAPI::PartyRequest(const std::string& route) {
  PartyStatus status;
  status.outcome = "signedout";

  KernelState* state = kernel_state();
  if (!state || !state->xam_state()) {
    return std::nullopt;
  }
  const auto profile = state->xam_state()->GetUserProfile(uint32_t(0));
  status.self = profile ? profile->GetOnlineXUID() : 0;

  const std::string token = hub_session_token();
  if (!status.self || token.size() < 16 ||
      string_util::from_string<uint64_t>(token.substr(0, 16), true) !=
          status.self) {
    return status;
  }

  CURL* curl_handle = curl_easy_init();
  if (!curl_handle) {
    return std::nullopt;
  }

  response_data chunk = {};
  const std::string endpoint = BuildEndpoint("party/" + route);
  curl_slist* headers = nullptr;
  headers = curl_slist_append(headers, "Accept: application/json");
  headers = curl_slist_append(headers, ("X-Nexia-Session: " + token).c_str());

  curl_easy_setopt(curl_handle, CURLOPT_URL, endpoint.c_str());
  curl_easy_setopt(curl_handle, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl_handle, CURLOPT_USERAGENT, NexiaUserAgent());
  curl_easy_setopt(curl_handle, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl_handle, CURLOPT_CONNECTTIMEOUT, 3L);
  curl_easy_setopt(curl_handle, CURLOPT_TIMEOUT, 5L);
  curl_easy_setopt(curl_handle, CURLOPT_WRITEFUNCTION, callback);
  curl_easy_setopt(curl_handle, CURLOPT_WRITEDATA,
                   reinterpret_cast<void*>(&chunk));

  const CURLcode result = curl_easy_perform(curl_handle);
  curl_easy_getinfo(curl_handle, CURLINFO_RESPONSE_CODE, &chunk.http_code);
  curl_easy_cleanup(curl_handle);
  curl_slist_free_all(headers);

  const std::string body =
      chunk.response ? std::string(chunk.response, chunk.size) : std::string();
  free(chunk.response);

  if (result != CURLE_OK || chunk.http_code != HTTP_STATUS_CODE::HTTP_OK) {
    return std::nullopt;
  }

  Document doc;
  doc.Parse(body.c_str());
  if (doc.HasParseError() || !doc.IsObject()) {
    return std::nullopt;
  }

  const auto text = [](const Value& object, const char* name) {
    const auto it = object.FindMember(name);
    return it != object.MemberEnd() && it->value.IsString()
               ? std::string(it->value.GetString())
               : std::string();
  };

  const auto number = [](const Value& object, const char* name) {
    const auto it = object.FindMember(name);
    return it != object.MemberEnd() && it->value.IsUint() ? it->value.GetUint()
                                                          : 0u;
  };
  const auto flag = [](const Value& object, const char* name) {
    const auto it = object.FindMember(name);
    return it != object.MemberEnd() && it->value.IsBool() &&
           it->value.GetBool();
  };
  const auto read_party = [&](const Value& object, PartyInfo* info) {
    info->id = text(object, "id");
    info->name = text(object, "name");
    info->owner =
        string_util::from_string<uint64_t>(text(object, "owner"), true);
    info->max = std::max(number(object, "max"), 1u);
    info->invite_only = flag(object, "inviteOnly");
    info->invited = flag(object, "invited");
    const auto members = object.FindMember("members");
    if (members == object.MemberEnd() || !members->value.IsArray()) {
      return;
    }
    for (const auto& entry : members->value.GetArray()) {
      if (!entry.IsObject()) {
        continue;
      }
      PartyMember member;
      member.xuid =
          string_util::from_string<uint64_t>(text(entry, "xuid"), true);
      member.gamertag = text(entry, "gamertag");
      member.game = text(entry, "game");
      member.title_id = number(entry, "titleId");
      if (member.xuid) {
        info->members.push_back(std::move(member));
      }
    }
  };

  status.outcome = text(doc, "outcome");
  status.signed_in = status.outcome != "signedout";
  status.notice = text(doc, "notice");

  const auto party = doc.FindMember("party");
  if (party != doc.MemberEnd() && party->value.IsObject()) {
    read_party(party->value, &status);
  }
  const auto parties = doc.FindMember("parties");
  if (parties != doc.MemberEnd() && parties->value.IsArray()) {
    for (const auto& entry : parties->value.GetArray()) {
      if (entry.IsObject()) {
        read_party(entry, &status.parties.emplace_back());
      }
    }
  }
  return status;
}

static std::string HashGamerpic(const std::vector<uint8_t>& png) {
  uint8_t digest[20] = {};
  sha1::SHA1 sha;
  sha.processBytes(png.data(), png.size());
  sha.finalize(digest);

  std::string hash;
  for (const uint8_t byte : digest) {
    hash += fmt::format("{:02x}", byte);
  }
  return hash;
}

bool XLiveAPI::RequestGamerpicHashes(const std::set<uint64_t>& xuids) {
  Document doc;
  doc.SetObject();

  Value xuid_array(kArrayType);
  for (const uint64_t xuid : xuids) {
    const std::string xuid_str = fmt::format("{:016X}", xuid);
    xuid_array.PushBack(Value(xuid_str.c_str(), doc.GetAllocator()).Move(),
                        doc.GetAllocator());
  }
  doc.AddMember("xuids", xuid_array, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  Writer<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/gamerpichashes"),
           reinterpret_cast<const uint8_t*>(buffer.GetString()));

  if ((response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED &&
       response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) ||
      !response->RawResponse().response) {
    return false;
  }

  Document result;
  result.Parse(response->RawResponse().response);

  if (!result.IsArray()) {
    return false;
  }

  std::map<uint64_t, std::string> hashes = {};
  for (const auto& entry : result.GetArray()) {
    if (!entry.IsObject() || !entry.HasMember("xuid") ||
        !entry["xuid"].IsString() || !entry.HasMember("hash") ||
        !entry["hash"].IsString()) {
      continue;
    }
    hashes[string_util::from_string<uint64_t>(
        entry["xuid"].GetString(), true)] = entry["hash"].GetString();
  }

  const auto now = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> lock(gamerpic_hashes_mutex_);
  for (const uint64_t xuid : xuids) {
    const auto it = hashes.find(xuid);
    gamerpic_hashes_[xuid] = {it != hashes.end() ? it->second : std::string(),
                              now};
  }
  return true;
}

std::string XLiveAPI::GetKnownGamerpicHash(uint64_t xuid) {
  std::lock_guard<std::mutex> lock(gamerpic_hashes_mutex_);
  const auto it = gamerpic_hashes_.find(xuid);
  return it != gamerpic_hashes_.end() ? it->second.hash : std::string();
}

std::map<uint64_t, std::vector<uint8_t>> XLiveAPI::GetHubGamerpics(
    const std::set<uint64_t>& xuids) {
  std::map<uint64_t, std::vector<uint8_t>> gamerpics = {};

  if (!IsConnectedToServer()) {
    return gamerpics;
  }

  constexpr auto kHashLifetime = std::chrono::seconds(60);

  std::set<uint64_t> unchecked = {};
  {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(gamerpic_hashes_mutex_);
    for (const uint64_t xuid : xuids) {
      const auto it = gamerpic_hashes_.find(xuid);
      if (xuid && (it == gamerpic_hashes_.end() ||
                   now - it->second.checked > kHashLifetime)) {
        unchecked.insert(xuid);
      }
    }
  }

  if (!unchecked.empty()) {
    RequestGamerpicHashes(unchecked);
  }

  auto* friends_db = kernel_state()->xam_state()->friends_db();
  const bool has_db = friends_db && friends_db->is_open();

  std::vector<uint64_t> mismatched = {};
  std::vector<std::string> urls = {};

  for (const uint64_t xuid : xuids) {
    const std::string hash = GetKnownGamerpicHash(xuid);
    if (hash.empty()) {
      continue;
    }

    if (has_db) {
      auto seen = friends_db->GetSeenPlayer(xuid);
      if (seen.has_value() && !seen->gamerpic.empty() &&
          HashGamerpic(seen->gamerpic) == hash) {
        gamerpics[xuid] = std::move(seen->gamerpic);
        continue;
      }
    }

    mismatched.push_back(xuid);
    urls.push_back(
        BuildEndpoint(fmt::format("players/gamerpic/{:016X}", xuid)));
  }

  if (mismatched.empty()) {
    return gamerpics;
  }

  const auto responses = GetMulti(urls, 5);
  if (responses.size() != mismatched.size()) {
    return gamerpics;
  }

  for (size_t i = 0; i < mismatched.size(); i++) {
    const auto& raw = responses[i].RawResponse();
    if (raw.http_code != HTTP_STATUS_CODE::HTTP_OK || !raw.response) {
      continue;
    }

    const uint64_t xuid = mismatched[i];
    const uint8_t* data = reinterpret_cast<const uint8_t*>(raw.response);
    std::vector<uint8_t> png(data, data + raw.size);

    if (HashGamerpic(png) != GetKnownGamerpicHash(xuid)) {
      XELOGW("Gamerpic for {:016X} does not match the hub's hash", xuid);
      continue;
    }

    if (has_db) {
      const auto seen = friends_db->GetSeenPlayer(xuid);
      friends_db->SetSeenPlayerGamerpic(
          xuid, seen.has_value() ? seen->gamerpic_key : std::string(), png,
          seen.has_value() ? seen->gamerpic_small : std::vector<uint8_t>());
    }

    gamerpics[xuid] = std::move(png);
  }

  return gamerpics;
}

bool XLiveAPI::UploadGamerpic(uint64_t online_xuid,
                              const std::vector<uint8_t>& png) {
  if (!online_xuid || png.empty() || !IsConnectedToServer()) {
    return false;
  }

  const std::string hash = HashGamerpic(png);
  if (RequestGamerpicHashes({online_xuid}) &&
      GetKnownGamerpicHash(online_xuid) == hash) {
    return true;
  }

  const int png_size = static_cast<int>(png.size());
  const int encoded_size = AV_BASE64_SIZE(png_size);
  std::vector<char> encoded(encoded_size);

  if (!av_base64_encode(encoded.data(), encoded_size, png.data(), png_size)) {
    return false;
  }

  Document doc;
  doc.SetObject();

  const std::string xuid_str = fmt::format("{:016X}", online_xuid);
  const std::string gamerpic(encoded.data());

  doc.AddMember("xuid", xuid_str, doc.GetAllocator());
  doc.AddMember("gamerpic", gamerpic, doc.GetAllocator());

  rapidjson::StringBuffer buffer;
  Writer<rapidjson::StringBuffer> writer(buffer);
  doc.Accept(writer);

  std::unique_ptr<HTTPResponseObjectJSON> response =
      Post(BuildEndpoint("players/gamerpic"),
           reinterpret_cast<const uint8_t*>(buffer.GetString()));

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_CREATED &&
      response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("UploadGamerpic error message: {}", response->Message());
    return false;
  }

  std::lock_guard<std::mutex> lock(gamerpic_hashes_mutex_);
  gamerpic_hashes_[online_xuid] = {hash, std::chrono::steady_clock::now()};

  return true;
}

std::vector<uint8_t> XLiveAPI::GetUserGamerpicTile(uint64_t xuid,
                                                   bool small_tile) {
  if (!small_tile) {
    auto hub_gamerpics = GetHubGamerpics({xuid});
    if (const auto it = hub_gamerpics.find(xuid); it != hub_gamerpics.end()) {
      return std::move(it->second);
    }
  }

  user_settingids_map settings_ids = {};

  settings_ids[xuid][xe::kernel::kDashboardID].push_back(
      xam::UserSettingId::XPROFILE_GAMERCARD_PICTURE_KEY);

  const auto settings = GetUsersSettings(settings_ids);

  uint32_t setting_id =
      static_cast<uint32_t>(xam::UserSettingId::XPROFILE_GAMERCARD_PICTURE_KEY);

  bool has_gamerpic_key = false;

  if (settings.contains(xuid)) {
    if (settings.at(xuid).contains(xe::kernel::kDashboardID)) {
      for (const auto& setting :
           settings.at(xuid).at(xe::kernel::kDashboardID)) {
        if (setting.get_setting_id() == setting_id) {
          has_gamerpic_key = true;
        }
      }
    }
  }

  if (!has_gamerpic_key) {
    return {};
  }

  xam::UserSetting gamerpic_setting =
      settings.at(xuid).at(xe::kernel::kDashboardID).front();

  std::string gamerpic_key_data =
      xe::to_utf8(std::get<std::u16string>(gamerpic_setting.get_host_data()));

  const xam::GamerPictureKey gamerpic_key =
      *reinterpret_cast<const xam::GamerPictureKey*>(gamerpic_key_data.c_str());

  std::vector<uint8_t> gamerpic = {};

  uint32_t tile_id = gamerpic_key.GetBigTileId();

  if (small_tile) {
    tile_id = gamerpic_key.GetSmallTileId();
  }

  gamerpic = DownloadGamerpicTile(gamerpic_key.GetTitleId(), tile_id);

  return gamerpic;
}

TitleGamerpicsObjectJSON XLiveAPI::GetTitleGamerpic(uint32_t title_id) {
  const std::string endpoint =
      fmt::format("https://xboxgamer.pics/api/title/{:08x}", title_id);

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("{} error message: {}", __func__, response->Message());
    // assert_always();

    return {};
  }

  return *response->Deserialize<TitleGamerpicsObjectJSON>();
}

std::set<uint32_t> XLiveAPI::GetSupportedGamerpicTitles() {
  const std::string endpoint = "https://xboxgamer.pics/api/idlist";

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("{} error message: {}", __func__, response->Message());
    // assert_always();

    return {};
  }

  std::set<uint32_t> supported_titles = {};

  Document document;
  document.Parse(response->RawResponse().response);

  if (document.IsArray()) {
    for (const auto& title_id_str : document.GetArray()) {
      if (title_id_str.IsString()) {
        uint32_t title_id =
            string_util::from_string<uint32_t>(title_id_str.GetString(), true);

        supported_titles.insert(title_id);
      }
    }
  }

  return supported_titles;
}

std::optional<PageGamerpicsObjectJSON> XLiveAPI::GetGamerpicPage(
    uint32_t page, uint32_t per_page, std::string type_query) {
  const std::string endpoint = fmt::format(
      "https://xboxgamer.pics/api/titles?page={}&per_page={}&type={}", page,
      per_page, type_query.c_str());

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("{} error message: {}", __func__, response->Message());
    assert_always();

    return std::nullopt;
  }

  return *response->Deserialize<PageGamerpicsObjectJSON>();
}

std::map<uint32_t, std::vector<uint8_t>> XLiveAPI::GetMultiGameInfo(
    std::unordered_map<uint32_t, std::string> images_data) {
  if (images_data.empty()) {
    return {};
  }

  std::vector<std::string> urls = {};

  for (const auto& [title_id, image] : images_data) {
    // The API used to give a file name and now gives the whole URL; prefixing
    // that doubled it, and every title image came back as a 404 page.
    if (image.starts_with("http://") || image.starts_with("https://")) {
      urls.push_back(image);
    } else {
      urls.push_back(fmt::format("https://assets.xboxgamer.pics/titles/{:x}/{}",
                                 title_id, image));
    }
  }

  std::vector<HTTPResponseObjectJSON> games_info = GetMulti(urls, 5);

  std::map<uint32_t, std::vector<uint8_t>> images = {};

  if (games_info.size() != images_data.size()) {
    assert_always();
    return images;
  }

  // Requires the responses to be in order
  for (uint32_t i = 0; const auto& [title_id, image] : images_data) {
    const auto& game_info = games_info[i];

    if (game_info.RawResponse().response) {
      const uint32_t size = static_cast<uint32_t>(game_info.RawResponse().size);
      const uint8_t* downloaded_data =
          reinterpret_cast<const uint8_t*>(game_info.RawResponse().response);

      images[title_id] =
          std::vector<uint8_t>(downloaded_data, downloaded_data + size);
    }

    i++;
  }

  return images;
}

std::map<uint32_t, std::vector<uint8_t>> XLiveAPI::GetMultiGamerpics(
    std::vector<std::string> cdn_parts) {
  if (cdn_parts.empty()) {
    return {};
  }

  std::vector<std::string> urls = {};

  for (const auto& cdn : cdn_parts) {
    urls.push_back(fmt::format("https://assets.xboxgamer.pics{}", cdn));
  }

  std::vector<HTTPResponseObjectJSON> gamerpics_data = GetMulti(urls, 5);

  std::map<std::uint32_t, std::vector<uint8_t>> gamerpics = {};

  if (gamerpics_data.size() != cdn_parts.size()) {
    assert_always();
    return gamerpics;
  }

  // Requires the responses to be in order
  for (uint32_t i = 0; const auto& cdn : cdn_parts) {
    const auto& gamerpic = gamerpics_data[i];

    if (gamerpic.RawResponse().response) {
      const uint32_t size = static_cast<uint32_t>(gamerpic.RawResponse().size);
      const uint8_t* downloaded_data =
          reinterpret_cast<const uint8_t*>(gamerpic.RawResponse().response);

      std::string gamerpic_id_str = std::filesystem::path(cdn).stem().string();

      uint32_t tile_id =
          string_util::from_string<uint32_t>(gamerpic_id_str, true);

      gamerpics[tile_id] =
          std::vector<uint8_t>(downloaded_data, downloaded_data + size);
    }

    i++;
  }

  return gamerpics;
}

std::vector<uint8_t> XLiveAPI::DownloadGamerpicTile(uint32_t title_id,
                                                    uint32_t tile_id) {
  const std::string gamerpic_url = fmt::format(
      "https://assets.xboxgamer.pics/titles/{:x}/{:x}.png", title_id, tile_id);

  std::vector<uint8_t> tile = XStorageDownload(gamerpic_url);

  return tile;
}

std::future<std::vector<uint8_t>> XLiveAPI::DownloadGamerpicTileAsync(
    uint32_t title_id, uint32_t tile_id) {
  auto gamerpic = std::async(std::launch::async, [this, title_id, tile_id]() {
    return DownloadGamerpicTile(title_id, tile_id);
  });

  return gamerpic;
}

std::map<uint64_t, std::vector<uint8_t>> XLiveAPI::GetMultiGamerpicsFromXUIDs(
    std::set<uint64_t> xuids, bool fsmall) {
  std::map<uint64_t, std::vector<uint8_t>> gamerpics = {};

  if (!fsmall) {
    gamerpics = GetHubGamerpics(xuids);
    for (const auto& [xuid, gamerpic] : gamerpics) {
      xuids.erase(xuid);
    }
  }

  if (xuids.empty()) {
    return gamerpics;
  }

  user_settingids_map remote_user_setting_ids = {};

  for (const auto& xuid : xuids) {
    remote_user_setting_ids[xuid][kDashboardID].push_back(
        xam::UserSettingId::XPROFILE_GAMERCARD_PICTURE_KEY);
  }

  const auto remote_user_settings = GetUsersSettings(remote_user_setting_ids);

  std::map<uint64_t, uint32_t> remote_users_tile = {};

  std::vector<std::string> cdn_parts = {};

  for (const auto& [xuid, title_ids] : remote_user_settings) {
    for (const auto& [title_id, settings] : title_ids) {
      for (const auto& setting : settings) {
        if (setting.get_setting_id() ==
            static_cast<uint32_t>(
                xam::UserSettingId::XPROFILE_GAMERCARD_PICTURE_KEY)) {
          const xam::GamerPictureKey gamerpic_key =
              *reinterpret_cast<const xam::GamerPictureKey*>(
                  xe::to_utf8(std::get<std::u16string>(setting.get_host_data()))
                      .c_str());

          const uint32_t tile_id = fsmall ? gamerpic_key.GetSmallTileId()
                                          : gamerpic_key.GetBigTileId();

          const std::string gamerpic_cdn = fmt::format(
              "/titles/{:x}/{:x}.png", gamerpic_key.GetTitleId(), tile_id);

          cdn_parts.push_back(gamerpic_cdn);

          remote_users_tile[xuid] = tile_id;
        }
      }
    }
  }

  const auto gamerpics_data = GetMultiGamerpics(cdn_parts);

  for (const auto& [xuid, tile_id] : remote_users_tile) {
    if (gamerpics_data.contains(tile_id)) {
      gamerpics[xuid] = gamerpics_data.at(tile_id);
    }
  }

  return gamerpics;
}

std::shared_future<gamerpics_pair> XLiveAPI::DownloadCompleteGamerpic(
    xam::GamerPictureKey gamerpic_key) {
  auto gamerpic = std::async(std::launch::async, [this, gamerpic_key]() {
    std::vector<std::string> cdn_parts = {};

    const std::string big_gamerpic_cdn =
        fmt::format("/titles/{:x}/{:x}.png", gamerpic_key.GetTitleId(),
                    gamerpic_key.GetBigTileId());
    const std::string small_gamerpic_cdn =
        fmt::format("/titles/{:x}/{:x}.png", gamerpic_key.GetTitleId(),
                    gamerpic_key.GetSmallTileId());

    cdn_parts.push_back(big_gamerpic_cdn);
    cdn_parts.push_back(small_gamerpic_cdn);

    const auto gamerpics_data = GetMultiGamerpics(cdn_parts);

    gamerpics_pair gamerpics;

    if (!gamerpics_data.contains(gamerpic_key.GetBigTileId()) ||
        !gamerpics_data.contains(gamerpic_key.GetSmallTileId())) {
      return gamerpics;
    }

    const auto& big_gamerpic = gamerpics_data.at(gamerpic_key.GetBigTileId());
    const auto& small_gamerpic =
        gamerpics_data.at(gamerpic_key.GetSmallTileId());

    gamerpics = {big_gamerpic, small_gamerpic};

    return gamerpics;
  });

  return gamerpic.share();
}

std::vector<uint8_t> XLiveAPI::DownloadRandomGamerpic() {
  const std::string endpoint =
      fmt::format("https://xboxgamer.pics/api/random/gamerpics?count=1");

  std::unique_ptr<HTTPResponseObjectJSON> response = Get(endpoint);

  if (response->StatusCode() != HTTP_STATUS_CODE::HTTP_OK) {
    XELOGE("{} error message: {}", __func__, response->Message());
    assert_always();

    return {};
  }

  std::string gamerpic_path;

  Document document;
  document.Parse(response->RawResponse().response);

  if (document.IsArray()) {
    const auto gamerpic = document.GetArray();

    if (gamerpic.Size() > 0) {
      gamerpic_path = gamerpic[0].GetString();
    }
  }

  if (gamerpic_path.empty()) {
    return {};
  }

  const std::string endpoint_gamerpic =
      fmt::format("https://xboxgamer.pics/{}", gamerpic_path);

  std::vector<uint8_t> tile = XStorageDownload(endpoint_gamerpic);

  return tile;
}

std::future<std::map<uint64_t, std::shared_ptr<xe::ui::ImmediateTexture>>>
XLiveAPI::GetFriendsGamerpicsAsync(uint64_t xuid,
                                   ui::ImGuiDrawer* imgui_drawer) {
  const auto user_profile = kernel_state()->xam_state()->GetUserProfile(xuid);

  if (!user_profile) {
    return {};
  }

  return std::async(std::launch::async, [this, xuid, imgui_drawer]() {
    const auto friends_xuids =
        kernel_state()->friends_manager()->GetFriendsXUIDs(xuid);

    const auto gamerpics = GetMultiGamerpicsFromXUIDs(friends_xuids);

    std::map<uint64_t, std::shared_ptr<xe::ui::ImmediateTexture>>
        immediate_gamerpics = {};

    for (const auto& [friend_xuid, gamerpic] : gamerpics) {
      immediate_gamerpics[friend_xuid] =
          std::move(imgui_drawer->LoadImGuiIcon({gamerpic}));
    }

    return immediate_gamerpics;
  });
}

std::unique_ptr<HTTPResponseObjectJSON> XLiveAPI::PraseResponse(
    response_data chunk) {
  std::unique_ptr<HTTPResponseObjectJSON> response =
      std::make_unique<HTTPResponseObjectJSON>(chunk);

  const std::string defaultMessage = "{ \"message\": \"N/A\" }";

  /*
     Valid:
     {}
     []

     Invalid:
     QoS binary data
  */

  // Replace null response with default response
  const std::string responseData =
      chunk.response ? chunk.response : defaultMessage;

  bool validJSON = response->Deserialize(responseData);

  // Always set status code in case validation fails
  if (!response->StatusCode()) {
    response->StatusCode(chunk.http_code);
  }

  return response;
}

}  // namespace kernel
}  // namespace xe
