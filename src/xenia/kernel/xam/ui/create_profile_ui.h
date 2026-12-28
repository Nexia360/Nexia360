/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_UI_CREATE_PROFILE_UI_H_
#define XENIA_KERNEL_XAM_UI_CREATE_PROFILE_UI_H_

#include "xenia/kernel/xam/xam_ui.h"
#include "xenia/kernel/xam/xui_create_profile.h"

#include <future>

namespace xe {
namespace kernel {
namespace xam {
namespace ui {

struct CreateProfileUIArgs {
  bool dialog_open = false;
  bool migration = false;
  char gamertag[16] = {};
  bool live_enabled = true;
  bool valid_gamertag = false;
  // True while the on-screen keyboard for the gamertag is open (prevents
  // re-opening it every frame).
  bool keyboard_open = false;
  std::shared_future<std::pair<std::vector<uint8_t>, std::vector<uint8_t>>>
      downloaded_gamerpics;
  std::unique_ptr<xe::ui::ImmediateTexture> big_gamerpic_texture;
  std::optional<GamerPictureKey> gamerpic_key;
};

class CreateProfileUI final : public XamDialog {
 public:
  CreateProfileUI(xe::ui::ImGuiDrawer* imgui_drawer, Emulator* emulator,
                  bool with_migration = false)
      : XamDialog(imgui_drawer), emulator_(emulator) {
    create_profile_args_.migration = with_migration;
    Initialize();
  }

  ~CreateProfileUI();

  static std::optional<GamerPictureKey> GetDefaultGamerPictureKey();

 private:
  void OnDraw(ImGuiIO& io) override;

  void Initialize();
  void DrawConsoleScreens(ImGuiIO& io);
  void AskForName(const std::string& title);
  void CloseConsoleScreen();

  Emulator* emulator_;
  bool pending_close_ = false;
  bool started_ = false;
  bool use_console_screens_ = false;
  bool picture_shown_ = false;
  std::unique_ptr<xui::CreateProfileScreen> screen_;
  CreateProfileUIArgs create_profile_args_ = {};
};

bool xeDrawCreateProfile(xe::ui::ImGuiDrawer* imgui_drawer, Emulator* emulator,
                         CreateProfileUIArgs& args);

}  // namespace ui
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif
