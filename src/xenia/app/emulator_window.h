/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_APP_EMULATOR_WINDOW_H_
#define XENIA_APP_EMULATOR_WINDOW_H_

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "xenia/app/avatar_editor_dialog.h"
#include "xenia/app/gamerpic_browser.h"
#include "xenia/app/netplay_settings_dialog.h"
#include "xenia/app/profile_dialogs.h"
#include "xenia/app/updater.h"
#include "xenia/app/updater_dialog.h"
#include "xenia/app/xui_scene_dialog.h"
#include "xenia/emulator.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/immediate_drawer.h"
#include "xenia/ui/menu_item.h"
#include "xenia/ui/presenter.h"
#include "xenia/ui/window.h"
#include "xenia/ui/window_listener.h"
#include "xenia/ui/windowed_app_context.h"
#include "xenia/xbox.h"

namespace xe {
namespace app {

class ConsoleSettingsDialog;
class ContentListDialog;
class CommunityDialog;
class GuideDialog;
class MessagesDialog;
class RecentTitlesDialog;

struct RecentTitleEntry {
  std::string title_name;
  std::filesystem::path path_to_file;
  std::time_t last_run_time;
  uint32_t title_id = 0;
  // Which release of the game this is, as 8 hex digits. Recorded alongside the
  // title id because title updates are published per media id - a package for
  // a different one does not apply to this copy.
  std::string media_id;
  // The title's own icon as a PNG, straight out of played.db. Kept as bytes
  // rather than a texture because this list is rebuilt off the UI thread's
  // draw and a texture can only be made while drawing.
  std::vector<uint8_t> icon;
};

class EmulatorWindow {
 public:
  using steady_clock = std::chrono::steady_clock;  // stdlib steady clock

  enum : size_t {
    // The UI is on top of the game and is open in special cases, so
    // lowest-priority.
    kZOrderHidInput,
    kZOrderImGui,
    kZOrderProfiler,
    // Emulator window controls are expected to be always accessible by the
    // user, so highest-priority.
    kZOrderEmulatorWindowInput,
  };

  virtual ~EmulatorWindow();

  void ShutdownUpdaterDialog();

  static std::unique_ptr<EmulatorWindow> Create(
      Emulator* emulator, ui::WindowedAppContext& app_context, uint32_t width,
      uint32_t height);

  std::unique_ptr<xe::threading::Thread> Gamepad_HotKeys_Listener;

  int32_t selected_title_index = -1;

  static constexpr int64_t diff_in_ms(
      const steady_clock::time_point t1,
      const steady_clock::time_point t2) noexcept {
    using ms = std::chrono::milliseconds;
    return std::chrono::duration_cast<ms>(t1 - t2).count();
  }

  steady_clock::time_point last_mouse_up = steady_clock::now();
  steady_clock::time_point last_mouse_down = steady_clock::now();

  Emulator* emulator() const { return emulator_; }
  ui::WindowedAppContext& app_context() const { return app_context_; }
  ui::Window* window() const { return window_.get(); }
  ui::ImGuiDrawer* imgui_drawer() const { return imgui_drawer_.get(); }
  std::shared_ptr<ui::ImGuiDrawer> imgui_drawer_shared() const {
    return imgui_drawer_;
  }

  ui::Presenter* GetGraphicsSystemPresenter() const;
  void SetupGraphicsSystemPresenterPainting();
  void ReloadDashboardUIAssets();
  void ShutdownGraphicsSystemPresenterPainting();

  void OnEmulatorInitialized();

  xe::X_STATUS RunTitle(const std::filesystem::path& path_to_file);

  // Installs packages already on disk, skipping the file picker that
  // InstallContent() opens. Used by the title update downloader.
  // Returns the install entries so a caller can watch them finish: the actual
  // install runs on a detached thread, so this returns immediately and the
  // entries are what say when the package has really landed. Null when nothing
  // was installed (no packages found, or every path was a flash/asset archive).
  std::shared_ptr<std::vector<Emulator::ContentInstallEntry>>
  InstallContentPackages(const std::vector<std::filesystem::path>& paths,
                         const std::string& title_update_name = "",
                         std::function<void()> on_finished = nullptr);
  // Shows the title-update selector for the given file, then launches it.
  void OpenTitleUpdateSelector(const std::filesystem::path& path,
                               uint32_t title_id);

