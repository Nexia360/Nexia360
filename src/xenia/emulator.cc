/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2023 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <array>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <ranges>
#include <utility>

#include "xenia/emulator.h"

#include "config.h"
#include "third_party/fmt/include/fmt/format.h"
#include "third_party/tabulate/single_include/tabulate/tabulate.hpp"
#include "third_party/zarchive/include/zarchive/zarchivecommon.h"
#include "third_party/zarchive/include/zarchive/zarchivewriter.h"
#include "third_party/zarchive/src/sha_256.h"
#include "xenia/apu/audio_system.h"
#include "xenia/apu/sdl/voice_chat.h"
#include "xenia/apu/xma_decoder.h"
#include "xenia/base/assert.h"
#include "xenia/base/byte_stream.h"
#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/debugging.h"
#include "xenia/base/exception_handler.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/literals.h"
#include "xenia/base/logging.h"
#include "xenia/base/mapped_memory.h"
#include "xenia/base/platform.h"
#include "xenia/base/string.h"
#include "xenia/base/system.h"
#include "xenia/base/utf8.h"
#include "xenia/cpu/backend/code_cache.h"
#include "xenia/cpu/backend/null_backend.h"
#include "xenia/cpu/cpu_flags.h"
#include "xenia/cpu/thread_state.h"
#include "xenia/cpu/xex_module.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/hid/input_driver.h"
#include "xenia/hid/input_system.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/smc.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/xam/achievement_manager.h"
#include "xenia/kernel/xam/xam_content_device.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xdbf/spa_info.h"
#include "xenia/kernel/xbdm/xbdm_module.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_module.h"
#include "xenia/kernel/xna/xna_avatar_format.h"
#include "xenia/kernel/xna/xna_launcher.h"
#include "xenia/kernel/xthread.h"
#include "xenia/memory.h"
#include "xenia/ui/file_picker.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/imgui_host_notification.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app_context.h"
#include "xenia/vfs/device.h"
#include "xenia/vfs/devices/disc_image_device.h"
#include "xenia/vfs/devices/disc_zarchive_device.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/devices/null_device.h"
#include "xenia/vfs/devices/xcontent_container_device.h"
#include "xenia/vfs/file.h"
#include "xenia/vfs/virtual_file_system.h"
#include "xenia/xbe_info.h"
#include "xenia/xefu_table.h"

#if XE_ARCH_AMD64
#include "xenia/cpu/backend/x64/x64_backend.h"
#elif XE_ARCH_ARM64
#include "xenia/cpu/backend/a64/a64_backend.h"
#endif  // XE_ARCH

DEFINE_double(time_scalar, 1.0,
              "Scalar used to speed or slow time (1x, 2x, 1/2x, etc).",
              "General");

DEFINE_string(
    launch_module, "",
    "Executable to launch from the .iso or the package instead of default.xex "
    "or the module specified by the game. Leave blank to launch the default "
    "module.",
    "General");

DEFINE_bool(allow_game_relative_writes, false,
            "Not useful to non-developers. Allows code to write to paths "
            "relative to game://. Used for "
            "generating test data to compare with original hardware. ",
            "General");

DEFINE_path(xefu_path, "",
            "Folder with the original Xbox compatibility files (the xefu*.xex "
            "and xefutitle*.xex files). Empty uses the xefu folder next to "
            "Nexia's other data.",
            "Storage");

DEFINE_string(xefu_build, "",
              "Compatibility build that runs original Xbox games, such as "
              "xefu5.xex. Empty picks the build each game was tested with.",
              "General");

DECLARE_bool(allow_plugins);

DEFINE_int32(priority_class, 0,
             "Forces Nexia to use different process priority than default one. "
             "It might affect performance and cause unexpected bugs. Possible "
             "values: 0 - Normal, 1 - Above normal, 2 - High",
             "General");

DECLARE_bool(upnp);
DECLARE_int32(console_type);

