/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_EMULATOR_H_
#define XENIA_EMULATOR_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "xenia/apu/audio_media_player.h"
#include "xenia/base/delegate.h"
#include "xenia/base/exception_handler.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/upnp.h"
#include "xenia/kernel/util/game_info_database.h"
#include "xenia/kernel/util/network_adapter_manager.h"
#include "xenia/kernel/util/played_db.h"
#include "xenia/kernel/util/title_update_manager.h"
#include "xenia/kernel/util/xlast.h"
#include "xenia/memory.h"
#include "xenia/patcher/patcher.h"
#include "xenia/patcher/plugin_loader.h"
#include "xenia/ui/immediate_drawer.h"
#include "xenia/vfs/device.h"
#include "xenia/vfs/virtual_file_system.h"
#include "xenia/xbox.h"

namespace xe {
namespace apu {
class AudioSystem;
}  // namespace apu
namespace cpu {
class ExportResolver;
class Processor;
class ThreadState;
}  // namespace cpu
namespace gpu {
class GraphicsSystem;
}  // namespace gpu
namespace hid {
class InputDriver;
class InputSystem;
}  // namespace hid
namespace ui {
class ImGuiDrawer;
class Window;
}  // namespace ui
}  // namespace xe

namespace xe {

constexpr fourcc_t kEmulatorSaveSignature = make_fourcc("XSAV");
static constexpr std::string_view kDefaultGameSymbolicLink = "GAME:";
static constexpr std::string_view kDefaultPartitionSymbolicLink = "D:";
static constexpr std::string_view kDefaultUpdateSymbolicLink = "UPDATE:";
// Mount the active title update lives on. Deliberately not under the emulator
// device tree - the update is served straight out of the library.
static constexpr const char* kTitleUpdateMountPath = "\\TitleUpdate\\";

// The main type that runs the whole emulator.
// This is responsible for initializing and managing all the various subsystems.
class Emulator {
 public:
  // This is the class for the top-level callbacks. They may be called in an
  // undefined order, so among them there must be no dependencies on each other,
  // especially hierarchical ones. If hierarchical handling is needed, for
  // instance, if a specific implementation of a subsystem needs to handle
  // changes, but the entire implementation must be reloaded, the implementation
  // in this example _must not_ register / unregister its own callback - rather,
  // the proper ordering and hierarchy should be constructed in a single
  // callback (in this example, for the whole subsystem).
  //
  // All callbacks must be created and destroyed in the UI thread only (or the
  // thread that takes its place in the architecture of the specific app if
  // there's no UI), as they are invoked in the UI thread.
  class GameConfigLoadCallback {
   public:
    GameConfigLoadCallback(Emulator& emulator);
    GameConfigLoadCallback(const GameConfigLoadCallback& callback) = delete;
    GameConfigLoadCallback& operator=(const GameConfigLoadCallback& callback) =
        delete;
    virtual ~GameConfigLoadCallback();

    // The callback is invoked in the UI thread (or the thread that takes its
    // place in the architecture of the specific app if there's no UI).
    virtual void PostGameConfigLoad() = 0;

   protected:
    Emulator& emulator() const { return emulator_; }

   private:
    Emulator& emulator_;
  };

  explicit Emulator(const std::filesystem::path& command_line,
                    const std::filesystem::path& storage_root,
                    const std::filesystem::path& content_root,
                    const std::filesystem::path& cache_root);
  ~Emulator();

  // Full command line used when launching the process.
  const std::filesystem::path& command_line() const { return command_line_; }

  // Folder persistent internal emulator data is stored in.
  const std::filesystem::path& storage_root() const { return storage_root_; }

  // Folder guest content is stored in.
  const std::filesystem::path& content_root() const { return content_root_; }

  // Folder files safe to remove without significant side effects are stored in.
  const std::filesystem::path& cache_root() const { return cache_root_; }

  // Name of the title in the default language.
  const std::string& title_name() const { return title_name_; }

  const std::string& presence_title_name() const {
    return xna_game_name_.empty() ? title_name_ : xna_game_name_;
  }