  // What has been played, newest first, as RecentTitlesDialog draws it.
  const std::vector<RecentTitleEntry>& listed_titles() const {
    return listed_titles_;
  }
  // X in Open Recent: off both recent lists and My Games until played again.
  void RemoveRecentTitle(uint32_t title_id, const std::filesystem::path& path);
  // The recent entry for a title id, or null. The title update selector uses
  // it for the name and icon it shows beside the id.
  const RecentTitleEntry* FindRecentTitle(uint32_t title_id) const;
  void UpdateTitle();
  void SetFullscreen(bool fullscreen);
  void ToggleFullscreen();
  void SetAutoCheckForUpdates(const bool state);
  void SetInitializingShaderStorage(bool initializing);

  void TakeScreenshot();
  void ExportScreenshot(const xe::ui::RawImage& image);
  void SaveImage(const std::filesystem::path& path,
                 const xe::ui::RawImage& image);

  void UpdateCompletionNotification();

  void ToggleMousehook();
  void OpenMousehookConfig();
  // The global menu on the Guide button.
  void ToggleGuideDialog();
  void OpenCommunityDialog();
  void ToggleProfilesConfigDialog();
  void ToggleGamerpicBrowserDialog();
  // Opens it unless it is already up (the dashboard Profile app's Gamer
  // Picture row).
  void ShowGamerpicBrowserDialog() {
    if (!gamerpic_browser_dialog_) {
      ToggleGamerpicBrowserDialog();
    }
  }
  void ToggleXMPConfigDialog();
  void ToggleConsoleSettingsDialog();
  void ToggleContentListDialog();
  void ToggleFriendsDialog();
  std::filesystem::path AvatarEditorTitlePath() const;
  void OpenAvatarEditorDialog();
  void ToggleAvatarEditorDialog();
  void ShowAvatarEditorDialog();
  void ToggleXuiSceneDialog();
  void SwitchTitle();

  // Nothing to run: play the console's boot animation, then go to the dash.
  // Called from the emulator thread at startup.
  void BootToDashboard();

  // True when this run should start a fresh instance as it goes away: the
  // user chose Exit, and the guest has left launch data behind. Called from
  // the app's shutdown path.
  bool ShouldRelaunchOnExit() const;

  // Starts that fresh instance. Called at the very end of shutdown, after the
  // config is written and the hub sessions and ports are handed back, so the
  // new process never races the old one for any of them.
  void RelaunchForPendingLaunchData() const;

  // Social menu. Texts and voice mail each open the inbox in their own mode;
  // the counts in the labels and the fullscreen badge are driven by the hub's
  // notification loop, not by these being open.
  void ToggleTextMessagesDialog();
  void ToggleVoiceMessagesDialog();

  // Relabels "Texts (N)" / "VM (V)" and puts a dot next to Social when either
  // is waiting. UI thread only.
  void UpdateSocialMenu();
  void ToggleUpdaterDialog();
  void ToggleCompletionDialog();
  void ToggleNetplaySettingsDialog();
  void ToggleNetplayStatusDialog();

  void SetHotkeysState(bool enabled) { disable_hotkeys_ = !enabled; }

  void ExtractContent(const std::filesystem::path file = "");

  // Types of button functions for hotkeys.
  enum class ButtonFunctions {
    ToggleFullscreen,
    RunTitle,
    CpuTimeScalarSetHalf,
    CpuTimeScalarSetDouble,
    CpuTimeScalarReset,
    ClearGPUCache,
    ToggleControllerVibration,
    ClearMemoryPageState,
    ToggleLogging,
    IncTitleSelect,
    DecTitleSelect,
    Unknown
  };

  class ControllerHotKey {
   public:
    // If true the hotkey can be activated while a title is running, otherwise
    // false.
    bool title_passthru;

    // If true vibrate the controller after activating the hotkey, otherwise
    // false.
    bool rumble;
    std::string pretty;
    ButtonFunctions function;

    ControllerHotKey(ButtonFunctions fn = ButtonFunctions::Unknown,
                     std::string pretty = "", bool rumble = false,
                     bool active = true) {
      function = fn;
      this->pretty = pretty;
      title_passthru = active;
      this->rumble = rumble;
    }
  };

 private:
  class EmulatorWindowListener final : public ui::WindowListener,
                                       public ui::WindowInputListener {
   public:
    explicit EmulatorWindowListener(EmulatorWindow& emulator_window)
        : emulator_window_(emulator_window) {}

    void OnClosing(ui::UIEvent& e) override;
    void OnFileDrop(ui::FileDropEvent& e) override;

    void OnKeyDown(ui::KeyEvent& e) override;

    void OnMouseDown(ui::MouseEvent& e) override;
    void OnMouseUp(ui::MouseEvent& e) override;

    void OnUsbDeviceChanged(bool is_arrival) override;

   private:
    EmulatorWindow& emulator_window_;
  };