namespace xe {
using namespace xe::literals;

Emulator::GameConfigLoadCallback::GameConfigLoadCallback(Emulator& emulator)
    : emulator_(emulator) {
  emulator_.AddGameConfigLoadCallback(this);
}

Emulator::GameConfigLoadCallback::~GameConfigLoadCallback() {
  emulator_.RemoveGameConfigLoadCallback(this);
}

Emulator::Emulator(const std::filesystem::path& command_line,
                   const std::filesystem::path& storage_root,
                   const std::filesystem::path& content_root,
                   const std::filesystem::path& cache_root)
    : on_launch(),
      on_terminate(),
      on_exit(),
      on_presence_change(),
      command_line_(command_line),
      storage_root_(storage_root),
      content_root_(content_root),
      cache_root_(cache_root),
      title_name_(),
      title_version_(),
      display_window_(nullptr),
      memory_(),
      audio_system_(),
      audio_media_player_(),
      graphics_system_(),
      input_system_(),
      export_resolver_(),
      file_system_(),
      kernel_state_(),
      main_thread_(),
      title_id_(std::nullopt),
      game_info_database_(),
      paused_(false),
      restoring_(false),
      restore_fence_() {
  if (cvars::priority_class != 0) {
    if (SetProcessPriorityClass(cvars::priority_class)) {
      XELOGI("Higher priority class request: Successful. New priority: {}",
             cvars::priority_class);
    }
  }

  xbox_live_api_ = std::make_unique<kernel::XLiveAPI>();
  network_adapter_manager_ = std::make_unique<kernel::NetworkAdapterManager>();
  upnp_ = std::make_unique<kernel::UPnP>();
  title_update_manager_ =
      std::make_unique<kernel::util::TitleUpdateManager>(content_root_);
  // Auto-migrate any pre-existing (pre-library) title updates into the library.
  title_update_manager_->MigrateAllLegacy();

  network_adapter_manager_->Initialize();

  if (cvars::upnp) {
    upnp_->Initialize();
  }

#if XE_PLATFORM_WIN32 == 1
  // Show a disclaimer that links to the quickstart
  // guide the first time they ever open the emulator
  uint64_t persistent_flags = GetPersistentEmulatorFlags();
  if (!(persistent_flags & EmulatorFlagDisclaimerAcknowledged)) {
    if ((MessageBoxW(
             nullptr,
             L"DISCLAIMER: Nexia is not for enabling illegal activity, and "
             "support is unavailable for illegally obtained software.\n\n"
             "Please respect this policy as no further reminders will be "
             "given.\n\nThe quickstart guide explains how to use digital or "
             "physical games from your Xbox 360 console.\n\nWould you like "
             "to open it?",
             L"Nexia", MB_YESNO | MB_ICONQUESTION) == IDYES)) {
      LaunchWebBrowser(
          "https://github.com/xenia-canary/xenia-canary/wiki/"
          "Quickstart#how-to-rip-games");
    }
    SetPersistentEmulatorFlags(persistent_flags |
                               EmulatorFlagDisclaimerAcknowledged);
  }
#endif
}

Emulator::~Emulator() {
  // Note that we delete things in the reverse order they were initialized.

  // Dialogs closing during teardown must not reach into a kernel that is
  // being destroyed.
  if (imgui_drawer_) {
    imgui_drawer_->SetDialogPresenceCallback(nullptr);
  }

  // NOTE: hub port reservations are released in EmulatorApp::OnDestroy, not
  // here - this destructor never runs on a normal exit (OnDestroy finishes with
  // std::quick_exit).

  // Give the systems time to shutdown before we delete them.
  if (graphics_system_) {
    graphics_system_->Shutdown();
  }
  if (audio_system_) {
    audio_system_->Shutdown();
  }

  input_system_.reset();
  graphics_system_.reset();
  audio_system_.reset();
  audio_media_player_.reset();

  kernel_state_.reset();
  file_system_.reset();

  processor_.reset();

  export_resolver_.reset();

  upnp_.reset();
  network_adapter_manager_.reset();

  ExceptionHandler::Uninstall(Emulator::ExceptionCallbackThunk, this);
}

X_STATUS Emulator::Setup(
    ui::Window* display_window, ui::ImGuiDrawer* imgui_drawer,
    bool require_cpu_backend, bool with_presentation,
    std::function<std::unique_ptr<apu::AudioSystem>(cpu::Processor*)>
        audio_system_factory,
    std::function<std::unique_ptr<gpu::GraphicsSystem>()>
        graphics_system_factory,
    std::function<std::vector<std::unique_ptr<hid::InputDriver>>(ui::Window*)>
        input_driver_factory) {
  X_STATUS result = X_STATUS_UNSUCCESSFUL;

  display_window_ = display_window;
  imgui_drawer_ = imgui_drawer;

  // Initialize clock.
  // 360 uses a 50MHz clock.
  Clock::set_guest_tick_frequency(50000000);
  // We could reset this with save state data/constant value to help replays.
  Clock::set_guest_system_time_base(Clock::QueryHostSystemTime());
  // This can be adjusted dynamically, as well.
  Clock::set_guest_time_scalar(cvars::time_scalar);

  // Before we can set thread affinity we must enable the process to use all
  // logical processors.
  xe::threading::EnableAffinityConfiguration();

  XELOGI("{}: Initializing Memory...", __func__);
  // Create memory system first, as it is required for other systems.
  memory_ = std::make_unique<Memory>();
  if (!memory_->Initialize()) {
    XELOGE("{}: Cannot initalize memory!", __func__);
    return result;
  }

  XELOGI("{}: Initializing Exports...", __func__);
  // Shared export resolver used to attach and query for HLE exports.
  export_resolver_ = std::make_unique<xe::cpu::ExportResolver>();

  std::unique_ptr<xe::cpu::backend::Backend> backend;
#if XE_ARCH_AMD64
  if (cvars::cpu == "x64") {
    backend.reset(new xe::cpu::backend::x64::X64Backend());
  }
#elif XE_ARCH_ARM64
  if (cvars::cpu == "a64") {
    backend.reset(new xe::cpu::backend::a64::A64Backend());
  }
#endif  // XE_ARCH
  if (cvars::cpu == "any") {
    if (!backend) {
#if XE_ARCH_AMD64
      backend.reset(new xe::cpu::backend::x64::X64Backend());
#elif XE_ARCH_ARM64
      backend.reset(new xe::cpu::backend::a64::A64Backend());
#endif  // XE_ARCH
    }
  }
  if (!backend && !require_cpu_backend) {
    backend.reset(new xe::cpu::backend::NullBackend());
  }

  XELOGI("{}: Initializing Processor...", __func__);
  // Initialize the CPU.
  processor_ = std::make_unique<xe::cpu::Processor>(memory_.get(),
                                                    export_resolver_.get());
  if (!processor_->Setup(std::move(backend))) {
    XELOGE("{}: Cannot initalize processor!", __func__);
    return X_STATUS_UNSUCCESSFUL;
  }

  XELOGI("{}: Initializing Audio...", __func__);
  // Initialize the APU.
  if (audio_system_factory) {
    audio_system_ = audio_system_factory(processor_.get());
    if (!audio_system_) {
      XELOGE("{}: Cannot initalize audio_system!", __func__);
      return X_STATUS_NOT_IMPLEMENTED;
    }
  }

  XELOGI("{}: Initializing Graphics...", __func__);
  // Initialize the GPU.
  graphics_system_ = graphics_system_factory();
  if (!graphics_system_) {
    XELOGE("{}: Cannot initalize graphics_system!", __func__);
    return X_STATUS_NOT_IMPLEMENTED;
  }

  XELOGI("{}: Initializing HID...", __func__);
  // Initialize the HID.
  input_system_ = std::make_unique<xe::hid::InputSystem>(display_window_);
  if (!input_system_) {
    XELOGE("{}: Cannot initalize input_system!", __func__);
    return X_STATUS_NOT_IMPLEMENTED;
  }
  if (input_driver_factory) {
    auto input_drivers = input_driver_factory(display_window_);
    for (size_t i = 0; i < input_drivers.size(); ++i) {
      input_system_->AddDriver(std::move(input_drivers[i]));
    }
  }

  result = input_system_->Setup();
  if (result) {
    return result;
  }

  // Add inputSystem to UI. Headless hosts - the trace dump and viewer tools -
  // have no window and so no drawer.
  if (imgui_drawer_) {
    imgui_drawer_->LoadInputSystem(input_system_.get());
  }

  XELOGI("{}: Initializing VFS...", __func__);
  // Bring up the virtual filesystem used by the kernel.
  file_system_ = std::make_unique<xe::vfs::VirtualFileSystem>();

  patcher_ = std::make_unique<xe::patcher::Patcher>(storage_root_);

  XELOGI("{}: Initializing Kernel...", __func__);
  // Shared kernel state.
  kernel_state_ = std::make_unique<xe::kernel::KernelState>(this);
#define LOAD_KERNEL_MODULE(t) \
  static_cast<void>(kernel_state_->LoadKernelModule<kernel::t>())
  // HLE kernel modules.
  LOAD_KERNEL_MODULE(xboxkrnl::XboxkrnlModule);
  LOAD_KERNEL_MODULE(xam::XamModule);

  // 415608C3 anti-cheat checks if XDBM is loaded.
  if (cvars::console_type >= 0) {
    LOAD_KERNEL_MODULE(xbdm::XbdmModule);
  }
#undef LOAD_KERNEL_MODULE

  // Any host dialog on screen counts as UI for the guest, exactly as a XAM
  // dialog does: XamInputGetState/GetKeystroke withhold the pad and
  // XamIsUIActive says so. Without this, every dialog that never set the XAM
  // flag itself (recent list, title update selector, installed content,
  // settings, display, music player...) let the buttons that drive it reach
  // the dash or game underneath as well.
  if (imgui_drawer_) {
    auto announced = std::make_shared<bool>(false);
    imgui_drawer_->SetDialogPresenceCallback([this, announced](bool open) {
      kernel::KernelState* state = kernel_state_.get();
      if (!state || !state->xam_state()) {
        return;
      }
      auto* xam = state->xam_state();
      if (open) {
        // A dialog that set the XAM flag first already told the title.
        const bool told = xam->is_xam_dialog_present_.load();
        xam->host_dialog_open_.store(true);
        if (!told) {
          *announced = true;
          state->BroadcastNotification(kXNotificationSystemUI, 1);
        }
        return;
      }
      xam->host_dialog_open_.store(false);
      if (*announced) {
        *announced = false;
        if (!xam->is_xam_dialog_present_.load()) {
          state->BroadcastNotification(kXNotificationSystemUI, 0);
        }
      }
    });
    // A dialog already up before the kernel existed (first-run prompts).
    if (imgui_drawer_->IsAnyDialogOpen() && kernel_state_->xam_state()) {
      kernel_state_->xam_state()->host_dialog_open_.store(true);
    }
  }

  plugin_loader_ = std::make_unique<xe::patcher::PluginLoader>(
      kernel_state_.get(), storage_root() / "plugins");

  XELOGI("{}: Starting graphics_system...", __func__);
  // Setup the core components.
  result = graphics_system_->Setup(
      processor_.get(), kernel_state_.get(),
      display_window_ ? &display_window_->app_context() : nullptr,
      with_presentation);
  if (result) {
    XELOGE("{}: Failed to setup graphics_system!", __func__);
    return result;
  }

  if (audio_system_) {
    XELOGI("{}: Starting audio_system...", __func__);
    result = audio_system_->Setup(kernel_state_.get());
    if (result) {
      XELOGE("{}: Failed to setup audio_system!", __func__);
      return result;
    }
    audio_media_player_ = std::make_unique<apu::AudioMediaPlayer>(
        audio_system_.get(), kernel_state_.get());
    audio_media_player_->Setup();
  }

  // Voice chat settings persist in AudioSettings.config next to the content
  // root. Without this the Voice tab's changes are applied live but never
  // written back, so nothing survives a restart.
  apu::sdl::VoiceChat::Get().SetSettingsPath(content_root_.parent_path() /
                                             "AudioSettings.config");

  // Initialize emulator fallback exception handling last.
  ExceptionHandler::Install(Emulator::ExceptionCallbackThunk, this);

  return result;
}

X_STATUS Emulator::TerminateTitle(bool clear_handles) {
  if (!is_title_open()) {
    return X_STATUS_UNSUCCESSFUL;
  }

  // Background translation reads the title's code and installs into its
  // dynamic module, both of which teardown frees. FlushCode resumes it.
  processor()->PauseBackgroundTranslation();
  kernel::xam::ResetVoiceCapture();
  kernel::xam::ResetXnetState();
  kernel::xam::ResetXHttpState();
  XELOGI("TerminateTitle: audio clients");
  if (audio_system()) {
    audio_system()->UnregisterAllClients();
    if (audio_system()->xma_decoder()) {
      const size_t reclaimed =
          audio_system()->xma_decoder()->ReleaseAllContexts();
      if (reclaimed) {
        XELOGW(
            "TerminateTitle: reclaimed {} XMA context(s) the title left "
            "allocated",
            reclaimed);
      }
    }
  }
  XELOGI("TerminateTitle: interrupt callback");
  if (graphics_system()) {
    graphics_system()->SetInterruptCallback(0, 0);
  }

  XELOGI("TerminateTitle: kernel");
  kernel_state_->TerminateTitle(clear_handles);
  XELOGI("TerminateTitle: interrupt dispatch");
  kernel_state_->WaitForInterruptDispatch();

  // ApplyTitleUpdate mounts the active update as UPDATE: and leaves it
  // registered for the running title. The file system outlives the title, so
  // without this the mount survives into the next launch and the NEXT
  // ApplyTitleUpdate is what destroys it - tearing down a device mid-load
  // while the previous title's references can still be live. Drop it here so
  // every launch starts from a clean VFS.
  if (file_system_) {
    file_system_->UnregisterSymbolicLink("UPDATE:");
    file_system_->UnregisterDevice(kTitleUpdateMountPath);
  }

  XELOGI("TerminateTitle: memory");
  // The next title's table can sit at the same address, so drop the old views.
  memory()->SetUserPageTable(0);
  // Before the sweep, not after: every thread still running owns guest blocks
  // the sweep would otherwise hand to the next title.
  kernel_state_->PinLiveThreadBlocks();
  memory()->ReleaseSystemHeapSinceWatermark();
  kernel_state_->ReleaseTitleMemory();
  XELOGI("TerminateTitle: code");
  processor()->FlushCode();
  XELOGI("TerminateTitle: gpu caches");
  if (graphics_system()) {
    graphics_system()->ClearCaches();
  }
  kernel::ResetThreadCpuRotation();
  kernel::BumpStackGeneration();
  XELOGI("TerminateTitle: done");

  RecordTitleExit();
  title_id_ = std::nullopt;
  title_name_ = "";
  xna_game_name_.clear();
  xna_game_icon_.clear();
  title_version_ = "";
  media_id_ = "";
  on_terminate();
  return X_STATUS_SUCCESS;
}

const std::unique_ptr<vfs::Device> Emulator::CreateVfsDevice(
    const std::filesystem::path& path, const std::string_view mount_path) {
  // Must check if the type has changed e.g. XamSwapDisc
  switch (GetFileSignature(path)) {
    case FileSignatureType::XEX0:
    case FileSignatureType::XEXQ:
    case FileSignatureType::XEXH:
    case FileSignatureType::XEX25:
    case FileSignatureType::XEX1:
    case FileSignatureType::XEX2:
    case FileSignatureType::ELF: {
      auto parent_path = path.parent_path();
      return std::make_unique<vfs::HostPathDevice>(
          mount_path, parent_path, !cvars::allow_game_relative_writes);
    } break;
    case FileSignatureType::LIVE:
    case FileSignatureType::CON:
    case FileSignatureType::PIRS: {
      return kernel_state_->content_manager()->MountPackageUnregistered(
          mount_path, kernel_state_->content_manager()->OpenPackage(path));
    } break;
    case FileSignatureType::XISO: {
      return std::make_unique<vfs::DiscImageDevice>(mount_path, path);
    } break;
    case FileSignatureType::ZAR: {
      return std::make_unique<vfs::DiscZarchiveDevice>(mount_path, path);
    } break;
    case FileSignatureType::XBE:
    case FileSignatureType::EXE:
    case FileSignatureType::Unknown:
    default:
      return nullptr;
      break;
  }
}

uint64_t Emulator::GetPersistentEmulatorFlags() {
#if XE_PLATFORM_WIN32 == 1
  uint64_t value = 0;
  DWORD value_size = sizeof(value);
  HKEY xenia_hkey = nullptr;
  LSTATUS lstat =
      RegOpenKeyA(HKEY_CURRENT_USER, "SOFTWARE\\Xenia", &xenia_hkey);
  if (!xenia_hkey) {
    // let the Set function create the key and initialize it to 0
    SetPersistentEmulatorFlags(0ULL);
    return 0ULL;
  }

  lstat = RegQueryValueExA(xenia_hkey, "XEFLAGS", 0, NULL,
                           reinterpret_cast<LPBYTE>(&value), &value_size);
  RegCloseKey(xenia_hkey);
  if (lstat) {
    return 0ULL;
  }
  return value;
#else
  return EmulatorFlagDisclaimerAcknowledged;
#endif
}
void Emulator::RecordTitleLaunch(const std::filesystem::path& launched_path) {
  if (!title_id_.has_value() || launched_path.empty()) {
    return;
  }
  // The dashboard is not a game and never belongs in a played list - the My
  // Games tile would otherwise offer to launch the thing drawing it.
  if (title_id_.value() == kernel::kDashboardID) {
    return;
  }

  // An XBLIG runs inside Xna_TitleLauncher.xex, so the running title is
  // 584E07D2 "Indie Game" and the path is the shim's. Record the package it
  // was pointed at instead - the list wants the game, and launching the row
  // again has to start that game, not the launcher.
  std::filesystem::path path = launched_path;
  if (title_id_.value() == kernel::kXN_2002 && !xna_guest_package_.empty()) {
    path = xna_guest_package_;
    xna_guest_package_.clear();
  }
  if (title_id_.value() == kernel::kXefuID && !xbox_original_path_.empty()) {
    path = xbox_original_path_;
    xbox_original_path_.clear();
  }

  kernel::PlayedTitle title;
  title.title_id = title_id_.value();
  title.media_id = media_id_;
  title.title_name = title_name_;
  title.path = path;
  kernel::xna::XnaPackageInfo xna_info;
  title.is_xna = kernel::xna::IsXnaPackage(path, &xna_info);
  title.content_type =
      uint32_t(title.is_xna ? XContentType::kXNA : XContentType::kXbox360Title);
  if (RunsXboxOriginal()) {
    title.title_id = xbox_original_title_id_;
    title.media_id.clear();
    title.title_name = xbox_original_name_;
    title.content_type = uint32_t(XContentType::kXboxTitle);
    title.icon = xbox_original_icon_;
  }
  // A container states both outright. The CATEGORY is what the dashboard
  // splits My Games from My Apps on - an Xbox 360 title with a non-zero
  // category is an app - and nothing else on this side knows it. A bare .xex
  // has no metadata, so it keeps the defaults above and reads as a game.
  const auto header = vfs::XContentContainerDevice::ReadContainerHeader(path);
  if (header && header->content_header.is_magic_valid()) {
    title.content_type = uint32_t(header->content_metadata.content_type.get());
    title.category = header->content_metadata.category;
  }

  // Launching an XBLIG title through Xna_TitleLauncher.xex records the shim,
  // not the game: 584E07D2 "Indie Game", whichever one was started. Like the
  // dashboard, the launcher is not a game and never belongs in a played list.
  // A hosted XNA package arrives here as the package itself and goes on as
  // the game it holds, below.
  if (title.title_id == kernel::kXN_2002 && !title.is_xna) {
    return;
  }

  // Every XBLIG title runs inside the Indie Player, so the running module is
  // 584E07D2 called "Indie Game" for all of them - which would put one row in
  // the played list no matter which game was launched. The package states who
  // it really is.
  if (title.is_xna) {
    if (xna_info.title_id) {
      title.title_id = xna_info.title_id;
    }
    std::string package_name;
    if (header && header->content_header.is_magic_valid()) {
      package_name = xe::to_utf8(
          header->content_metadata.display_name(XLanguage::kEnglish));
    }
    if (package_name.empty()) {
      package_name = xna_info.display_name;
    }
    if (!package_name.empty()) {
      title.title_name = package_name;
      xna_game_name_ = package_name;
    }
  }

  played_row_ = played_db()->BeginSession(title);
  played_started_utc_ = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
  if (!played_row_) {
    return;
  }

  // An XBLIG's picture has to come off its own package: the running title is
  // the launcher, so game_info_database_ holds the Indie Player's blob for
  // every one of them. Its cover stands in when the package carries none.
  std::vector<uint8_t> icon;
  if (title.is_xna) {
    if (header && header->content_header.is_magic_valid()) {
      // The PACKAGE thumbnail is the game's own art. title_thumbnail belongs
      // to the title the content sits under, and every XBLIG sits under the
      // Indie Player - so taking that one gave each of them its ghost.
      const auto& metadata = header->content_metadata;
      const uint32_t package_size = std::min<uint32_t>(
          metadata.thumbnail_size, uint32_t(sizeof(metadata.thumbnail)));
      const uint32_t title_size =
          std::min<uint32_t>(metadata.title_thumbnail_size,
                             uint32_t(sizeof(metadata.title_thumbnail)));
      if (package_size) {
        icon.assign(metadata.thumbnail, metadata.thumbnail + package_size);
      } else if (title_size) {
        icon.assign(metadata.title_thumbnail,
                    metadata.title_thumbnail + title_size);
      }
    }
    if (icon.empty()) {
      icon = kernel::xam::FetchIndieBoxArt({title.title_name,
                                            xna_info.display_name,
                                            xe::path_to_utf8(path.filename())});
    }
    xna_game_icon_ = icon;
  }
  if (RunsXboxOriginal()) {
    icon = xbox_original_icon_;
  } else if (icon.empty() && game_info_database_) {
    icon = game_info_database_->GetIcon();
  }
  if (!icon.empty()) {
    played_db()->SetIcon(played_row_, icon);
  }

  std::vector<kernel::PlayedMount> mounts;
  if (file_system_) {
    for (const auto& [link, target] : file_system_->GetSymbolicLinks()) {
      mounts.push_back({link, target});
    }
  }
  played_db()->SetMounts(played_row_, mounts);
}

void Emulator::RecordTitleExit() {
  if (!played_row_) {
    return;
  }
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  if (played_started_utc_ && now > played_started_utc_) {
    played_db()->EndSession(played_row_, now - played_started_utc_);
  }
  played_row_ = 0;
  played_started_utc_ = 0;
}

kernel::PlayedDB* Emulator::played_db() {
  std::lock_guard lock(played_db_mutex_);
  if (!played_db_) {
    played_db_ = std::make_unique<kernel::PlayedDB>();
    played_db_->Open(storage_root() / "played.db");
    // The list that used to live in recent.toml, taken in once. The file is
    // left where it is - an older build still reads it.
    played_db_->ImportRecentToml(storage_root() / "recent.toml");
  }
  return played_db_.get();
}

void Emulator::SetPersistentEmulatorFlags(uint64_t new_flags) {
#if XE_PLATFORM_WIN32 == 1
  uint64_t value = new_flags;
  DWORD value_size = sizeof(value);
  HKEY xenia_hkey = nullptr;
  LSTATUS lstat =
      RegOpenKeyA(HKEY_CURRENT_USER, "SOFTWARE\\Xenia", &xenia_hkey);
  if (!xenia_hkey) {
    lstat = RegCreateKeyA(HKEY_CURRENT_USER, "SOFTWARE\\Xenia", &xenia_hkey);
  }

  lstat = RegSetValueExA(xenia_hkey, "XEFLAGS", 0, REG_QWORD,
                         reinterpret_cast<const BYTE*>(&value), 8);
  RegFlushKey(xenia_hkey);
  RegCloseKey(xenia_hkey);
#endif
}

X_STATUS Emulator::MountPath(const std::filesystem::path& path,
                             const std::string_view mount_path) {
  auto device = CreateVfsDevice(path, mount_path);
  if (!device || !device->Initialize()) {
    XELOGE("Unable to mount '{}', it is an unsupported format or corrupted.",
           xe::path_to_utf8(path));
    return X_STATUS_NO_SUCH_FILE;
  }

  const std::string mpath = std::string(device->mount_path());

  // The previous title's device is still registered here - TerminateTitle only
  // drops UPDATE: - and RegisterDevice appends without replacing while
  // ResolvePath takes the FIRST device whose mount path matches. So mounting
  // the next title left the old device in front of the new one and every
  // lookup went to the title that had just been torn down: launching an xex
  // from anywhere but the previous title's own folder failed with
  // "File not found: GAME:\<name>". The title is already gone by the time
  // anything reaches here, so the stale mount goes with it.
  file_system_->UnregisterDevice(mpath);
  if (!file_system_->RegisterDevice(std::move(device))) {
    XELOGE("Unable to register the input file to {}.", mount_path);
    return X_STATUS_NO_SUCH_FILE;
  }

  file_system_->UnregisterSymbolicLink(kDefaultPartitionSymbolicLink);
  file_system_->UnregisterSymbolicLink(kDefaultGameSymbolicLink);
  file_system_->UnregisterSymbolicLink("plugins:");

  // Create symlinks to the device.
  file_system_->RegisterSymbolicLink(kDefaultGameSymbolicLink, mpath);
  file_system_->RegisterSymbolicLink(kDefaultPartitionSymbolicLink, mpath);

  return X_STATUS_SUCCESS;
}

Emulator::FileSignatureType Emulator::GetFileSignature(
    const std::filesystem::path& path) {
  FILE* file = xe::filesystem::OpenFile(path, "rb");

  if (!file) {
    return FileSignatureType::Unknown;
  }

  const uint64_t file_size = std::filesystem::file_size(path);
  constexpr int64_t header_size = 4;

  if (file_size < header_size) {
    return FileSignatureType::Unknown;
  }

  char file_magic[header_size];
  fread(file_magic, sizeof(file_magic), 1, file);

  fourcc_t magic_value =
      make_fourcc(file_magic[0], file_magic[1], file_magic[2], file_magic[3]);

  fclose(file);

  switch (magic_value) {
    case xe::cpu::kXEX0Signature:
      return FileSignatureType::XEX0;
    case xe::cpu::kXEXQSignature:
      return FileSignatureType::XEXQ;
    case xe::cpu::kXEXHSignature:
      return FileSignatureType::XEXH;
    case xe::cpu::kXEX25Signature:
      return FileSignatureType::XEX25;
    case xe::cpu::kXEX1Signature:
      return FileSignatureType::XEX1;
    case xe::cpu::kXEX2Signature:
      return FileSignatureType::XEX2;
    case xe::vfs::kCONSignature:
      return FileSignatureType::CON;
    case xe::vfs::kLIVESignature:
      return FileSignatureType::LIVE;
    case xe::vfs::kPIRSSignature:
      return FileSignatureType::PIRS;
    case xe::vfs::kXSFSignature:
      return FileSignatureType::XISO;
    case xe::cpu::kXBESignature:
      return FileSignatureType::XBE;
    case xe::cpu::kElfSignature:
      return FileSignatureType::ELF;
    default:
      break;
  }

  magic_value = make_fourcc(file_magic[0], file_magic[1], 0, 0);

  if (xe::kernel::kEXESignature == magic_value) {
    return FileSignatureType::EXE;
  }

  file = xe::filesystem::OpenFile(path, "rb");
  xe::filesystem::Seek(file, -header_size, SEEK_END);
  fread(file_magic, 1, header_size, file);
  fclose(file);

  magic_value =
      make_fourcc(file_magic[0], file_magic[1], file_magic[2], file_magic[3]);

  if (xe::vfs::kZarMagic == magic_value) {
    return FileSignatureType::ZAR;
  }

  // Check if XISO
  std::unique_ptr<vfs::Device> device =
      std::make_unique<vfs::DiscImageDevice>("", path);

  XELOGI("Checking for XISO");

  if (device->Initialize()) {
    return FileSignatureType::XISO;
  }

  XELOGI("{}: {} ({:08X})", __func__, path.extension(), magic_value);
  return FileSignatureType::Unknown;
}

X_STATUS Emulator::LaunchPath(const std::filesystem::path& path) {
  X_STATUS mount_result = X_STATUS_SUCCESS;

  switch (GetFileSignature(path)) {
    case FileSignatureType::XEX0:
    case FileSignatureType::XEXQ:
    case FileSignatureType::XEXH:
    case FileSignatureType::XEX25:
    case FileSignatureType::XEX1:
    case FileSignatureType::XEX2:
    case FileSignatureType::ELF: {
      mount_result = MountPath(path, "\\Device\\Harddisk0\\Partition1");
      return mount_result ? mount_result : LaunchXexFile(path);
    } break;
    case FileSignatureType::LIVE:
    case FileSignatureType::CON:
    case FileSignatureType::PIRS: {
      // An XBLIG/XNA title ships as an ordinary STFS container, so the
      // signature alone does not distinguish it. It has no default.xex, and
      // LaunchStfsContainer would fail looking for one - the launcher mounts
      // the container itself.
      if (kernel::xna::IsXnaPackage(path, nullptr)) {
        return LaunchXnaGuestTitle(path);
      }
      mount_result = MountPath(path, "\\Device\\Package_0");
      return mount_result ? mount_result : LaunchStfsContainer(path);
    } break;
    case FileSignatureType::XISO: {
      if (IsXboxOriginalDisc(path)) {
        return LaunchXboxOriginal(path, "default.xbe");
      }
      mount_result = MountPath(path, "\\Device\\Cdrom0");
      return mount_result ? mount_result : LaunchDiscImage(path);
    } break;
    case FileSignatureType::XBE: {
      return LaunchXboxOriginal(path, xe::path_to_utf8(path.filename()));
    } break;
    case FileSignatureType::ZAR: {
      mount_result = MountPath(path, "\\Device\\Cdrom0");
      return mount_result ? mount_result : LaunchDiscArchive(path);
    } break;
    case FileSignatureType::EXE:
    case FileSignatureType::Unknown:
    default: {
      // AN XNA TITLE THAT WAS BUILT RATHER THAN DOWNLOADED.
      //
      // It arrives as a directory, or as the managed exe itself, and neither
      // carries a container signature, so every case above declines it.
      if (kernel::xna::IsXnaPackage(path, nullptr)) {
        return LaunchXnaGuestTitle(path);
      }
      return X_STATUS_NOT_SUPPORTED;
    } break;
  }
}

std::unique_ptr<vfs::Device> Emulator::OpenXboxOriginal(
    const std::filesystem::path& path) {
  std::unique_ptr<vfs::Device> device;
  if (GetFileSignature(path) == FileSignatureType::XBE) {
    device = std::make_unique<vfs::HostPathDevice>("\\Device\\Cdrom0",
                                                   path.parent_path(), true);
  } else {
    device = std::make_unique<vfs::DiscImageDevice>("\\Device\\Cdrom0", path);
  }
  return device->Initialize() ? std::move(device) : nullptr;
}

std::filesystem::path Emulator::XefuFolder() const {
  return cvars::xefu_path.empty() ? storage_root_ / "xefu" : cvars::xefu_path;
}

std::string Emulator::TakeMissingXefuFile() {
  return std::exchange(missing_xefu_file_, {});
}

bool Emulator::RunsXboxOriginal() const {
  return title_id_.has_value() && title_id_.value() == kernel::kXefuID &&
         xbox_original_title_id_;
}

bool Emulator::IsXboxOriginalDisc(const std::filesystem::path& path) {
  vfs::DiscImageDevice disc("", path);
  return disc.Initialize() && disc.ResolvePath("default.xbe") &&
         !disc.ResolvePath("default.xex");
}

static std::optional<XbeInfo> ReadDiscXbeInfo(vfs::Device* device,
                                              std::string_view name) {
  vfs::Entry* entry = device->ResolvePath(name);
  vfs::File* file = nullptr;
  if (!entry ||
      entry->Open(vfs::FileAccess::kFileReadData, &file) != X_STATUS_SUCCESS ||
      !file) {
    return std::nullopt;
  }
  auto info = ReadXbeInfo([file](size_t offset, std::span<uint8_t> buffer) {
    size_t read = 0;
    return XSUCCEEDED(file->ReadSync(buffer, offset, &read)) &&
           read == buffer.size();
  });
  file->Destroy();
  return info;
}

std::filesystem::path Emulator::XboxOriginalDriveFolder() const {
  const std::filesystem::path root = storage_root_ / "xbox";
  auto* xam_state = kernel_state_->xam_state();
  for (uint32_t i = 0; xam_state && i < XUserMaxUserCount; ++i) {
    if (const auto* profile = xam_state->GetUserProfile(i)) {
      return root / fmt::format("{:016X}", profile->xuid());
    }
  }
  return root / "shared";
}

X_STATUS Emulator::LaunchXboxOriginal(const std::filesystem::path& path,
                                      std::string_view xbe_name) {
  missing_xefu_file_.clear();
  auto disc = OpenXboxOriginal(path);
  if (!disc) {
    XELOGE("Original Xbox: could not open the game");
    return X_STATUS_NO_SUCH_FILE;
  }
  auto info = ReadDiscXbeInfo(disc.get(), xbe_name);
  if (!info || !info->title_id) {
    XELOGE("Original Xbox: {} has no readable title ID", xbe_name);
    return X_STATUS_INVALID_IMAGE_FORMAT;
  }
  const uint32_t game_id = info->title_id;

  const XefuBuild build = FindXefuBuild(game_id);
  std::string build_file(XefuBuildFile(build));
  const std::filesystem::path xefu_folder = XefuFolder();
  std::error_code ec;
  std::string forced_file;
  if (!cvars::xefu_build.empty()) {
    forced_file = xe::utf8::lower_ascii(cvars::xefu_build);
    if (!forced_file.ends_with(".xex")) {
      forced_file += ".xex";
    }
    if (!forced_file.starts_with("xefu") ||
        !std::filesystem::is_regular_file(xefu_folder / forced_file, ec)) {
      XELOGI("Original Xbox: xefu_build '{}' isn't installed, ignoring it",
             cvars::xefu_build);
      forced_file.clear();
    }
  }
  if (!forced_file.empty()) {
    build_file = forced_file;
  } else if (build_file.empty()) {
    build_file = XefuBuildFile(XefuBuild::kXefu7);
    XELOGI("Original Xbox: {:08X} is not in the compatibility list, trying {}",
           game_id, build_file);
  }
  if (build == XefuBuild::kXefu && forced_file.empty() &&
      !std::filesystem::is_regular_file(xefu_folder / build_file, ec)) {
    build_file = XefuBuildFile(XefuBuild::kXefu1_1);
  }
  const std::filesystem::path launcher = xefu_folder / build_file;
  if (!std::filesystem::is_regular_file(launcher, ec)) {
    std::filesystem::create_directories(xefu_folder, ec);
    XELOGE("Original Xbox: {:08X} needs {} in {}", game_id, build_file,
           xe::path_to_utf8(xefu_folder));
    missing_xefu_file_ = build_file;
    return X_STATUS_NOT_FOUND;
  }
  const std::filesystem::path config_file = xefu_folder / "config.bin";
  if (!std::filesystem::exists(config_file, ec)) {
    constexpr uintmax_t kConfigSize = 0x4000;
    std::ofstream(config_file, std::ios::binary).flush();
    std::filesystem::resize_file(config_file, kConfigSize, ec);
    if (ec) {
      XELOGE("Original Xbox: could not create {}: {}",
             xe::path_to_utf8(config_file), ec.message());
    }
  }

  constexpr size_t kLaunchDataSize = 0x3FC;
  constexpr size_t kLaunchDataPath = 0x1FC;
  constexpr uint32_t kLaunchedByXbox = 1;
  const std::string xbe_path = fmt::format("\\Device\\Cdrom0\\{}", xbe_name);
  if (xbe_path.size() >= kLaunchDataSize - kLaunchDataPath) {
    XELOGE("Original Xbox: the file name {} is too long", xbe_name);
    return X_STATUS_INVALID_PARAMETER;
  }

  auto xam = kernel_state_->GetKernelModule<kernel::xam::XamModule>("xam.xex");
  if (!xam) {
    return X_STATUS_UNSUCCESSFUL;
  }

  X_STATUS result = MountPath(launcher, "\\Device\\Harddisk0\\Partition1");
  if (XFAILED(result)) {
    return result;
  }

  const auto mount = [this](std::unique_ptr<vfs::Device> device) {
    const std::string mount_path(device->mount_path());
    file_system_->UnregisterDevice(mount_path);
    return file_system_->RegisterDevice(std::move(device));
  };
  const auto mount_folder = [&mount](std::string_view mount_path,
                                     const std::filesystem::path& folder) {
    std::error_code folder_error;
    std::filesystem::create_directories(folder, folder_error);
    auto device =
        std::make_unique<vfs::HostPathDevice>(mount_path, folder, false);
    return device->Initialize() && mount(std::move(device));
  };
  if (!mount_folder("\\Device\\Harddisk0\\SystemPartition\\Compatibility",
                    xefu_folder) ||
      !mount_folder("\\Device\\Harddisk0\\Partition1\\Compatibility",
                    XboxOriginalDriveFolder()) ||
      !mount(std::move(disc))) {
    XELOGE("Original Xbox: could not mount the compatibility folders");
    return X_STATUS_NO_SUCH_FILE;
  }
  file_system_->UnregisterSymbolicLink(kDefaultPartitionSymbolicLink);
  file_system_->RegisterSymbolicLink(kDefaultPartitionSymbolicLink,
                                     "\\Device\\Cdrom0");

  auto& loader_data = xam->loader_data();
  loader_data.launch_data.assign(kLaunchDataSize, 0);
  loader_data.launch_data_set_by_title = false;
  xe::store_and_swap<uint32_t>(loader_data.launch_data.data(), kLaunchedByXbox);
  std::memcpy(loader_data.launch_data.data() + kLaunchDataPath, xbe_path.data(),
              xbe_path.size());

  xbox_original_path_ = path;
  xbox_original_title_id_ = game_id;
  xbox_original_name_ = xe::to_utf8(info->title_name);
  xbox_original_icon_.clear();
  if (!info->image_rgba.empty()) {
    xbox_original_icon_ = kernel::xna::avatar::EncodePng(
        info->image_width, info->image_height, info->image_rgba);
  }
  XELOGI("Original Xbox: {:08X} '{}' runs in {}", game_id, xbox_original_name_,
         build_file);
  return LaunchXexFile(launcher);
}

X_STATUS Emulator::LaunchXexFile(const std::filesystem::path& path) {
  // We create a virtual filesystem pointing to its directory and symlink
  // that to the game filesystem.
  // e.g., /my/files/foo.xex will get a local fs at:
  // \\Device\\Harddisk0\\Partition1
  // and then get that symlinked to game:\, so
  // -> game:\foo.xex
  // Get just the filename (foo.xex).
  auto file_name = path.filename();

  // Launch the game.
  auto fs_path = fmt::format("{}\\", kDefaultGameSymbolicLink) +
                 xe::path_to_utf8(file_name);
  X_STATUS result = CompleteLaunch(path, fs_path);

  if (XFAILED(result)) {
    return result;
  }

  kernel_state_->deployment_type_ = XDeploymentType::kInstalledToHDD;

  if (!kernel::IsSystemTitle(kernel_state_->title_id())) {
    return result;
  }

  const std::string mount_path =
      utf8::find_base_guest_path(kernel_state_->GetExecutableModule()->path());

  // System related symlinks. This should point to dashboard location in the
  // future.
  file_system_->RegisterSymbolicLink("\\SystemRoot", mount_path);

  auto module = kernel_state_->LoadUserModule("xam.xex");

  if (!module) {
    module = kernel_state_->LoadUserModule("$flash_xam.xex");
  }

  if (module) {
    result = kernel_state_->FinishLoadingUserModule(module, false);
  }

  return result;
}

X_STATUS Emulator::LaunchXnaGuestTitle(const std::filesystem::path& path) {
  // The launcher boots as the running title, so this is the only place that
  // still knows which game it was asked for.
  xna_guest_package_ = path;

  // An XBLIG was never a title of its own. It was a managed exe the
  // console's Xna_TitleLauncher.xex - a system title shipped beside
  // dash.xex - loaded into the Compact Framework and ran. So the thing
  // that executes a game's IL is the console's own JIT, running as guest
  // code, and Nexia only has to be the hardware underneath it.
  //
  // That is the whole point of doing it this way rather than hosting the
  // IL on a desktop runtime: nothing is reimplemented. The Compact
  // Framework, the console's Microsoft.Xna.Framework, the packet format
  // and the content loaders are the real ones, bugs included.
  //
  // The launcher is told which game by launch data, built below exactly as
  // dash.xex builds it. It needs the 4.0 runtime title update (applied from
  // the library) to accept v4.0 games.
  const auto launcher =
      xe::filesystem::GetDashboardFolder() / "Xna_TitleLauncher.xex";
  std::error_code ec;
  if (!std::filesystem::exists(launcher, ec)) {
    XELOGE(
        "XNA: no launcher at {}; run File > XNA Titles > Setup XNA to install "
        "the dashboard",
        xe::path_to_utf8(launcher));
    return X_STATUS_NOT_FOUND;
  }

  // The game's files go on their own device, and they are mounted FIRST.
  // MountPath re-points game: and D: at whatever it mounts last, and the
  // launcher has to own those two - it is the running module, so its own
  // folder is what game: means - which it takes when LaunchXexFile mounts
  // the dashboard folder next. The package stays reachable at its device
  // path, logged below because how the launcher is told that path is the
  // open question.
  const auto signature = GetFileSignature(path);
  if (signature == FileSignatureType::LIVE ||
      signature == FileSignatureType::CON ||
      signature == FileSignatureType::PIRS) {
    X_STATUS mounted = MountPath(path, "\\Device\\Package_0");
    if (XSUCCEEDED(mounted)) {
      XELOGI("XNA direct: game package mounted at Package_0");
    } else {
      XELOGE("XNA direct: could not mount the game package {}",
             xe::path_to_utf8(path));
      return mounted;
    }
  } else {
    // A title built rather than downloaded arrives as a folder or as the
    // managed exe itself, which is not a device anything can mount here.
    // The launcher will then only be able to see the dashboard folder.
    XELOGW(
        "XNA direct: {} is not a container, so the launcher will only "
        "see its own folder",
        xe::path_to_utf8(path));
  }

  XELOGI("XNA direct: booting {} for game {}", xe::path_to_utf8(launcher),
         xe::path_to_utf8(path));

  // The launcher's own folder has to be mounted, and LAST.
  //
  // LaunchXexFile does not mount anything - it only turns its argument into
  // a GAME:\ path. Mounting is LaunchPath's job, and it does that in the
  // caller before reaching here. Delegating without mounting left game:
  // pointing at the package mounted above, so the loader asked the STFS
  // device for Xna_TitleLauncher.xex and answered C0000225.
  //
  // Mounting it second is also what hands game: and D: to the launcher:
  // MountPath re-points both at whatever it mounts last, and the running
  // module's folder is what game: has to mean. The package stays reachable
  // at \\Device\\Package_0.
  X_STATUS mounted = MountPath(launcher, "\\Device\\Harddisk0\\Partition1");
  if (XSUCCEEDED(mounted)) {
    XELOGI(
        "XNA direct: launcher folder at \\Device\\Harddisk0\\Partition1, "
        "game: and D: now resolve there");
  } else {
    XELOGE("XNA direct: could not mount the launcher folder {}",
           xe::path_to_utf8(launcher.parent_path()));
    return mounted;
  }

  // Tell the launcher which game, the way the dashboard does. dash.xex, for
  // a community game (content type 0x000E0000), fills 0x34 bytes and calls
  // XamLoaderSetLaunchData before launching the launcher:
  //   +0x00  be32  0xCAFEBABE
  //   +0x04  char  XCONTENT_DATA.file_name (42 chars, NUL at +0x2E)
  //   +0x30  be32  XCONTENT_DATA.device_id
  // The 4.0 launcher accepts exactly that size and opens the content by that
  // name. With no launch data it has no game and exits to XLNI_DASH_ARCADE.
  // The name resolves back to this package through the XNA library.
  {
    const std::string file_name = xe::path_to_utf8(path.filename());
    const uint32_t device_id =
        static_cast<uint32_t>(kernel::xam::DummyDeviceId::HDD);
    std::vector<uint8_t> launch_data(0x34, 0);
    xe::store_and_swap<uint32_t>(launch_data.data(), 0xCAFEBABE);
    std::memcpy(launch_data.data() + 4, file_name.data(),
                std::min<size_t>(file_name.size(), 42));
    xe::store_and_swap<uint32_t>(launch_data.data() + 0x30, device_id);
    auto xam =
        kernel_state_->GetKernelModule<kernel::xam::XamModule>("xam.xex");
    if (xam) {
      // The launcher relaunches itself with a record of its own - how the
      // game ended (0xDEADBEEF/0xDEADCAFE), or the content to run again
      // (0xCAFEBABE, larger forms, naming this package). Replacing that
      // with the dashboard's record started the game over instead.
      auto& loader_data = xam->loader_data();
      const auto& existing = loader_data.launch_data;
      // Only a record the launcher set in this process, just before asking
      // to be launched again. launch_data.bin survives a restart with the
      // last relaunch's record, and keeping that showed the old game's error
      // instead of starting the new launch.
      bool keep = false;
      if (loader_data.launch_data_set_by_title &&
          loader_data.prior_title_id == kernel::kXN_2002 &&
          existing.size() >= 8) {
        const uint32_t magic = xe::load_and_swap<uint32_t>(existing.data());
        if (magic == 0xDEADBEEF || magic == 0xDEADCAFE) {
          keep = true;
        } else if ((magic == 0xCAFEBABE || magic == 0xCAFED00D) &&
                   existing.size() >= 0x34) {
          const char* name = reinterpret_cast<const char*>(existing.data() + 4);
          keep = std::string(name, strnlen(name, 42)) == file_name;
        }
      }
      loader_data.launch_data_set_by_title = false;
      if (keep) {
        XELOGI(
            "XNA direct: the launcher relaunched itself; keeping its {} byte "
            "launch data ({:08X})",
            existing.size(), xe::load_and_swap<uint32_t>(existing.data()));
      } else {
        loader_data.launch_data = std::move(launch_data);
        XELOGI("XNA direct: launch data names content '{}' on device {}",
               file_name, device_id);
      }
    } else {
      XELOGE("XNA direct: no xam module to carry the launch data");
    }
  }

  // LaunchXexFile then loads it, and because this is a system title it
  // registers \\SystemRoot and brings up xam.xex - both of which the
  // launcher imports. Only the deployment type needs correcting after:
  // this is a download, not an installed title.
  X_STATUS result = LaunchXexFile(launcher);
  kernel_state_->deployment_type_ = XDeploymentType::kDownload;
  return result;
}

X_STATUS Emulator::LaunchDiscImage(const std::filesystem::path& path) {
  std::string module_path = FindLaunchModule();
  X_STATUS result = CompleteLaunch(path, module_path);

  if (result == X_STATUS_NOT_FOUND && !cvars::launch_module.empty()) {
    return LaunchDefaultModule(path);
  }
  kernel_state_->deployment_type_ = XDeploymentType::kOpticalDisc;
  return result;
}

X_STATUS Emulator::LaunchDiscArchive(const std::filesystem::path& path) {
  std::string module_path = FindLaunchModule();
  X_STATUS result = CompleteLaunch(path, module_path);

  if (result == X_STATUS_NOT_FOUND && !cvars::launch_module.empty()) {
    return LaunchDefaultModule(path);
  }
  kernel_state_->deployment_type_ = XDeploymentType::kOpticalDisc;
  return result;
}

X_STATUS Emulator::LaunchStfsContainer(const std::filesystem::path& path) {
  std::string module_path = FindLaunchModule();
  X_STATUS result = CompleteLaunch(path, module_path);

  if (result == X_STATUS_NOT_FOUND && !cvars::launch_module.empty()) {
    return LaunchDefaultModule(path);
  }
  kernel_state_->deployment_type_ = XDeploymentType::kDownload;
  return result;
}

X_STATUS Emulator::LaunchDefaultModule(const std::filesystem::path& path) {
  cvars::launch_module = "";
  std::string module_path = FindLaunchModule();
  X_STATUS result = CompleteLaunch(path, module_path);

  if (XSUCCEEDED(result)) {
    kernel_state_->deployment_type_ = XDeploymentType::kInstalledToHDD;
    auto title_id = kernel_state_->title_id();
    if (!kernel::IsSystemTitle(title_id)) {
      // Assumption that any loaded game is loaded as a disc.
      kernel_state_->deployment_type_ = XDeploymentType::kOpticalDisc;
    }
  }
  return result;
}

X_STATUS Emulator::DataMigration(const uint64_t xuid) {
  uint32_t failure_count = 0;
  const std::string xuid_string = fmt::format("{:016X}", xuid);
  const std::string common_xuid_string = fmt::format("{:016X}", 0);
  const std::filesystem::path path_to_profile_data =
      content_root_ / xuid_string / "FFFE07D1" / "00010000" / xuid_string;
  // Filter directories inside. First we need to find any content type
  // directories.
  // Savefiles must go to user specific directory
  // Everything else goes to common
  const auto titles_to_move = xe::filesystem::FilterByName(
      xe::filesystem::ListDirectories(content_root_),
      std::regex("[A-Fa-f0-9]{8}"));

  for (const auto& title : titles_to_move) {
    if (xe::path_to_utf8(title.name) == "FFFE07D1" ||
        xe::path_to_utf8(title.name) == "00000000") {
      // SKip any dashboard/profile related data that was previously installed
      continue;
    }

    const auto content_type_dirs = xe::filesystem::FilterByName(
        xe::filesystem::ListDirectories(title.path / title.name),
        std::regex("[A-Fa-f0-9]{8}"));

    for (const auto& content_type : content_type_dirs) {
      const std::string used_xuid =
          xe::path_to_utf8(content_type.name) == "00000001"
              ? xuid_string
              : common_xuid_string;

      const auto previous_path = content_root_ / title.name / content_type.name;
      const auto path = content_root_ / used_xuid / title.name;

      if (!std::filesystem::exists(path)) {
        std::filesystem::create_directories(path);
      }

      std::error_code ec;
      std::filesystem::rename(previous_path, path / content_type.name, ec);

      if (ec) {
        failure_count++;
        XELOGW("{}: Moving from: {} to: {} failed! Error message: {} ({:08X})",
               __func__, previous_path, path / content_type.name, ec.message(),
               ec.value());
      }
    }
    // Other directories:
    // Headers - Just copy everything to both common and xuid locations
    // profile - ?
    if (std::filesystem::exists(title.path / title.name / "Headers")) {
      const auto xuid_path =
          content_root_ / xuid_string / title.name / "Headers";

      std::filesystem::create_directories(xuid_path);

      std::error_code ec;
      // Copy to specific user
      std::filesystem::copy(title.path / title.name / "Headers", xuid_path,
                            std::filesystem::copy_options::recursive |
                                std::filesystem::copy_options::skip_existing,
                            ec);
      if (ec) {
        failure_count++;
        XELOGW("{}: Copying from: {} to: {} failed! Error message: {} ({:08X})",
               __func__, title.path / title.name / "Headers", xuid_path,
               ec.message(), ec.value());
      }

      const auto header_types =
          xe::filesystem::ListDirectories(title.path / title.name / "Headers");

      if (!(header_types.size() == 1 &&
            header_types.at(0).name == "00000001")) {
        const auto common_path =
            content_root_ / common_xuid_string / title.name / "Headers";

        std::filesystem::create_directories(common_path);

        // Copy to common, skip cases where only savefile header is available
        std::filesystem::copy(title.path / title.name / "Headers", common_path,
                              std::filesystem::copy_options::recursive |
                                  std::filesystem::copy_options::skip_existing,
                              ec);
        if (ec) {
          failure_count++;
          XELOGW(
              "{}: Copying from: {} to: {} failed! Error message: {} ({:08X})",
              __func__, title.path / title.name / "Headers", common_path,
              ec.message(), ec.value());
        }
      }

      if (!ec) {
        // Remove previous directory
        std::error_code ec;
        std::filesystem::remove_all(title.path / title.name / "Headers", ec);
      }
    }

    if (std::filesystem::exists(title.path / title.name / "profile")) {
      // Find directory with previous username. There should be only one!
      const auto old_profile_data =
          xe::filesystem::ListDirectories(title.path / title.name / "profile");

      xe::filesystem::FileInfo entry_to_copy = xe::filesystem::FileInfo();
      if (old_profile_data.size() != 1) {
        for (const auto& entry : old_profile_data) {
          if (entry.name == "User") {
            entry_to_copy = entry;
          }
        }
      } else {
        entry_to_copy = old_profile_data.front();
      }

      const auto path_from =
          title.path / title.name / "profile" / entry_to_copy.name;
      std::error_code ec;
      // Move files from inside to outside for convenience
      std::filesystem::rename(path_from, path_to_profile_data / title.name, ec);
      if (ec) {
        failure_count++;
        XELOGW("{}: Moving from: {} to: {} failed! Error message: {} ({:08X})",
               __func__, path_from, path_to_profile_data / title.name,
               ec.message(), ec.value());
      } else {
        std::error_code ec;
        std::filesystem::remove_all(title.path / title.name / "profile", ec);
      }
    }

    const auto remaining_file_list =
        xe::filesystem::ListDirectories(title.path / title.name);

    if (remaining_file_list.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(title.path / title.name, ec);
    }
  }

  std::string migration_status_message =
      fmt::format("Migration finished with {} {}.", failure_count,
                  failure_count == 1 ? "error" : "errors");

  if (failure_count) {
    migration_status_message.append(
        " For more information check nexia.log file.");
  }
  new xe::ui::HostNotificationWindow(imgui_drawer_, "Migration Status",
                                     migration_status_message, 0);
  return X_STATUS_SUCCESS;
}

X_STATUS Emulator::ProcessContentPackageHeader(
    const std::filesystem::path& path, ContentInstallEntry& installation_info) {
  installation_info.name_ = "Invalid Content Package!";
  installation_info.content_type_ = XContentType::kInvalid;
  installation_info.data_installation_path_ = xe::path_to_utf8(path.filename());

  auto package = kernel_state_->content_manager()->OpenPackage(path);
  if (!package) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_result_ = X_STATUS_INVALID_PARAMETER;
    installation_info.installation_error_message_ = "Cannot open package!";
    return X_STATUS_INVALID_PARAMETER;
  }