  const std::vector<uint8_t>& xna_game_icon() const { return xna_game_icon_; }

  // Version of the title as a string.
  const std::string& title_version() const { return title_version_; }

  // Currently running title ID
  uint32_t title_id() const {
    return !title_id_.has_value() ? 0 : title_id_.value();
  }

  // Media ID of the running title, as 8 uppercase hex digits. Identifies which
  // release of a game this is - title updates are published per media ID, so a
  // package for another one does not apply.
  const std::string& media_id() const { return media_id_; }

  // Are we currently running a title?
  bool is_title_open() const { return title_id_.has_value(); }

  // Window used for displaying graphical output. Can be null.
  ui::Window* display_window() const { return display_window_; }

  // ImGui drawer for various kinds of dialogs requested by the guest. Can be
  // null.
  ui::ImGuiDrawer* imgui_drawer() const { return imgui_drawer_; }

  // Guest memory system modelling the RAM (both virtual and physical) of the
  // system.
  Memory* memory() const { return memory_.get(); }

  // Virtualized processor that can execute PPC code.
  cpu::Processor* processor() const { return processor_.get(); }

  // Audio hardware emulation for decoding and playback.
  apu::AudioSystem* audio_system() const { return audio_system_.get(); }

  // Xbox media player (XMP) emulation for WMA and MP3 playback.
  apu::AudioMediaPlayer* audio_media_player() const {
    return audio_media_player_.get();
  }

  // GPU emulation for command list processing.
  gpu::GraphicsSystem* graphics_system() const {
    return graphics_system_.get();
  }

  // Human-interface Device (HID) adapters for controllers.
  hid::InputSystem* input_system() const { return input_system_.get(); }

  // Kernel function export table used to resolve exports when JITing code.
  cpu::ExportResolver* export_resolver() const {
    return export_resolver_.get();
  }

  // File systems mapped to disc images, folders, etc for games and save data.
  vfs::VirtualFileSystem* file_system() const { return file_system_.get(); }

  // The 'kernel', tracking all kernel objects and other state.
  // This is effectively the guest operating system.
  kernel::KernelState* kernel_state() const { return kernel_state_.get(); }

  patcher::Patcher* patcher() const { return patcher_.get(); }

  patcher::PluginLoader* plugin_loader() const { return plugin_loader_.get(); }

  kernel::util::GameInfoDatabase* game_info_database() const {
    return game_info_database_.get();
  }

  // What this machine has played: the recent list, play counts and times, the
  // title icons and the mounts each title ran with. Opened on first use, so a
  // caller that only reads gets a valid database without anything having been
  // launched. Never null.
  kernel::PlayedDB* played_db();

  kernel::NetworkAdapterManager* GetNetworkAdapterManager() {
    return network_adapter_manager_.get();
  }

  kernel::UPnP* GetUPnP() { return upnp_.get(); }
  void ShutdownUPnP() { upnp_.reset(); }

  kernel::util::TitleUpdateManager* title_update_manager() {
    return title_update_manager_.get();
  }

  kernel::XLiveAPI* GetXboxLiveAPI() { return xbox_live_api_.get(); }

  // Initializes the emulator and configures all components.
  // The given window is used for display and the provided functions are used
  // to create subsystems as required.
  // Once this function returns a game can be launched using one of the Launch
  // functions.
  X_STATUS Setup(
      ui::Window* display_window, ui::ImGuiDrawer* imgui_drawer,
      bool require_cpu_backend, bool with_presentation,
      std::function<std::unique_ptr<apu::AudioSystem>(cpu::Processor*)>
          audio_system_factory,
      std::function<std::unique_ptr<gpu::GraphicsSystem>()>
          graphics_system_factory,
      std::function<std::vector<std::unique_ptr<hid::InputDriver>>(ui::Window*)>
          input_driver_factory);

  // Terminates the currently running title.
  X_STATUS TerminateTitle(bool clear_handles = true);

  const std::unique_ptr<vfs::Device> CreateVfsDevice(
      const std::filesystem::path& path, const std::string_view mount_path);