  class DisplayConfigGameConfigLoadCallback
      : public Emulator::GameConfigLoadCallback {
   public:
    DisplayConfigGameConfigLoadCallback(Emulator& emulator,
                                        EmulatorWindow& emulator_window)
        : Emulator::GameConfigLoadCallback(emulator),
          emulator_window_(emulator_window) {}

    void PostGameConfigLoad() override;

   private:
    EmulatorWindow& emulator_window_;
  };

  // Asks which title update a DLC package belongs to before installing it.
  // DLC resolves under a title update's own Content folder, so installing
  // without naming a target would put it somewhere the guest never reads.
  // Runs the supplied callback with the choices applied; the install itself
  // does not start until the user confirms.
  class DlcTargetDialog final : public ui::ImGuiDialog {
   public:
    DlcTargetDialog(
        ui::ImGuiDrawer* imgui_drawer, EmulatorWindow& emulator_window,
        std::shared_ptr<std::vector<Emulator::ContentInstallEntry>> entries,
        std::function<void()> on_confirmed)
        : ui::ImGuiDialog(imgui_drawer),
          emulator_window_(emulator_window),
          installation_entries_(entries),
          on_confirmed_(std::move(on_confirmed)) {
      window_id_ = GetWindowId();
    }

   protected:
    void OnDraw(ImGuiIO& io) override;

   private:
    uint64_t window_id_;

    EmulatorWindow& emulator_window_;
    std::shared_ptr<std::vector<Emulator::ContentInstallEntry>>
        installation_entries_;
    std::function<void()> on_confirmed_;

    // Built once on the first draw. Options are per entry because a batch can
    // span several titles, each with its own set of installed updates.
    bool initialized_ = false;
    // Close() is not necessarily immediate, so latch it - otherwise a draw
    // after the decision would fire the install a second time.
    bool done_ = false;
    std::vector<size_t> dlc_indices_;
    std::vector<std::vector<std::string>> entry_option_ids_;
    std::vector<std::vector<std::string>> entry_option_labels_;
    std::vector<int> selection_;
  };

  class ContentInstallDialog final : public ui::ImGuiDialog {
   public:
    ContentInstallDialog(
        ui::ImGuiDrawer* imgui_drawer, EmulatorWindow& emulator_window,
        std::shared_ptr<std::vector<Emulator::ContentInstallEntry>> entries,
        std::function<void()> on_finished = nullptr)
        : ui::ImGuiDialog(imgui_drawer),
          emulator_window_(emulator_window),
          installation_entries_(entries),
          on_finished_(std::move(on_finished)) {
      window_id_ = GetWindowId();
    }

    ~ContentInstallDialog() {
      for (auto& entry : *installation_entries_) {
        entry.icon_.release();
      }
    }

   protected:
    void OnDraw(ImGuiIO& io) override;

   private:
    uint64_t window_id_;

    EmulatorWindow& emulator_window_;
    std::shared_ptr<std::vector<Emulator::ContentInstallEntry>>
        installation_entries_;
    std::function<void()> on_finished_;
  };

  class DisplayConfigDialog final : public ui::ImGuiDialog {
   public:
    DisplayConfigDialog(ui::ImGuiDrawer* imgui_drawer,
                        EmulatorWindow& emulator_window)
        : ui::ImGuiDialog(imgui_drawer), emulator_window_(emulator_window) {}

   protected:
    void OnDraw(ImGuiIO& io) override;

   private:
    EmulatorWindow& emulator_window_;
  };

  class XMPConfigDialog final : public ui::ImGuiDialog {
   public:
    XMPConfigDialog(ui::ImGuiDrawer* imgui_drawer,
                    EmulatorWindow& emulator_window)
        : ui::ImGuiDialog(imgui_drawer), emulator_window_(emulator_window) {
      if (emulator_window_.emulator_->audio_media_player()) {
        volume_ = emulator_window_.emulator_->audio_media_player()
                      ->GetVolume()
                      ->load();
      }
    }

   protected:
    void OnDraw(ImGuiIO& io) override;

   private:
    EmulatorWindow& emulator_window_;
    float volume_ = 0.0f;
  };

  explicit EmulatorWindow(Emulator* emulator,
                          ui::WindowedAppContext& app_context, uint32_t width,
                          uint32_t height);

  bool Initialize();

  // For comparisons, use GetSwapPostEffectForCvarValue instead as the default
  // fallback may be used for multiple values.
  static const char* GetCvarValueForSwapPostEffect(
      gpu::CommandProcessor::SwapPostEffect effect);
  static gpu::CommandProcessor::SwapPostEffect GetSwapPostEffectForCvarValue(
      const std::string& cvar_value);
  // For comparisons, use GetGuestOutputPaintEffectForCvarValue instead as the
  // default fallback may be used for multiple values.
  static const char* GetCvarValueForGuestOutputPaintEffect(
      ui::Presenter::GuestOutputPaintConfig::Effect effect);
  static ui::Presenter::GuestOutputPaintConfig::Effect
  GetGuestOutputPaintEffectForCvarValue(const std::string& cvar_value);
  static ui::Presenter::GuestOutputPaintConfig
  GetGuestOutputPaintConfigForCvars();
  void ApplyDisplayConfigForCvars();

  void OnKeyDown(ui::KeyEvent& e);
  void OnMouseDown(const ui::MouseEvent& e);
  void ToggleFullscreenOnDoubleClick();
  void FileDrop(const std::filesystem::path& filename);
  void OnMouseUp(const ui::MouseEvent& e);
  void FileOpen();
  void FileClose();
  // Stops the running title without closing the emulator.
  void ExitTitle();
  // The guide's Leave Game: back to the dashboard when the dashboard was up
  // before this game was, otherwise the same as ExitTitle.
  void LeaveGame();

  // Drops a pending dashboard switch. Called by RunTitle, so anything the
  // user starts during the animation wins.
  void CancelPendingDashboard();
  std::filesystem::path DashboardFile(const std::string& name) const;

  // How long the boot animation plays before it is terminated and the
  // dashboard takes over. The animation loops, so something has to say when.
  static constexpr int kBootAnimationSeconds = 12;

  // The Exit menu item. Distinct from closing the window any other way: a
  // title switch left pending by the guest is only picked up at startup, so
  // exiting deliberately with one waiting relaunches instead of quitting.
  void FileExit();

  void InstallContent();

  // XNA titles are managed code and never load a guest module, so they get
  // their own shelf rather than sitting among the recently launched xex.
  void InstallXnaPackage();
  void SetupXna();
  void StartXnaSetup(std::function<void()> on_finished);
  void SetupXboxCompat();
  void OfferXboxCompatSetup(const std::string& missing_file);
  void StartXboxCompatDownload();
  void ImportXboxCompatFiles();
  void AskForInitialSetup();
  void FillXnaTitlesMenu(xe::ui::MenuItem* xna_menu);
  std::filesystem::path GetXnaLibraryPath() const;

  void ExtractZarchive();
  void CreateZarchive();
  void ShowContentDirectory();
  void DumpXLast();
  void CpuTimeScalarReset();
  void CpuTimeScalarSetHalf();
  void CpuTimeScalarSetDouble();
  void CpuBreakIntoDebugger();
  void CpuBreakIntoHostDebugger();
  void GpuTraceFrame();
  void GpuClearCaches();
  void ToggleDisplayConfigDialog();
  void ToggleControllerVibration();
  void SetDashboardColdBoot(bool enabled);
  void ShowCompatibility();
  void ShowFAQ();
  void ShowBuildCommit();
  void ShowUpdateAvailableDialog(const std::string& commit,
                                 const std::string& date);
  EmulatorWindow::ControllerHotKey ProcessControllerHotkey(int buttons);
  void VibrateController(xe::hid::InputSystem* input_sys, uint32_t user_index,
                         bool vibrate = true);
  void GamepadHotKeys();
  void ToggleGPUSetting(gpu::GPUSetting setting);
  void DisplayHotKeysConfig();

  static std::string CanonicalizeFileExtension(
      const std::filesystem::path& path);

  void RunPreviouslyPlayedTitle();
  void ShowRecentTitlesDialog();
  void ShowRecentTitlesWithTuDialog();
  // Re-reads the recent list out of played.db. The launch itself is recorded
  // by Emulator::RecordTitleLaunch, so this is the only direction.
  void LoadRecentlyLaunchedTitles();

  void ClearDialogs();