  const auto header = package->GetContainerHeader();

  if (!header || !header->content_header.is_magic_valid()) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_result_ = X_STATUS_INVALID_PARAMETER;
    installation_info.installation_error_message_ = "Invalid Package Type!";
    return X_STATUS_INVALID_PARAMETER;
  }

  // Always install savefiles to user signed to slot 0.
  const auto profile =
      kernel_state_->xam_state()->profile_manager()->GetProfile(
          static_cast<uint8_t>(0));

  uint64_t xuid = header->content_metadata.profile_id;
  if (header->content_metadata.content_type == XContentType::kSavedGame &&
      profile) {
    xuid = profile->xuid();
  }

  installation_info.filename_ = path.filename();
  installation_info.data_installation_path_ =
      content_root() /
      fmt::format(
          "{:016X}/{:08X}/{:08X}/", xuid,
          header->content_metadata.execution_info.title_id.get(),
          static_cast<uint32_t>(header->content_metadata.content_type.get()));

  installation_info.header_installation_path_ =
      content_root() /
      fmt::format(
          "{:016X}/{:08X}/Headers/{:08X}/{}.header", xuid,
          header->content_metadata.execution_info.title_id.get(),
          static_cast<uint32_t>(header->content_metadata.content_type.get()),
          path.filename());

  installation_info.name_ =
      xe::to_utf8(header->content_metadata.display_name(XLanguage::kEnglish));
  installation_info.name_.append(
      fmt::format(" (filename: {})", installation_info.filename_));

  installation_info.content_type_ =
      static_cast<XContentType>(header->content_metadata.content_type);
  installation_info.title_id_ =
      header->content_metadata.execution_info.title_id.get();
  installation_info.content_size_ = package->GetPackageSize();
  installation_info.xuid_ = xuid;
  installation_info.installation_state_ = InstallState::pending;

  installation_info.icon_ = imgui_drawer_->LoadImGuiIcon(
      std::span<const uint8_t>(header->content_metadata.title_thumbnail,
                               header->content_metadata.title_thumbnail_size));

  return X_STATUS_SUCCESS;
}

X_STATUS Emulator::InstallContentPackage(
    const std::filesystem::path& path, ContentInstallEntry& installation_info) {
  installation_info.installation_state_ = InstallState::preparing;

  // An XBLIG is a GAME, not content belonging to one. It declares itself as
  // kMarketplaceContent owned by the XNA Indie Player, which would otherwise
  // extract it into that title's content tree - where it is neither launchable
  // nor anything the guest looks for. The library is its home, kept as the
  // container the launcher mounts.
  {
    kernel::xna::XnaPackageInfo xna_info;
    if (kernel::xna::IsXnaPackage(path, &xna_info)) {
      std::error_code ec;
      const auto library = storage_root() / "xna_library";
      std::filesystem::create_directories(library, ec);
      const auto destination = library / path.filename();
      kernel::xam::BeginContentChange(kernel::kXN_2002);
      std::filesystem::copy_file(
          path, destination, std::filesystem::copy_options::overwrite_existing,
          ec);
      if (ec) {
        installation_info.installation_state_ = InstallState::failed;
        installation_info.installation_error_message_ = ec.message();
        installation_info.installation_result_ = X_STATUS_ACCESS_DENIED;
        XELOGE("Could not install XNA package {}: {}", xe::path_to_utf8(path),
               ec.message());
        return X_STATUS_ACCESS_DENIED;
      }
      XELOGI("Installed XNA title {} to {}", xna_info.display_name,
             xe::path_to_utf8(destination));
      kernel::xam::EndContentChange(kernel::kXN_2002, "XNA title installed");
      installation_info.installation_state_ = InstallState::installed;
      installation_info.installation_result_ = X_STATUS_SUCCESS;
      return X_STATUS_SUCCESS;
    }
  }

  auto package =
      kernel_state_->content_manager()->OpenAndMountPackage(path, "");

  if (!package) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ =
        "Device initialization failed!";
    installation_info.installation_result_ = X_STATUS_ACCESS_DENIED;
    XELOGE("Failed to initialize device");
    return X_STATUS_INVALID_PARAMETER;
  }

  // A title update may not be installed under the title it belongs to - that
  // one holds its update open and resolves content through it, so the files
  // would be swapped out from under the guest. An update for a DIFFERENT title
  // touches nothing the running one is using.
  if (installation_info.content_type_ == XContentType::kInstaller &&
      is_title_open() && installation_info.title_id_ == title_id()) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ =
        "Close the game before installing its title update.";
    installation_info.installation_result_ = X_STATUS_ACCESS_DENIED;
    XELOGE(
        "Refusing to install a title update for {:08X} while that title is "
        "running",
        installation_info.title_id_);
    kernel_state_->content_manager()->CloseContentByDeviceName(
        package->GetDevicePath());
    return X_STATUS_ACCESS_DENIED;
  }

  // DLC and saves live inside a title update's own Content folder, not in the
  // global tree - that is where ContentManager resolves them from. Without
  // this redirect an installed add-on lands somewhere the guest never looks.
  std::filesystem::path installation_dir =
      installation_info.data_installation_path_;

  std::filesystem::path header_path =
      installation_info.header_installation_path_;

  if (!installation_info.target_update_id_.empty() &&
      installation_info.content_type_ != XContentType::kInstaller &&
      installation_info.content_type_ != XContentType::kSUStoragePack &&
      installation_info.content_type_ != XContentType::kProfile &&
      installation_info.content_type_ != XContentType::kAvatarItem &&
      installation_info.title_id_ != kernel::kDashboardID &&
      title_update_manager_) {
    // Marketplace content is shared across profiles, so it is keyed under
    // xuid 0 - match ContentManager::ResolvePackagePath exactly or the
    // install and the lookup disagree.
    const uint64_t used_xuid =
        (installation_info.content_type_ == XContentType::kMarketplaceContent)
            ? 0
            : installation_info.xuid_;

    const auto tu_content = title_update_manager_->GetContentRoot(
        installation_info.title_id_, installation_info.target_update_id_,
        used_xuid);

    if (!tu_content.empty()) {
      const auto type_str = fmt::format(
          "{:08X}", static_cast<uint32_t>(installation_info.content_type_));
      std::filesystem::path header_name = installation_info.filename_;
      header_name += ".header";

      installation_dir = tu_content / type_str;
      header_path = tu_content / "Headers" / type_str / header_name;
    }
  }

  if (!std::filesystem::exists(content_root())) {
    const std::error_code ec = xe::filesystem::CreateFolder(content_root());
    if (ec) {
      installation_info.installation_state_ = InstallState::failed;
      installation_info.installation_error_message_ = ec.message();
      installation_info.installation_result_ = X_STATUS_ACCESS_DENIED;
      kernel_state_->content_manager()->CloseContentByDeviceName(
          package->GetDevicePath());
      return X_STATUS_ACCESS_DENIED;
    }
  }

  const auto disk_space = std::filesystem::space(content_root());
  if (disk_space.available < installation_info.content_size_ * 1.1f) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ = "Insufficient disk space!";
    installation_info.installation_result_ = X_STATUS_DISK_FULL;
    kernel_state_->content_manager()->CloseContentByDeviceName(
        package->GetDevicePath());
    return X_STATUS_DISK_FULL;
  }

  if (std::filesystem::exists(installation_dir)) {
    // TODO(Gliniak): Popup
    // Do you want to overwrite already existing data?
  } else {
    std::error_code error_code = xe::filesystem::CreateFolder(installation_dir);
    if (error_code) {
      installation_info.installation_state_ = InstallState::failed;
      installation_info.installation_error_message_ =
          "Cannot Create Content Directory!";
      installation_info.installation_result_ = error_code.value();
      kernel_state_->content_manager()->CloseContentByDeviceName(
          package->GetDevicePath());
      return error_code.value();
    }
  }

  installation_info.installation_state_ = InstallState::installing;

  // A title update stays extracted with its header beside it: the update
  // library imports it as a folder, reads default.xexp from it and mounts it as
  // a host path. Everything else read-only is kept as the container.
  const bool extract_title_update =
      installation_info.content_type_ == XContentType::kInstaller;

  kernel::xam::BeginContentChange(installation_info.title_id_);
  X_STATUS error_code = kernel_state_->content_manager()->InstallContentPackage(
      package, installation_dir / installation_info.filename_, header_path,
      installation_info.currently_installed_size_, extract_title_update);

  if (error_code == X_ERROR_SUCCESS && extract_title_update) {
    // force_extract skips the header, which the library moves with the update.
    kernel::xam::ContentManager::ExtractContentHeader(
        header_path, *package->GetContainerHeader());
  }

  if (error_code != X_ERROR_SUCCESS) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ =
        "Cannot install package file!";
    installation_info.installation_result_ = error_code;
  } else {
    installation_info.installation_state_ = InstallState::installed;
    installation_info.currently_installed_size_ =
        installation_info.content_size_;
  }

  kernel_state()->BroadcastNotification(kXNotificationLiveContentInstalled, 0);

  kernel_state_->content_manager()->CloseContentByDeviceName(
      package->GetDevicePath());
  kernel::xam::EndContentChange(installation_info.title_id_,
                                "content installed");

  if (installation_info.content_type_ == XContentType::kProfile) {
    kernel_state_->xam_state()->profile_manager()->ReloadProfiles();
  }

  // Title updates are moved into the per-title library and (by default) linked
  // active, so the user can name and swap between them.
  if (error_code == X_ERROR_SUCCESS &&
      installation_info.content_type_ == XContentType::kInstaller &&
      title_update_manager_) {
    title_update_manager_->ImportFromContent(
        installation_info.title_id_,
        xe::path_to_utf8(installation_info.filename_),
        /*auto_activate=*/true, installation_info.title_update_name_);

    // Only now is the update actually listable: the move into the per-title
    // library and the manifest write both happened inside that call, and
    // installation_state_ was already `installed` before it ran. A dialog that
    // reloads its update list on the state alone still sees the old list.
    installation_info.library_import_done_ = true;
  }

  return error_code;
}