  X_STATUS MountPath(const std::filesystem::path& path,
                     const std::string_view mount_path);

  enum class FileSignatureType {
    XEX0,
    XEXQ,
    XEXH,
    XEX25,
    XEX1,
    XEX2,
    ELF,
    CON,
    LIVE,
    PIRS,
    XISO,
    XBE,
    ZAR,
    EXE,
    Unknown
  };

  // Determine the executable signature
  FileSignatureType GetFileSignature(const std::filesystem::path& path);

  // Launches a game from the given file path.
  // This will attempt to infer the type of the given file (such as an iso, etc)
  // using heuristics.
  X_STATUS LaunchPath(const std::filesystem::path& path);

  // Launches a game from a .xex file by mounting the containing folder as if it
  // was an extracted STFS container.
  X_STATUS LaunchXexFile(const std::filesystem::path& path);

  // Launches a game from a disc image file (.iso, etc).
  X_STATUS LaunchDiscImage(const std::filesystem::path& path);

  // Launches a game from a disc archive file (.zar, etc).
  X_STATUS LaunchDiscArchive(const std::filesystem::path& path);

  // Launches a game from an STFS container file.
  X_STATUS LaunchStfsContainer(const std::filesystem::path& path);

  X_STATUS LaunchDefaultModule(const std::filesystem::path& path);

  // Runs an XNA title the way the console did, by booting the dashboard's
  // own Xna_TitleLauncher.xex as a guest title with the game mounted
  // beside it, so the Compact Framework inside that launcher executes the
  // game's IL.
  X_STATUS LaunchXnaGuestTitle(const std::filesystem::path& path);

  std::filesystem::path XefuFolder() const;
  std::string TakeMissingXefuFile();
  bool RunsXboxOriginal() const;
  std::filesystem::path XboxOriginalDriveFolder() const;
  bool IsXboxOriginalDisc(const std::filesystem::path& path);
  std::unique_ptr<vfs::Device> OpenXboxOriginal(
      const std::filesystem::path& path);
  X_STATUS LaunchXboxOriginal(const std::filesystem::path& path,
                              std::string_view xbe_name);

  enum class InstallState : uint8_t {
    preparing,
    pending,
    installing,
    installed,
    failed
  };

  constexpr static std::string_view installStateStringName[5] = {
      "Preparing", "Pending", "Installing", "Success", "Failed"};

  struct ContentInstallEntry {
    ContentInstallEntry(std::filesystem::path path) : path_(path) {};

    std::string name_{};
    std::filesystem::path path_;
    std::filesystem::path filename_;
    std::filesystem::path data_installation_path_;
    std::filesystem::path header_installation_path_;

    uint64_t content_size_ = 0;
    uint64_t currently_installed_size_ = 0;
    XContentType content_type_{};
    uint32_t title_id_ = 0;
    uint64_t xuid_ = 0;

    // Title update library id this package installs into. DLC is per-update -
    // the runtime resolves it under the active update - so an install has to
    // name its target explicitly instead of silently landing in the global
    // tree where nothing would ever find it. Empty means the global tree,
    // which is correct only for installers.
    std::string target_update_id_{};

    // What to call this title update once it is in the library. Set when the
    // package came from the download selector, so the installed entry reads
    // exactly as the row the user clicked. Empty for a package picked off
    // disk, where the .xexp version is still the best available name.
    std::string title_update_name_{};

    // Set once the install thread has finished EVERYTHING that has to happen
    // before the package is visible to the host UI - which for a title update
    // means after TitleUpdateManager::ImportFromContent has moved it into the
    // per-title library and written the manifest. installation_state_ alone is
    // not enough: it reaches `installed` before that import runs, so a dialog
    // that reloads its list as soon as the state says installed still sees the
    // old list. Plain bool, not atomic - this struct owns a unique_ptr and must
    // stay move-only, and it is polled the same way installation_state_ is.
    bool library_import_done_ = false;

    InstallState installation_state_{};
    X_STATUS installation_result_{};
    std::string installation_error_message_{};

    std::unique_ptr<ui::ImmediateTexture> icon_;
  };

  // Migrates data from content to content/xuid with respect to common data.
  X_STATUS DataMigration(const uint64_t xuid);

  X_STATUS ProcessContentPackageHeader(const std::filesystem::path& path,
                                       ContentInstallEntry& installation_info);

  // Extract content of package to content specific directory.
  X_STATUS InstallContentPackage(const std::filesystem::path& path,
                                 ContentInstallEntry& installation_info);

  X_STATUS ExtractContentPackage(const std::filesystem::path& path,
                                 ContentInstallEntry& installation_info);

  // Extract content of zar package to desired directory.
  X_STATUS ExtractZarchivePackage(const std::filesystem::path& path,
                                  const std::filesystem::path& extract_dir);

  // Pack contents of a folder into a zar package.
  X_STATUS CreateZarchivePackage(const std::filesystem::path& inputDirectory,
                                 const std::filesystem::path& outputFile);

  struct PackContext {
    std::filesystem::path outputFilePath;
    std::ofstream currentOutputFile;
    bool hasError{false};
  };

  void DumpXLast();

  void Pause();
  void Resume();
  bool is_paused() const { return paused_; }
  bool SaveToFile(const std::filesystem::path& path);
  bool RestoreFromFile(const std::filesystem::path& path);

  // The game can request another title to be loaded.
  const std::filesystem::path GetNewDiscPath(std::string window_message = "");
  std::filesystem::path FindSwapDisc(uint32_t title_id, uint32_t disc_number);
  // Builds and runs the picker itself. UI thread only.
  const std::filesystem::path ShowDiscPicker(std::string window_message);

  // The disc tray, as HalOpenCloseODDTray drives it. dash.xex opens the tray
  // for Open Tray / Eject and for A on an empty tray tile; opening takes the
  // disc out and offers a picker, and the chosen image goes in at
  // \Device\Cdrom0 with the tray closed again, which is when the dashboard
  // looks for a disc.
  void OpenDiscTray();
  void CloseDiscTray();
  // Mounts an image at \Device\Cdrom0 without touching game: and D:, which
  // belong to the running title (the dashboard).
  bool InsertDisc(const std::filesystem::path& path);
  // The disc put in through the tray, if any. title_id is read from its
  // default.xex, 0 when that could not be read.
  bool GetInsertedDisc(std::filesystem::path* path, uint32_t* title_id);
  // The inserted disc's title image (the PNG its SPA carries as image 0x8000),
  // when `title_id` is that disc's. The dashboard asks Live for its disc tile
  // art; this is what answers it (xam_xhttp.cc).
  bool GetInsertedDiscImage(uint32_t title_id, std::vector<uint8_t>* png);
  bool GetInsertedDiscMediaId(uint8_t* media_id);

  void WaitUntilExit();

 public:
  xe::Delegate<uint32_t, const std::string_view> on_launch;
  xe::Delegate<bool> on_shader_storage_initialization;
  xe::Delegate<> on_patch_apply;
  xe::Delegate<> on_terminate;
  xe::Delegate<> on_exit;
  xe::Delegate<const std::string_view, const std::u16string_view>
      on_presence_change;
  xe::Delegate<const kernel::XSESSION_INFO*, uint32_t, uint32_t, uint64_t>
      on_session_change;
  xe::Delegate<uint32_t> on_avatar_editor;
  // The dashboard Profile app asked for the gamer picture browser.
  xe::Delegate<> on_gamerpic_browser;
  xe::Delegate<> on_title_switch;

 private:
  enum : uint64_t { EmulatorFlagDisclaimerAcknowledged = 1ULL << 0 };
  static uint64_t GetPersistentEmulatorFlags();
  static void SetPersistentEmulatorFlags(uint64_t new_flags);
  static bool ExceptionCallbackThunk(Exception* ex, void* data);
  bool ExceptionCallback(Exception* ex);

  void AddGameConfigLoadCallback(GameConfigLoadCallback* callback);
  void RemoveGameConfigLoadCallback(GameConfigLoadCallback* callback);

  std::string FindLaunchModule();