  Emulator* emulator_;
  ui::WindowedAppContext& app_context_;
  EmulatorWindowListener window_listener_;
  std::unique_ptr<ui::Window> window_;
  // shared_ptr needed for gamerpic browser
  std::shared_ptr<ui::ImGuiDrawer> imgui_drawer_;
  std::unique_ptr<DisplayConfigGameConfigLoadCallback>
      display_config_game_config_load_callback_;
  // Creation may fail, in this case immediate drawer UI must not be drawn.
  std::unique_ptr<ui::ImmediateDrawer> immediate_drawer_;

  bool emulator_initialized_ = false;
  std::atomic<bool> disable_hotkeys_ = false;

  std::string base_title_;
  bool initializing_shader_storage_ = false;

  std::shared_ptr<Updater> updater_;
  std::shared_future<CheckForUpdateInfo> update_info_;
  std::atomic<bool> cancel_request;

  // Guide button: tracked per user so a solo press can be classified as a
  // short press (the guide) or a long press (console settings).
  bool guide_button_was_pressed_[XUserMaxUserCount] = {};
  uint64_t guide_button_press_time_[XUserMaxUserCount] = {};
  bool back_button_was_pressed_[XUserMaxUserCount] = {};
  uint64_t back_button_press_time_[XUserMaxUserCount] = {};
  uint16_t last_hotkey_buttons_[XUserMaxUserCount] = {};
  static constexpr uint64_t kGuideLongPressMs = 500;  // 500ms for long press

  // Set only by the Exit menu item, never by the window's close button or
  // Alt+F4 - a deliberate exit is the only one that relaunches.
  bool exit_requested_from_menu_ = false;

  std::unique_ptr<DisplayConfigDialog> display_config_dialog_;
  std::unique_ptr<ConsoleSettingsDialog> console_settings_dialog_;
  std::unique_ptr<ContentListDialog> content_list_dialog_;
  // Storing pointers and toggling dialog state is useful for broadcasting
  // messages back to guest.
  std::unique_ptr<ProfileConfigDialog> profile_config_dialog_;

  std::unique_ptr<TitleGamerpicBrowser> gamerpic_browser_dialog_;

  std::unique_ptr<XMPConfigDialog> xmp_config_dialog_;

  std::unique_ptr<ManagerDialog> friends_manager_dialog_;

  // NOT owned. An ImGuiDialog deletes itself the frame after it closes, so a
  // unique_ptr here would free it a second time the next time the menu item
  // was used. The dialog reports its own destruction and nulls these.
  MessagesDialog* text_messages_dialog_ = nullptr;
  MessagesDialog* voice_messages_dialog_ = nullptr;
  AvatarEditorDialog* avatar_editor_dialog_ = nullptr;
  XuiSceneDialog* xui_scene_dialog_ = nullptr;
  RecentTitlesDialog* recent_titles_dialog_ = nullptr;
  GuideDialog* guide_dialog_ = nullptr;
  CommunityDialog* community_dialog_ = nullptr;

  // The thread waiting out the boot animation, and the flag that calls it
  // off. Shared, because the thread outlives the window's interest in it.
  std::unique_ptr<threading::Thread> dashboard_pending_thread_;
  std::shared_ptr<std::atomic<bool>> dashboard_pending_cancelled_;

  void OnMessagesDialogClosed(MessagesDialog** slot);

  // Owned by the main menu, not by us - kept only to relabel them as the
  // counts change.
  ui::MenuItem* social_menu_item_ = nullptr;
  ui::MenuItem* social_texts_item_ = nullptr;
  ui::MenuItem* social_vm_item_ = nullptr;

  std::unique_ptr<UpdaterDialog> updater_dialog_;

  std::unique_ptr<UpdaterCompletionDialog> updater_completion_dialog_;

  std::unique_ptr<NetplaySettingsDialog> netplay_settings_dialog_;

  std::unique_ptr<NetplayStatusDialog> netplay_status_dialog_;

  std::vector<RecentTitleEntry> recently_launched_titles_;
  std::vector<RecentTitleEntry> listed_titles_;

 public:
  // Media id recorded for a game the last time it was launched, or empty if it
  // has never been launched by this build. Saves re-parsing the XEX.
  std::string GetRecentMediaId(const std::filesystem::path& path) const;

 private:
  // How many of the most recent titles the controller hotkey title selection
  // cycles through: recent_titles_entry_amount, or all of them when it is 0.
  size_t HotkeyTitleCount() const;
};

}  // namespace app
}  // namespace xe

#endif  // XENIA_APP_EMULATOR_WINDOW_H_