X_STATUS Emulator::ExtractContentPackage(
    const std::filesystem::path& path, ContentInstallEntry& installation_info) {
  installation_info.installation_state_ = InstallState::preparing;

  auto package =
      kernel_state_->content_manager()->OpenAndMountPackage(path, "");

  if (!package) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ = "Cannot mount package!";
    return X_STATUS_INVALID_PARAMETER;
  }

  const auto disk_space =
      std::filesystem::space(installation_info.data_installation_path_);
  if (disk_space.available < installation_info.content_size_ * 1.1f) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ = "Insufficient disk space!";
    installation_info.installation_result_ = X_STATUS_DISK_FULL;
    kernel_state_->content_manager()->CloseContentByDeviceName(
        package->GetDevicePath());
    return X_STATUS_DISK_FULL;
  }

  installation_info.installation_state_ = InstallState::installing;

  X_STATUS error_code = kernel_state_->content_manager()->InstallContentPackage(
      package,
      installation_info.data_installation_path_ / installation_info.filename_,
      installation_info.header_installation_path_,
      installation_info.currently_installed_size_, true);

  installation_info.installation_result_ = error_code;
  installation_info.installation_state_ = error_code == X_STATUS_SUCCESS
                                              ? InstallState::installed
                                              : InstallState::failed;

  if (installation_info.currently_installed_size_ < package->GetPackageSize() &&
      error_code == X_STATUS_SUCCESS) {
    installation_info.currently_installed_size_ = package->GetPackageSize();
  }

  kernel_state_->content_manager()->CloseContentByDeviceName(
      package->GetDevicePath());

  return error_code;
}

X_STATUS Emulator::ExtractZarchivePackage(
    const std::filesystem::path& path,
    const std::filesystem::path& extract_dir) {
  std::unique_ptr<vfs::Device> device =
      std::make_unique<vfs::DiscZarchiveDevice>("", path);
  if (!device->Initialize()) {
    XELOGE("Failed to initialize device");
    return X_STATUS_INVALID_PARAMETER;
  }

  if (std::filesystem::exists(extract_dir)) {
    // TODO(Gliniak): Popup
    // Do you want to overwrite already existing data?
  } else {
    std::error_code error_code;
    std::filesystem::create_directories(extract_dir, error_code);
    if (error_code) {
      return error_code.value();
    }
  }

  uint64_t progress = 0;
  return vfs::VirtualFileSystem::ExtractDeviceFiles(device.get(), extract_dir,
                                                    progress);
}

X_STATUS Emulator::CreateZarchivePackage(
    const std::filesystem::path& inputDirectory,
    const std::filesystem::path& outputFile) {
  std::vector<uint8_t> buffer;
  buffer.resize(64 * 1024);

  std::error_code ec;
  PackContext packContext;
  packContext.outputFilePath = outputFile;

  ZArchiveWriter zWriter(
      [](int32_t partIndex, void* ctx) {
        PackContext* packContext = reinterpret_cast<PackContext*>(ctx);
        packContext->currentOutputFile =
            std::ofstream(packContext->outputFilePath, std::ios::binary);

        if (!packContext->currentOutputFile.is_open()) {
          XELOGI("Failed to create output file: {}\n",
                 packContext->outputFilePath);
          packContext->hasError = true;
        }
      },
      [](const void* data, size_t length, void* ctx) {
        PackContext* packContext = reinterpret_cast<PackContext*>(ctx);
        packContext->currentOutputFile.write(
            reinterpret_cast<const char*>(data), length);
      },
      &packContext);

  if (packContext.hasError) {
    return X_STATUS_UNSUCCESSFUL;
  }

  for (auto const& dirEntry :
       std::filesystem::recursive_directory_iterator(inputDirectory)) {
    std::filesystem::path pathEntry =
        std::filesystem::relative(dirEntry.path(), inputDirectory, ec);

    if (ec) {
      XELOGI("Failed to get relative path {}\n", dirEntry.path());
      return X_STATUS_UNSUCCESSFUL;
    }

    const std::u8string archive_path_u8 = pathEntry.generic_u8string();
    const std::string archive_path(archive_path_u8.cbegin(),
                                   archive_path_u8.cend());

    if (dirEntry.is_directory()) {
      if (!zWriter.MakeDir(archive_path.c_str(), false)) {
        XELOGI("Failed to create directory {}\n", pathEntry);
        return X_STATUS_UNSUCCESSFUL;
      }
    } else if (dirEntry.is_regular_file()) {
      // Don't pack itself to prevent infinite packing.
      if (dirEntry == outputFile) {
        continue;
      }

      XELOGI("Adding file: {}\n", pathEntry);

      if (!zWriter.StartNewFile(archive_path.c_str())) {
        XELOGI("Failed to create archive file {}\n", pathEntry);
        return X_STATUS_UNSUCCESSFUL;
      }

      std::filesystem::path file_to_pack_path = inputDirectory / pathEntry;
      FILE* file = xe::filesystem::OpenFile(file_to_pack_path, "rb");

      if (!file) {
        XELOGI("Failed to open input file {}\n", pathEntry);
        return X_STATUS_UNSUCCESSFUL;
      }

      const uint64_t file_size = std::filesystem::file_size(file_to_pack_path);
      uint64_t total_bytes_read = 0;

      while (total_bytes_read < file_size) {
        uint64_t bytes_read = fread(buffer.data(), 1, buffer.size(), file);

        total_bytes_read += bytes_read;

        zWriter.AppendData(buffer.data(), bytes_read);
      }

      fclose(file);
    }

    if (packContext.hasError) {
      return X_STATUS_UNSUCCESSFUL;
    }
  }

  zWriter.Finalize();

  return X_STATUS_SUCCESS;
}

void Emulator::DumpXLast() {
  if (game_info_database_) {
    if (game_info_database_->GetXLast()) {
      const std::string title_ver =
          title_version().empty() ? "" : " - " + title_version();
      const std::string filename =
          fmt::format("{:08X}{}.xml", title_id(), title_ver);

      game_info_database_->GetXLast()->Dump(storage_root() / filename);
    } else {
      XELOGI("XLast data not found");
    }
  }
}

void Emulator::Pause() {
  if (paused_) {
    return;
  }
  paused_ = true;

  // Don't hold the lock on this (so any waits follow through)
  graphics_system_->Pause();
  audio_system_->Pause();

  auto lock = global_critical_region::AcquireDirect();
  auto threads =
      kernel_state()->object_table()->GetObjectsByType<kernel::XThread>(
          kernel::XObject::Type::Thread);
  auto current_thread = kernel::XThread::IsInThread()
                            ? kernel::XThread::GetCurrentThread()
                            : nullptr;
  for (auto thread : threads) {
    // Don't pause ourself or host threads.
    if (thread == current_thread || !thread->can_debugger_suspend()) {
      continue;
    }

    if (thread->is_running()) {
      processor()->SuspendThreadSafely(thread->thread());
    }
  }

  XELOGD("! EMULATOR PAUSED !");
}