  X_STATUS CompleteLaunch(const std::filesystem::path& path,
                          const std::string_view module_path);

  // Writes the title into played.db as it starts, with its icon and the
  // mounts it is running with, and adds the session's length when it stops.
  void RecordTitleLaunch(const std::filesystem::path& path);
  void RecordTitleExit();

  std::filesystem::path command_line_;
  std::filesystem::path storage_root_;
  std::filesystem::path content_root_;
  std::filesystem::path cache_root_;

  std::string title_name_;
  std::string title_version_;
  std::string media_id_;

  ui::Window* display_window_ = nullptr;
  ui::ImGuiDrawer* imgui_drawer_ = nullptr;

  std::unique_ptr<Memory> memory_;

  std::unique_ptr<cpu::Processor> processor_;
  std::unique_ptr<apu::AudioSystem> audio_system_;
  std::unique_ptr<apu::AudioMediaPlayer> audio_media_player_;
  std::unique_ptr<gpu::GraphicsSystem> graphics_system_;
  std::unique_ptr<hid::InputSystem> input_system_;

  std::unique_ptr<cpu::ExportResolver> export_resolver_;
  std::unique_ptr<vfs::VirtualFileSystem> file_system_;
  std::unique_ptr<patcher::Patcher> patcher_;
  std::unique_ptr<patcher::PluginLoader> plugin_loader_;

  std::unique_ptr<kernel::KernelState> kernel_state_;

  // Accessible only from the thread that invokes those callbacks (the UI thread
  // if the UI is available).
  std::vector<GameConfigLoadCallback*> game_config_load_callbacks_;
  // Using an index, not an iterator, because after the erasure, the adjustment
  // must be done for the vector element indices that would be in the iterator
  // range that would be invalidated.
  // SIZE_MAX if not currently in the game config load callback loop.
  size_t game_config_load_callback_loop_next_index_ = SIZE_MAX;

  kernel::object_ref<kernel::XThread> main_thread_;
  kernel::object_ref<kernel::XHostThread> plugin_loader_thread_;
  std::optional<uint32_t> title_id_;  // Currently running title ID
  std::unique_ptr<kernel::util::GameInfoDatabase> game_info_database_;
  std::unique_ptr<kernel::PlayedDB> played_db_;
  std::mutex played_db_mutex_;
  // The played.db row of the title currently running, and when it started, so
  // its time can be added when it stops.
  int64_t played_row_ = 0;
  int64_t played_started_utc_ = 0;
  // The XBLIG package Xna_TitleLauncher.xex was pointed at, so the played list
  // records the game rather than the shim running it.
  std::filesystem::path xna_guest_package_;
  std::filesystem::path xbox_original_path_;
  std::string missing_xefu_file_;
  uint32_t xbox_original_title_id_ = 0;
  std::string xbox_original_name_;
  std::vector<uint8_t> xbox_original_icon_;
  std::string xna_game_name_;
  std::vector<uint8_t> xna_game_icon_;
  std::unique_ptr<kernel::NetworkAdapterManager> network_adapter_manager_;
  std::unique_ptr<kernel::UPnP> upnp_;
  std::unique_ptr<kernel::util::TitleUpdateManager> title_update_manager_;
  std::unique_ptr<kernel::XLiveAPI> xbox_live_api_;

  // Guest threads read these through XamLoaderGetMediaInfo while the UI
  // thread's picker writes them.
  std::mutex inserted_disc_mutex_;
  std::filesystem::path inserted_disc_path_;
  uint32_t inserted_disc_title_id_ = 0;
  std::vector<uint8_t> inserted_disc_image_;
  std::array<uint8_t, 16> inserted_disc_media_id_ = {};
  bool inserted_disc_has_media_id_ = false;
  std::vector<uint8_t> ReadDiscTitleImage(vfs::Device* device,
                                          uint32_t title_id);
  std::atomic<bool> disc_picker_open_{false};

  bool paused_;
  bool restoring_;
  threading::Fence restore_fence_;  // Fired on restore finish.
};

}  // namespace xe

#endif  // XENIA_EMULATOR_H_