void Emulator::Resume() {
  if (!paused_) {
    return;
  }
  paused_ = false;
  XELOGD("! EMULATOR RESUMED !");

  graphics_system_->Resume();
  audio_system_->Resume();

  auto threads =
      kernel_state()->object_table()->GetObjectsByType<kernel::XThread>(
          kernel::XObject::Type::Thread);
  for (auto thread : threads) {
    if (!thread->can_debugger_suspend()) {
      // Don't pause host threads.
      continue;
    }

    // SAME CONDITION AS Pause(). This read !is_running(), the exact inverse of
    // what Pause() suspends, so every thread it froze was skipped here and the
    // emulator never came back from a pause. Threads parked by TerminateTitle
    // are cleared of running_ before they are abandoned, so they stay parked.
    if (thread->is_running()) {
      thread->thread()->Resume(nullptr);
    }
  }
}

bool Emulator::SaveToFile(const std::filesystem::path& path) {
  Pause();

  filesystem::CreateEmptyFile(path);
  auto map = MappedMemory::Open(path, MappedMemory::Mode::kReadWrite, 0, 2_GiB);
  if (!map) {
    return false;
  }

  // Save the emulator state to a file
  ByteStream stream(map->data(), map->size());
  stream.Write(kEmulatorSaveSignature);
  stream.Write(title_id_.has_value());
  if (title_id_.has_value()) {
    stream.Write(title_id_.value());
  }

  // It's important we don't hold the global lock here! XThreads need to step
  // forward (possibly through guarded regions) without worry!
  processor_->Save(&stream);
  graphics_system_->Save(&stream);
  audio_system_->Save(&stream);
  kernel_state_->Save(&stream);
  memory_->Save(&stream);
  map->Close(stream.offset());

  Resume();
  return true;
}

bool Emulator::RestoreFromFile(const std::filesystem::path& path) {
  // Restore the emulator state from a file
  auto map = MappedMemory::Open(path, MappedMemory::Mode::kReadWrite);
  if (!map) {
    return false;
  }

  restoring_ = true;

  // Terminate any loaded titles.
  Pause();
  kernel_state_->TerminateTitle();

  auto lock = global_critical_region::AcquireDirect();
  ByteStream stream(map->data(), map->size());
  if (stream.Read<uint32_t>() != kEmulatorSaveSignature) {
    return false;
  }

  auto has_title_id = stream.Read<bool>();
  std::optional<uint32_t> title_id;
  if (!has_title_id) {
    title_id = {};
  } else {
    title_id = stream.Read<uint32_t>();
  }
  if (title_id_.has_value() != title_id.has_value() ||
      title_id_.value() != title_id.value()) {
    // Swapping between titles is unsupported at the moment.
    assert_always();
    return false;
  }

  if (!processor_->Restore(&stream)) {
    XELOGE("Could not restore processor!");
    return false;
  }
  if (!graphics_system_->Restore(&stream)) {
    XELOGE("Could not restore graphics system!");
    return false;
  }
  if (!audio_system_->Restore(&stream)) {
    XELOGE("Could not restore audio system!");
    return false;
  }
  if (!kernel_state_->Restore(&stream)) {
    XELOGE("Could not restore kernel state!");
    return false;
  }
  if (!memory_->Restore(&stream)) {
    XELOGE("Could not restore memory!");
    return false;
  }

  // Update the main thread.
  auto threads =
      kernel_state_->object_table()->GetObjectsByType<kernel::XThread>();
  for (auto thread : threads) {
    if (thread->main_thread()) {
      main_thread_ = thread;
      break;
    }
  }

  Resume();

  restore_fence_.Signal();
  restoring_ = false;

  return true;
}

const std::filesystem::path Emulator::GetNewDiscPath(
    std::string window_message) {
  // GTK only allows widgets to be built on the UI thread, and XamSwapDisc
  // calls this from a guest thread.
  ui::Window* window = display_window();
  if (window && !window->app_context().IsInUIThread()) {
    std::filesystem::path path;
    if (!window->app_context().CallInUIThreadSynchronous(
            [this, &window_message, &path]() {
              path = ShowDiscPicker(window_message);
            })) {
      return std::filesystem::path();
    }
    return path;
  }
  return ShowDiscPicker(window_message);
}

const std::filesystem::path Emulator::ShowDiscPicker(
    std::string window_message) {
  std::filesystem::path path = "";

  auto file_picker = xe::ui::FilePicker::Create();
  file_picker->set_mode(ui::FilePicker::Mode::kOpen);
  file_picker->set_type(ui::FilePicker::Type::kFile);
  file_picker->set_multi_selection(false);
  file_picker->set_title(!window_message.empty() ? window_message
                                                 : "Select Content Package");
  file_picker->set_extensions({
      {"Supported Files", "*.iso;*.xex;*.xcp;*.*"},
      {"Disc Image (*.iso)", "*.iso"},
      {"Xbox Executable (*.xex)", "*.xex"},
      {"All Files (*.*)", "*.*"},
  });

  if (file_picker->Show()) {
    auto selected_files = file_picker->selected_files();
    if (!selected_files.empty()) {
      path = selected_files[0];
    }
  }
  return path;
}

static constexpr std::string_view kDiscDevicePath = "\\Device\\Cdrom0";

// The title id in the disc's default.xex header, 0 when it has none.
static uint32_t ReadDiscTitleId(vfs::Device* device,
                                uint32_t* disc_number = nullptr,
                                std::array<uint8_t, 16>* media_id = nullptr,
                                bool* has_media_id = nullptr) {
  if (disc_number) {
    *disc_number = 0;
  }
  if (has_media_id) {
    *has_media_id = false;
  }
  vfs::Entry* entry = device->ResolvePath("default.xex");
  if (!entry) {
    return 0;
  }
  vfs::File* file = nullptr;
  if (entry->Open(vfs::FileAccess::kFileReadData, &file) != X_STATUS_SUCCESS ||
      !file) {
    return 0;
  }
  uint32_t title_id = 0;
  std::vector<uint8_t> header(sizeof(xex2_header));
  size_t read = 0;
  if (XSUCCEEDED(file->ReadSync(header, 0, &read)) && read == header.size() &&
      reinterpret_cast<const xex2_header*>(header.data())->magic ==
          xe::cpu::kXEX2Signature) {
    const uint32_t header_size =
        reinterpret_cast<const xex2_header*>(header.data())->header_size;
    if (header_size >= sizeof(xex2_header) && header_size <= 0x100000) {
      header.resize(header_size);
      if (XSUCCEEDED(file->ReadSync(header, 0, &read)) &&
          read == header.size()) {
        xex2_opt_execution_info* exec = nullptr;
        if (cpu::XexModule::GetOptHeader(
                reinterpret_cast<const xex2_header*>(header.data()),
                XEX_HEADER_EXECUTION_INFO, &exec) &&
            exec) {
          title_id = exec->title_id;
          if (disc_number) {
            *disc_number = exec->disc_number;
          }
        }
        const uint32_t security_offset =
            reinterpret_cast<const xex2_header*>(header.data())
                ->security_offset;
        if (media_id && has_media_id &&
            uint64_t(security_offset) +
                    offsetof(xex2_security_info, xgd2_media_id) +
                    media_id->size() <=
                header.size()) {
          const auto* security = reinterpret_cast<const xex2_security_info*>(
              header.data() + security_offset);
          std::memcpy(media_id->data(), security->xgd2_media_id,
                      media_id->size());
          *has_media_id = true;
        }
      }
    }
  }
  file->Destroy();
  return title_id;
}

// The title image a disc's default.xex carries: image 0x8000 of the SPA it
// keeps as a resource named after its title id. Resources live inside the
// encrypted, compressed image, so the image is decoded - into a host buffer,
// never guest memory: a game's 0x82000000 is the same host bytes as the
// dashboard's 0x92000000, and decoding it there crashed the dashboard.
std::vector<uint8_t> Emulator::ReadDiscTitleImage(vfs::Device* device,
                                                  uint32_t title_id) {
  std::vector<uint8_t> image;
  if (!title_id) {
    return image;
  }
  vfs::Entry* entry = device->ResolvePath("default.xex");
  vfs::File* file = nullptr;
  if (!entry ||
      entry->Open(vfs::FileAccess::kFileReadData, &file) != X_STATUS_SUCCESS ||
      !file) {
    return image;
  }
  std::vector<uint8_t> xex(static_cast<size_t>(entry->size()));
  size_t read = 0;
  const bool read_ok = XSUCCEEDED(file->ReadSync(xex, 0, &read)) &&
                       read == xex.size() && read >= sizeof(xex2_header);
  file->Destroy();
  if (!read_ok) {
    return image;
  }
  const auto* header = reinterpret_cast<const xex2_header*>(xex.data());
  if (header->magic != xe::cpu::kXEX2Signature) {
    return image;
  }

  cpu::XexModule module(processor_.get(), kernel_state_.get());
  std::vector<uint8_t> decoded;
  if (!module.LoadImageToHost(xex.data(), xex.size(), &decoded)) {
    XELOGE("Disc tray: {:08X}'s default.xex could not be decoded", title_id);
    return image;
  }
  const uint32_t base = module.base_address();
  xex2_opt_resource_info* resources = nullptr;
  const std::string name = fmt::format("{:08X}", title_id);
  if (module.GetOptHeader(XEX_HEADER_RESOURCE_INFO, &resources) && resources) {
    const uint32_t count = (resources->size - 4) / sizeof(xex2_resource);
    for (uint32_t i = 0; i < count; ++i) {
      const auto& resource = resources->resources[i];
      if (!utf8::equal_z(name, std::string_view(resource.name, 8))) {
        continue;
      }
      // Resource addresses are guest addresses inside the image.
      const uint32_t offset = resource.address - base;
      if (resource.address < base || offset > decoded.size() ||
          resource.size > decoded.size() - offset) {
        break;
      }
      std::vector<uint8_t> spa(decoded.begin() + offset,
                               decoded.begin() + offset + resource.size);
      const kernel::xam::SpaInfo info(spa);
      const auto icon = info.title_icon();
      image.assign(icon.begin(), icon.end());
      break;
    }
  }
  XELOGI("Disc tray: {:08X} title image {} byte(s)", title_id, image.size());
  return image;
}

bool Emulator::GetInsertedDiscImage(uint32_t title_id,
                                    std::vector<uint8_t>* png) {
  std::lock_guard<std::mutex> lock(inserted_disc_mutex_);
  if (inserted_disc_path_.empty() || inserted_disc_title_id_ != title_id ||
      inserted_disc_image_.empty()) {
    return false;
  }
  *png = inserted_disc_image_;
  return true;
}

void Emulator::OpenDiscTray() {
  auto* smc = kernel_state_->smc();
  // A title that booted from a disc runs off \Device\Cdrom0, and taking the
  // disc out would pull its files from under it. Its tray only changes state.
  if (kernel_state_->deployment_type_ == XDeploymentType::kOpticalDisc) {
    smc->SetTrayState(X_DVD_TRAY_STATE::OPEN);
    return;
  }

  bool had_disc = false;
  {
    std::lock_guard<std::mutex> lock(inserted_disc_mutex_);
    had_disc = !inserted_disc_path_.empty();
    inserted_disc_path_.clear();
    inserted_disc_title_id_ = 0;
    inserted_disc_image_.clear();
    inserted_disc_has_media_id_ = false;
  }
  if (had_disc) {
    file_system_->UnregisterDevice(kDiscDevicePath);
    XELOGI("Disc tray: disc ejected");
  }
  smc->SetTrayState(X_DVD_TRAY_STATE::OPEN);
  if (had_disc) {
    return;
  }

  ui::Window* window = display_window();
  if (!window || disc_picker_open_.exchange(true)) {
    return;
  }
  // Not synchronous: the guest thread that opened the tray is the
  // dashboard's, and it has to keep running while the picker is up.
  window->app_context().CallInUIThread([this]() {
    const std::filesystem::path path = ShowDiscPicker("Insert a disc");
    disc_picker_open_ = false;
    // Cancelled: the tray stays open and empty, as it would on a console.
    if (!path.empty()) {
      InsertDisc(path);
    }
  });
}

void Emulator::CloseDiscTray() {
  kernel_state_->smc()->SetTrayState(X_DVD_TRAY_STATE::CLOSED);
}

bool Emulator::InsertDisc(const std::filesystem::path& path) {
  // Not MountPath: that re-points game: and D: at what it mounts, and the
  // dashboard runs from game:.
  auto device = CreateVfsDevice(path, kDiscDevicePath);
  if (!device || !device->Initialize()) {
    XELOGE("Disc tray: {} is not a disc image this can mount",
           xe::path_to_utf8(path));
    return false;
  }
  std::array<uint8_t, 16> media_id = {};
  bool has_media_id = false;
  uint32_t title_id =
      ReadDiscTitleId(device.get(), nullptr, &media_id, &has_media_id);
  std::vector<uint8_t> title_image = ReadDiscTitleImage(device.get(), title_id);
  if (!title_id) {
    if (auto info = ReadDiscXbeInfo(device.get(), "default.xbe")) {
      title_id = info->title_id;
      if (!info->image_rgba.empty()) {
        title_image = kernel::xna::avatar::EncodePng(
            info->image_width, info->image_height, info->image_rgba);
      }
      XELOGI("Disc tray: original Xbox {:08X} title image {} byte(s)", title_id,
             title_image.size());
    }
  }
  file_system_->UnregisterDevice(kDiscDevicePath);
  if (!file_system_->RegisterDevice(std::move(device))) {
    XELOGE("Disc tray: could not register {} at {}", xe::path_to_utf8(path),
           kDiscDevicePath);
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(inserted_disc_mutex_);
    inserted_disc_path_ = path;
    inserted_disc_title_id_ = title_id;
    inserted_disc_image_ = std::move(title_image);
    inserted_disc_media_id_ = media_id;
    inserted_disc_has_media_id_ = has_media_id;
  }
  XELOGI("Disc tray: inserted {} (title {:08X})", xe::path_to_utf8(path),
         title_id);
  // Closing is what makes the dashboard look for a disc.
  kernel_state_->smc()->SetTrayState(X_DVD_TRAY_STATE::CLOSED);
  return true;
}

bool Emulator::GetInsertedDiscMediaId(uint8_t* media_id) {
  std::lock_guard<std::mutex> lock(inserted_disc_mutex_);
  if (inserted_disc_path_.empty() || !inserted_disc_has_media_id_) {
    return false;
  }
  std::memcpy(media_id, inserted_disc_media_id_.data(),
              inserted_disc_media_id_.size());
  return true;
}

bool Emulator::GetInsertedDisc(std::filesystem::path* path,
                               uint32_t* title_id) {
  std::lock_guard<std::mutex> lock(inserted_disc_mutex_);
  if (inserted_disc_path_.empty()) {
    return false;
  }
  if (path) {
    *path = inserted_disc_path_;
  }
  if (title_id) {
    *title_id = inserted_disc_title_id_;
  }
  return true;
}

static bool NameSaysDisc(const std::filesystem::path& path,
                         uint32_t disc_number) {
  const std::string name = xe::utf8::lower_ascii(xe::path_to_utf8(path.stem()));
  for (size_t at = name.find("disc"); at != std::string::npos;
       at = name.find("disc", at + 4)) {
    size_t digits = at + 4;
    while (
        digits < name.size() &&
        (name[digits] == ' ' || name[digits] == '_' || name[digits] == '-')) {
      ++digits;
    }
    uint32_t value = 0;
    size_t end = digits;
    while (end < name.size() && std::isdigit(uint8_t(name[end]))) {
      value = value * 10 + uint32_t(name[end] - '0');
      ++end;
    }
    if (end != digits && value == disc_number) {
      return true;
    }
  }
  return false;
}

std::filesystem::path Emulator::FindSwapDisc(uint32_t title_id,
                                             uint32_t disc_number) {
  std::filesystem::path current;
  if (vfs::Entry* root = file_system_->ResolvePath("game:\\")) {
    if (auto* disc = dynamic_cast<vfs::DiscImageDevice*>(root->device())) {
      current = disc->host_path();
    }
  }
  if (current.empty()) {
    GetInsertedDisc(&current, nullptr);
  }
  if (current.empty() || !current.has_parent_path()) {
    return {};
  }

  std::error_code ec;
  for (const auto& item :
       std::filesystem::directory_iterator(current.parent_path(), ec)) {
    if (!item.is_regular_file(ec) || item.path() == current ||
        !NameSaysDisc(item.path(), disc_number)) {
      continue;
    }
    auto device = std::make_unique<vfs::DiscImageDevice>("", item.path());
    if (!device->Initialize()) {
      continue;
    }
    uint32_t found_disc = 0;
    if (ReadDiscTitleId(device.get(), &found_disc) == title_id &&
        found_disc == disc_number) {
      return item.path();
    }
  }
  return {};
}

#if XE_PLATFORM_WIN32 == 1
// The exe is relocated by ASLR, so a bare host address names nothing. As
// module+RVA it goes straight into dbh beside the PDB.
static std::string DescribeHostAddress(uint64_t address) {
  HMODULE module = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(address), &module)) {
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    std::string name = xe::path_to_utf8(
        std::filesystem::path(std::wstring(path, length)).filename());
    return fmt::format("{}+0x{:X}", name,
                       address - reinterpret_cast<uint64_t>(module));
  }
  return fmt::format("0x{:016X}", address);
}

// Unwinds the faulting host stack from the exception's own context, which is
// the only stack that says which host function did it.
static std::string DescribeHostStack(const HostThreadContext& host) {
  CONTEXT context = {};
  context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
  context.Rip = host.rip;
  std::memcpy(&context.Rax, host.int_registers, sizeof(host.int_registers));
  std::string stack;
  for (int i = 0; i < 24 && context.Rip; ++i) {
    stack += fmt::format("  {}\n", DescribeHostAddress(context.Rip));
    DWORD64 image_base = 0;
    auto entry = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr);
    if (!entry) {
      // A leaf has no unwind data; only the faulting frame can be one.
      if (i) {
        break;
      }
      context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
      context.Rsp += 8;
      continue;
    }
    void* handler_data = nullptr;
    DWORD64 establisher = 0;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, entry,
                     &context, &handler_data, &establisher, nullptr);
  }
  return stack;
}

static std::string DescribeRawHostStack(const HostThreadContext& host,
                                        cpu::backend::CodeCache* code_cache) {
  constexpr uint64_t kBytesBelow = 0x40;
  constexpr uint64_t kBytesAbove = 0x1000;
  static constexpr const char* kNames[] = {
      "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
      "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
  std::string text = "Host registers:\n";
  for (size_t i = 0; i < 16; ++i) {
    text +=
        fmt::format("  {:<3} = {:016X}\n", kNames[i], host.int_registers[i]);
  }
  text += "Raw host stack:\n";
  const uint64_t stack_pointer = host.rsp & ~uint64_t(7);
  MEMORY_BASIC_INFORMATION region = {};
  if (!VirtualQuery(reinterpret_cast<const void*>(stack_pointer), &region,
                    sizeof(region)) ||
      region.State != MEM_COMMIT ||
      (region.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
    return text + "  (rsp does not point at readable memory)\n";
  }
  const uint64_t region_start = reinterpret_cast<uint64_t>(region.BaseAddress);
  const uint64_t start = std::max(region_start, stack_pointer - kBytesBelow);
  const uint64_t end = std::min(region_start + uint64_t(region.RegionSize),
                                stack_pointer + kBytesAbove);
  const uint64_t code_base = code_cache->execute_base_address();
  const uint64_t code_end = code_base + code_cache->total_size();
  for (uint64_t at = start; at + 8 <= end; at += 8) {
    const uint64_t value = *reinterpret_cast<const uint64_t*>(at);
    const int64_t offset = int64_t(at - stack_pointer);
    std::string name;
    if (value >= code_base && value < code_end) {
      if (auto* function = code_cache->LookupFunction(value)) {
        name = fmt::format("guest {:08X} in function {:08X}",
                           function->MapMachineCodeToGuestAddress(value),
                           function->address());
      } else {
        name = "translator helper";
      }
    } else if (value >> 32) {
      const std::string described = DescribeHostAddress(value);
      if (described.find('+') != std::string::npos) {
        name = described;
      }
    }
    if (name.empty() && offset >= 0x40) {
      continue;
    }
    text += fmt::format("  rsp{:+05X}: {:016X} {}\n", offset, value, name);
  }
  return text;
}
#endif  // XE_PLATFORM_WIN32

bool Emulator::ExceptionCallbackThunk(Exception* ex, void* data) {
  return reinterpret_cast<Emulator*>(data)->ExceptionCallback(ex);
}

bool Emulator::ExceptionCallback(Exception* ex) {
  // A single step is a hardware data breakpoint (guest_write_watch), not a
  // fault. Claiming it here would dump it as a crash and kill the title on the
  // first watched write - and the dump would have no access violation line,
  // because there was no access violation.
  if (ex->code() == Exception::Code::kSingleStep) {
    return false;
  }

  // Check to see if the exception occurred in guest code.
  auto code_cache = processor()->backend()->code_cache();
  auto code_base = code_cache->execute_base_address();
  auto code_end = code_base + code_cache->total_size();

  if (!processor()->is_debugger_attached() && debugging::IsDebuggerAttached()) {
    // If Xenia's debugger isn't attached but another one is, pass it to that
    // debugger.
    return false;
  } else if (processor()->is_debugger_attached()) {
    // Let the debugger handle this exception. It may decide to continue past
    // it (if it was a stepping breakpoint, etc).
    return processor()->OnUnhandledException(ex);
  }

  // A GUEST THREAD OFF THE RAILS IS STILL OURS. A call through a null or wild
  // function pointer leaves pc outside the code cache, and bailing out here
  // handed those to the host dialog, which has no guest context to show: it
  // printed "execute at 0x0" with an empty stack trace and nothing else. The
  // guest's own LR and stack still say who made the call, so claim it.
  const bool in_guest_code = ex->pc() >= code_base && ex->pc() < code_end;
  if (!in_guest_code && !kernel::XThread::IsInThread()) {
    // Really not ours - a host thread faulting in host code.
    return false;
  }

  // Within range. Dump information into the log before pausing, Pause() can
  // block (e.g. waiting on the GPU/audio systems) and the dump would be lost.
  auto current_thread = kernel::XThread::GetCurrentThread();
  assert_not_null(current_thread);

  auto* guest_function =
      in_guest_code ? code_cache->LookupFunction(ex->pc()) : nullptr;

  auto context = current_thread->thread_state()->context();

  std::string crash_msg;
  crash_msg.append("==== CRASH DUMP ====\n");
  crash_msg.append(fmt::format("Thread ID (Host: 0x{:08X} / Guest: 0x{:08X})\n",
                               current_thread->thread()->system_id(),
                               current_thread->thread_id()));
  crash_msg.append(
      fmt::format("Thread Handle: 0x{:08X}\n", current_thread->handle()));
  const uint32_t guest_pc =
      guest_function ? guest_function->MapMachineCodeToGuestAddress(ex->pc())
                     : 0;
  if (guest_function) {
    crash_msg.append(fmt::format("PC: 0x{:08X}\n", guest_pc));
  } else {
    // Left the code cache entirely, so there is no guest pc to map. The host
    // address is the whole story: zero means a call through a null pointer.
    crash_msg.append(fmt::format(
        "PC: outside the code cache, host 0x{:016X} - the guest called "
        "through a bad function pointer\n",
        ex->pc()));
#if XE_PLATFORM_WIN32 == 1
    // Or host code faulted on a guest thread - then the host stack names it.
    crash_msg.append("Host stack:\n");
    crash_msg.append(DescribeHostStack(*ex->thread_context()));
    crash_msg.append(DescribeRawHostStack(*ex->thread_context(), code_cache));
#endif  // XE_PLATFORM_WIN32
  }
  if (ex->code() == Exception::Code::kAccessViolation) {
    const char* op_str = "unknown";
    if (ex->access_violation_operation() ==
        Exception::AccessViolationOperation::kRead) {
      op_str = "read";
    } else if (ex->access_violation_operation() ==
               Exception::AccessViolationOperation::kWrite) {
      op_str = "write";
    }
    // Report it in GUEST space. fault_address() is a host address, and for a
    // null guest pointer it comes out as the membase plus the field offset -
    // 0x000000010000002C for a read of +0x2C off null, which reads like a wild
    // 64-bit pointer instead of the null dereference it is.
    const uint64_t host_fault = ex->fault_address();
    const uint64_t membase =
        reinterpret_cast<uint64_t>(memory()->virtual_membase());
    if (host_fault >= membase && host_fault < membase + 0x100000000ull) {
      crash_msg.append(fmt::format("Access Violation: {} at guest 0x{:08X}\n",
                                   op_str, uint32_t(host_fault - membase)));
    } else {
      crash_msg.append(fmt::format("Access Violation: {} at host 0x{:016X}\n",
                                   op_str, host_fault));
    }
  } else if (ex->code() == Exception::Code::kIllegalInstruction) {
    crash_msg.append("Illegal Instruction\n");
  }
  // The module and the caller chain. Without these the dump names an address
  // and nothing else, and working out which DLL it belongs to means reading
  // the guest's stack out of a live process by hand.
  if (guest_function) {
    if (auto* module = processor()->LookupModule(guest_pc)) {
      crash_msg.append(fmt::format("Module: {}\n", module->name()));
    }
  } else if (auto* module = processor()->LookupModule(uint32_t(context->lr))) {
    // No pc to place, so place the caller instead.
    crash_msg.append(fmt::format("Module (from LR): {}\n", module->name()));
  }
  crash_msg.append(fmt::format("LR: 0x{:08X}  CTR: 0x{:08X}\n",
                               uint32_t(context->lr), uint32_t(context->ctr)));
  // SCAN THE STACK, DO NOT WALK IT. Following the back chain assumes every
  // frame stores one, and a leaf function that never opened a frame breaks the
  // very first hop - it printed 0x00000285 and a stack address as "return
  // addresses". Scanning for words that land inside a loaded module cannot
  // invent a frame: every line below is a real code address. Some are stale
  // leftovers rather than live frames, so they are candidates, not a call
  // stack - but LR above is always the true immediate caller.
  crash_msg.append("Guest stack (return-address candidates):\n");
  const uint32_t sp = uint32_t(context->r[1]);
  int found = 0;
  for (uint32_t offset = 0; offset < 0x400 && found < 16; offset += 4) {
    const uint32_t slot = sp + offset;
    if (slot < 0x10000 || slot >= 0xFFFF0000) {
      break;
    }
    auto* heap = memory()->LookupHeap(slot);
    uint32_t protect = 0;
    if (!heap || !heap->QueryProtect(slot, &protect) ||
        !(protect & kMemoryProtectRead)) {
      break;
    }
    auto* word = memory()->TranslateVirtual<xe::be<uint32_t>*>(slot);
    if (!word) {
      break;
    }
    const uint32_t value = *word;
    // A return address is word-aligned and inside a module's code.
    if (!value || (value & 3)) {
      continue;
    }
    auto* module = processor()->LookupModule(value);
    if (!module) {
      continue;
    }
    crash_msg.append(fmt::format("  +0x{:03X} 0x{:08X} {}\n", offset, value,
                                 module->name()));
    ++found;
  }
  if (!found) {
    crash_msg.append("  (nothing on the stack resolved to a module)\n");
  }
  crash_msg.append("Registers:\n");
  for (int i = 0; i < 32; i++) {
    crash_msg.append(fmt::format(" r{:<3} = {:016X}\n", i, context->r[i]));
  }
  for (int i = 0; i < 32; i++) {
    crash_msg.append(fmt::format(" f{:<3} = {:016X} = (double){} = (float){}\n",
                                 i,
                                 *reinterpret_cast<uint64_t*>(&context->f[i]),
                                 context->f[i], *(float*)&context->f[i]));
  }
  for (int i = 0; i < 128; i++) {
    crash_msg.append(
        fmt::format(" v{:<3} = [0x{:08X}, 0x{:08X}, 0x{:08X}, 0x{:08X}]\n", i,
                    context->v[i].u32[0], context->v[i].u32[1],
                    context->v[i].u32[2], context->v[i].u32[3]));
  }
  XELOGE("{}", crash_msg);
  FlushLog();

  // Pause the emulator and eat the exception.
  Pause();

  std::string crash_dlg = fmt::format(
      "The guest has crashed.\n\n"
      "Nexia has now paused itself.\n\n"
      "{}",
      crash_msg);
  // Display a dialog telling the user the guest has crashed.
  if (display_window_ && imgui_drawer_) {
    display_window_->app_context().CallInUIThreadSynchronous([this,
                                                              &crash_dlg]() {
      xe::ui::ImGuiDialog::ShowMessageBox(imgui_drawer_, "Uh-oh!", crash_dlg);
    });
  }

  GetXboxLiveAPI()->DeleteAllSessionsByMac();
  kernel_state()->xam_state()->StopPeriodicMaintenance();

  // Now suspend ourself (we should be a guest thread).
  current_thread->Suspend(nullptr);

  // We should not arrive here!
  assert_always();
  return false;
}

void Emulator::WaitUntilExit() {
  while (true) {
    if (main_thread_) {
      xe::threading::Wait(main_thread_->thread(), false);
    }

    if (restoring_) {
      restore_fence_.Wait();
    } else {
      // Not restoring and the thread exited. We're finished.
      break;
    }
  }

  RecordTitleExit();
  on_exit();
}

void Emulator::AddGameConfigLoadCallback(GameConfigLoadCallback* callback) {
  assert_not_null(callback);
  // Game config load callbacks handling is entirely in the UI thread.
  assert_true(!display_window_ ||
              display_window_->app_context().IsInUIThread());
  // Check if already added.
  if (std::ranges::find(std::as_const(game_config_load_callbacks_), callback) !=
      game_config_load_callbacks_.cend()) {
    return;
  }
  game_config_load_callbacks_.push_back(callback);
}

void Emulator::RemoveGameConfigLoadCallback(GameConfigLoadCallback* callback) {
  assert_not_null(callback);
  // Game config load callbacks handling is entirely in the UI thread.
  assert_true(!display_window_ ||
              display_window_->app_context().IsInUIThread());
  auto it =
      std::ranges::find(std::as_const(game_config_load_callbacks_), callback);
  if (it == game_config_load_callbacks_.cend()) {
    return;
  }
  if (game_config_load_callback_loop_next_index_ != SIZE_MAX) {
    // Actualize the next callback index after the erasure from the vector.
    size_t existing_index =
        size_t(std::distance(game_config_load_callbacks_.cbegin(), it));
    if (game_config_load_callback_loop_next_index_ > existing_index) {
      --game_config_load_callback_loop_next_index_;
    }
  }
  game_config_load_callbacks_.erase(it);
}

std::string Emulator::FindLaunchModule() {
  std::string path(fmt::format("{}\\", kDefaultGameSymbolicLink));

  auto xam = kernel_state()->GetKernelModule<kernel::xam::XamModule>("xam.xex");

  if (!xam->loader_data().launch_path.empty()) {
    std::string symbolic_link_path;
    if (kernel_state_->file_system()->FindSymbolicLink(kDefaultGameSymbolicLink,
                                                       symbolic_link_path)) {
      std::filesystem::path file_path = symbolic_link_path;
      // Remove previous symbolic links.
      // Some titles can provide root within specific directory.
      kernel_state_->file_system()->UnregisterSymbolicLink(
          kDefaultPartitionSymbolicLink);
      kernel_state_->file_system()->UnregisterSymbolicLink(
          kDefaultGameSymbolicLink);

      file_path /= std::filesystem::path(xam->loader_data().launch_path);
      const auto registered_path =
          xe::path_to_utf8(file_path.parent_path()) + kGuestPathSeparator;

      kernel_state_->file_system()->RegisterSymbolicLink(
          kDefaultPartitionSymbolicLink, registered_path);
      kernel_state_->file_system()->RegisterSymbolicLink(
          kDefaultGameSymbolicLink, registered_path);

      return xe::path_to_utf8(file_path);
    }
  }

  if (!cvars::launch_module.empty()) {
    return path + cvars::launch_module;
  }

  return path + "default.xex";
}

static std::string format_version(xex2_version version) {
  // fmt::format doesn't like bit fields we use + to bypass it
  return fmt::format("{}.{}.{}.{}", +version.major, +version.minor,
                     +version.build, +version.qfe);
}

X_STATUS Emulator::CompleteLaunch(const std::filesystem::path& path,
                                  const std::string_view module_path) {
  // Making changes to the UI (setting the icon) and executing game config
  // load callbacks which expect to be called from the UI thread.
  // If not on UI thread, dispatch to it synchronously.
  if (!display_window_->app_context().IsInUIThread()) {
    X_STATUS result = X_STATUS_UNSUCCESSFUL;
    display_window_->app_context().CallInUIThreadSynchronous(
        [this, &path, &module_path, &result]() {
          result = CompleteLaunch(path, module_path);
        });
    return result;
  }

  // Setup NullDevices for raw HDD partition accesses
  // Cache/STFC code baked into games tries reading/writing to these
  // By using a NullDevice that just returns success to all IO requests it
  // should allow games to believe cache/raw disk was accessed successfully

  // This used to have to be registered AFTER the \Device\Harddisk0\Partition1
  // HostPathDevice or requests for Partition1 would land here instead, because
  // a lookup took the first mount that matched. ResolvePath takes the longest
  // one now, so the order no longer decides it - but this still runs once per
  // launch, and without dropping the previous one they pile up.
  auto null_paths = {std::string("\\Partition0"), std::string("\\Cache0"),
                     std::string("\\Cache1")};
  auto null_device =
      std::make_unique<vfs::NullDevice>("\\Device\\Harddisk0", null_paths);
  if (null_device->Initialize()) {
    file_system_->UnregisterDevice("\\Device\\Harddisk0");
    file_system_->RegisterDevice(std::move(null_device));
  }

  // Reset state.
  title_id_ = std::nullopt;
  title_name_ = "";
  xna_game_name_.clear();
  xna_game_icon_.clear();
  title_version_ = "";
  media_id_ = "";
  display_window_->SetIcon(nullptr, 0);
  memory()->MarkAllocationsSystem();
  kernel_state_->MarkSystemThreads();

  // Allow xam to request module loads.
  auto xam = kernel_state()->GetKernelModule<kernel::xam::XamModule>("xam.xex");

  XELOGI("Loading module {}", module_path);
  auto module = kernel_state_->LoadUserModule(module_path);
  if (!module) {
    XELOGE("Failed to load user module {}", path);
    return X_STATUS_NOT_FOUND;
  }

  if (!module->is_executable()) {
    kernel_state_->UnloadUserModule(module, false);
    XELOGE("Failed to load user module {}", path);
    return X_STATUS_NOT_SUPPORTED;
  }

  // Pull any legacy (pre-library) title updates into the library so the manager
  // sees them and one is linked active before the loader scans.
  if (title_update_manager_) {
    title_update_manager_->MigrateLegacy(module->title_id());
  }

  X_RESULT result = kernel_state_->ApplyTitleUpdate(module);
  if (XFAILED(result)) {
    XELOGE("Failed to apply title update! Cannot run module {}", path);
    return result;
  }

  result = kernel_state_->FinishLoadingUserModule(module);
  if (XFAILED(result)) {
    XELOGE("Failed to initialize user module {}", path);
    return result;
  }
  // Grab the current title ID.
  xex2_opt_execution_info* info = nullptr;
  uint32_t workspace_address = 0;
  module->GetOptHeader(XEX_HEADER_EXECUTION_INFO, &info);

  kernel_state_->memory()
      ->LookupHeapByType(false, 0x1000)
      ->Alloc(module->workspace_size(), 0x1000,
              kMemoryAllocationReserve | kMemoryAllocationCommit,
              kMemoryProtectRead | kMemoryProtectWrite, false,
              &workspace_address);

  if (!info) {
    title_id_ = 0;
  } else {
    title_id_ = info->title_id;
    media_id_ = fmt::format("{:08X}", info->media_id.get());
    auto title_version = info->version();
    if (title_version.value != 0) {
      title_version_ = format_version(title_version);
    }
  }

  // Try and load the resource database (xex only).
  if (module->title_id()) {
    auto title_id =
        fmt::format("{:08X}", RunsXboxOriginal() ? xbox_original_title_id_
                                                 : module->title_id());

    // Load the per-game configuration file and make sure updates are handled
    // by the callbacks.
    config::LoadGameConfig(title_id);
    assert_true(game_config_load_callback_loop_next_index_ == SIZE_MAX);
    game_config_load_callback_loop_next_index_ = 0;
    while (game_config_load_callback_loop_next_index_ <
           game_config_load_callbacks_.size()) {
      game_config_load_callbacks_[game_config_load_callback_loop_next_index_++]
          ->PostGameConfigLoad();
    }
    game_config_load_callback_loop_next_index_ = SIZE_MAX;

    const auto db = kernel_state_->module_xdbf(module);

    game_info_database_ =
        std::make_unique<kernel::util::GameInfoDatabase>(db.get());
    kernel_state_->xam_state()->LoadSpaInfo(db.get());

    kernel_state_->xam_state()->user_tracker()->AddTitleToPlayedList();
    kernel_state_->xam_state()->user_tracker()->ClearProperties();
    kernel_state_->xam_state()->user_tracker()->AddDefaultContexts();

    if (game_info_database_->IsValid()) {
      title_name_ = game_info_database_->GetTitleName(static_cast<XLanguage>(
          kernel_state_->xconfig()->ReadSetting<uint32_t>(
              kernel::XCONFIG_USER_CATEGORY, kernel::XCONFIG_USER_LANGUAGE)));
      XELOGI("Title name: {}", title_name_);

      // Show achievments data
      tabulate::Table table;
      table.format().multi_byte_characters(true);
      table.add_row({"ID", "Title", "Description", "Type", "Gamerscore"});

      const std::vector<kernel::util::GameInfoDatabase::Achievement>
          achievement_list = game_info_database_->GetAchievements();
      for (const kernel::util::GameInfoDatabase::Achievement& entry :
           achievement_list) {
        const std::string type = GetAchievementTypeName(
            kernel::xam::GetAchievementType(entry.flags));

        table.add_row({fmt::format("{}", entry.id), entry.label,
                       entry.description, type,
                       fmt::format("{}", entry.gamerscore)});
      }
      XELOGI("\n-------------------- ACHIEVEMENTS --------------------\n{}",
             table.str());

      const std::vector<kernel::util::GameInfoDatabase::Property>
          properties_list = game_info_database_->GetProperties();

      // 4D5307DC SPA contains a lot of properties, limit properties to log.
      const auto properties_list_limit =
          properties_list | std::views::take(150);

      table = tabulate::Table();
      table.format().multi_byte_characters(true);
      table.add_row({"ID", "Name", "Matchmaking", "Data Size"});

      for (const kernel::util::GameInfoDatabase::Property& entry :
           properties_list_limit) {
        std::string label =
            string_util::remove_eol(string_util::trim(entry.description));

        table.add_row({fmt::format("{:08X}", entry.id), label,
                       entry.is_matchmaking ? "True" : "False",
                       fmt::format("{}", entry.data_size)});
      }

      std::string properties_totals;

      if (properties_list.size() > properties_list_limit.size()) {
        properties_totals =
            fmt::format("\nProperties: {}/{}", properties_list_limit.size(),
                        properties_list.size());
      }

      XELOGI("\n-------------------- PROPERTIES --------------------{}\n{}",
             properties_totals.c_str(), table.str());

      const std::vector<kernel::util::GameInfoDatabase::Context> contexts_list =
          game_info_database_->GetContexts();

      table = tabulate::Table();
      table.format().multi_byte_characters(true);
      table.add_row(
          {"ID", "Name", "Matchmaking", "Default Value", "Max Value"});

      for (const kernel::util::GameInfoDatabase::Context& entry :
           contexts_list) {
        std::string label =
            string_util::remove_eol(string_util::trim(entry.description));

        table.add_row({fmt::format("{:08X}", entry.id), label,
                       entry.is_matchmaking ? "True" : "False",
                       fmt::format("{}", entry.default_value),
                       fmt::format("{}", entry.max_value)});
      }
      XELOGI("\n-------------------- CONTEXTS --------------------\n{}",
             table.str());

      const std::vector<kernel::util::GameInfoDatabase::StatsView> stats_views =
          game_info_database_->GetStatsViews();

      // 4D5307EA SPA contains a lot of stats, limit views to log.
      const auto stats_views_limit = stats_views | std::views::take(100);

      table = tabulate::Table();
      table.format().multi_byte_characters(true);
      table.add_row({"ID", "View Type", "Name", "Skilled", "Arbitrated",
                     "Hidden", "Team View", "Online Only"});

      for (const kernel::util::GameInfoDatabase::StatsView& entry :
           stats_views_limit) {
        const std::string name =
            string_util::remove_eol(string_util::trim(entry.view.name));

        const std::string view_type =
            kernel::xam::GetViewTypeName(entry.view.view_type);

        table.add_row({fmt::format("{:08X}", entry.view.id), view_type, name,
                       entry.view.skilled ? "True" : "False",
                       entry.view.arbitrated ? "True" : "False",
                       entry.view.hidden ? "True" : "False",
                       entry.view.team_view ? "True" : "False",
                       entry.view.online_only ? "True" : "False"});
      }

      std::string stats_view_totals;

      if (stats_views.size() > stats_views_limit.size()) {
        stats_view_totals = fmt::format(
            "\nViews: {}/{}", stats_views_limit.size(), stats_views.size());
      }
      XELOGI("\n-------------------- STATS VIEWS --------------------{}\n{}",
             stats_view_totals.c_str(), table.str());

      const std::vector<kernel::util::GameInfoDatabase::PresenceMode>
          presence_modes = game_info_database_->GetPresenceModes();

      table = tabulate::Table();
      table.format().multi_byte_characters(true);
      table.add_row({"Context Value", "Contexts Count", "Properties Count"});

      for (const kernel::util::GameInfoDatabase::PresenceMode& entry :
           presence_modes) {
        table.add_row(
            {fmt::format("{}", entry.context_value),
             fmt::format("{}", entry.property_bag.contexts.size()),
             fmt::format("{}", entry.property_bag.properties.size())});
      }
      XELOGI("\n-------------------- PRESENCE MODES --------------------\n{}",
             table.str());

      auto icon_block = game_info_database_->GetIcon();
      if (!icon_block.empty()) {
        display_window_->SetIcon(icon_block.data(), icon_block.size());
      }
    }
  }
  if (RunsXboxOriginal()) {
    title_name_ = xbox_original_name_;
    if (!xbox_original_icon_.empty()) {
      display_window_->SetIcon(xbox_original_icon_.data(),
                               xbox_original_icon_.size());
    }
  }

  // Initialize shader storage asynchronously - pipeline compilation happens in
  // background while the game goes through its normal startup (loading screens,
  // intro videos, etc.). With async_shader_compilation enabled, draws are
  // skipped until pipelines are ready, so this is safe. By the time actual
  // gameplay starts, most cached pipelines should be compiled.
  if (graphics_system_) {
    on_shader_storage_initialization(true);
    graphics_system_->InitializeShaderStorage(
        cache_root_,
        RunsXboxOriginal() ? xbox_original_title_id_ : title_id_.value(), false,
        [this]() { on_shader_storage_initialization(false); });
  }

  kernel::ResetThreadCpuRotation();

  auto main_thread = kernel_state_->LaunchModule(module);
  if (!main_thread) {
    return X_STATUS_UNSUCCESSFUL;
  }
  main_thread_ = main_thread;
  RecordTitleLaunch(path);
  on_launch(title_id_.value(), presence_title_name());

  // Plugins must be loaded after calling LaunchModule() and
  // FinishLoadingUserModule() which will apply TUs and patching to the main
  // xex.
  if (cvars::allow_plugins) {
    if (plugin_loader_->IsAnyPluginForTitleAvailable(title_id_.value(),
                                                     module->hash().value())) {
      plugin_loader_->LoadTitlePlugins(title_id_.value(),
                                       module->hash().value());
    }
  }

  if (cvars::upnp) {
    upnp_->Start();
  }

  // 565507E0, and 415607F2 don't call XNetStartup or WSAStartup.
  // Initialize server connection ourself.
  // Titles can still be logged into Xbox-Live even if network layer isn't
  // initialized.
  // Initialize before title calls any XNet functions that depend on XNADDR e.g.
  // NetDll_XNetGetTitleXnAddr
  kernel_state()->GetXboxLiveAPI()->Init();

  kernel_state()->xam_state()->StartPeriodicMaintenance();

  // Resume the main thread now.
  // If the debugger has requested a suspend this will just decrement the
  // suspend count without resuming it until the debugger wants.
  main_thread_->Resume();

  return X_STATUS_SUCCESS;
}

}  // namespace xe
