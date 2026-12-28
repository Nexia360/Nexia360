/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/ui/create_profile_ui.h"
#include "xenia/emulator.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/xam/ui/gamercard_ui.h"
#include "xenia/kernel/xam/user_settings.h"
#include "xenia/ui/keyboard_ui.h"
#include "xenia/ui/resources.h"

namespace xe {
namespace kernel {
namespace xam {
namespace ui {

namespace {

bool CreateProfileFromArgs(Emulator* emulator, CreateProfileUIArgs& args,
                           bool sign_in, uint64_t* out_xuid) {
  auto profile_manager =
      emulator->kernel_state()->xam_state()->profile_manager();

  uint32_t reserved_flags = 0;

  if (args.live_enabled) {
    reserved_flags |= X_XAMACCOUNTINFO::AccountReservedFlags::kLiveEnabled;
  }

  uint64_t created_profile_xuid = 0;

  bool created = profile_manager->CreateProfile(
      std::string(args.gamertag), sign_in, args.migration, reserved_flags,
      &created_profile_xuid);

  if (!created) {
    return false;
  }

  if (args.migration) {
    emulator->DataMigration(0xB13EBABEBABEBABE);
  }

  // Update gamerpic on profile creation.
  // If 4 profiles are signed in then we must sign out last profile in order
  // to update newly created profile gamerpic.
  uint64_t last_user_profile_xuid = 0;
  const uint8_t last_user_index = XUserMaxUserCount - 1;

  if (profile_manager->SignedInProfilesCount() == XUserMaxUserCount) {
    auto last_user_profile = profile_manager->GetProfile(last_user_index);

    last_user_profile_xuid = last_user_profile->xuid();

    profile_manager->Logout(last_user_index);
    last_user_profile = nullptr;
  }

  profile_manager->Login(created_profile_xuid);

  const auto created_user_profile =
      profile_manager->GetProfile(created_profile_xuid);

  if (args.live_enabled) {
    kernel_state()->xam_state()->user_tracker()->SetupDefaultProfileSettings(
        created_profile_xuid);
  }

  if (args.downloaded_gamerpics.valid() && args.gamerpic_key.has_value()) {
    const gamerpics_pair gamerpics = args.downloaded_gamerpics.get();
    const GamerPictureKey key = args.gamerpic_key.value();

    const auto user_tracker = kernel_state()->xam_state()->user_tracker();

    user_tracker->UpdateUserGamerpic(
        created_user_profile->xuid(), key.GetTitleId(), key.GetBigTileId(),
        key.GetSmallTileId(), gamerpics.first, gamerpics.second);

    if (!sign_in) {
      const uint8_t created_user_index =
          emulator->kernel_state()
              ->xam_state()
              ->GetUserIndexAssignedToProfileFromXUID(created_profile_xuid);

      profile_manager->Logout(created_user_index);
    }
  }

  if (last_user_profile_xuid) {
    profile_manager->Login(last_user_profile_xuid);
  }

  if (out_xuid) {
    *out_xuid = created_profile_xuid;
  }
  return true;
}

}  // namespace

CreateProfileUI::~CreateProfileUI() { CloseConsoleScreen(); }

void CreateProfileUI::CloseConsoleScreen() {
  if (!screen_) {
    return;
  }
  if (auto* overlay = xui::SharedOverlay()) {
    overlay->Remove(screen_.get());
  }
  screen_.reset();
}

void CreateProfileUI::AskForName(const std::string& title) {
  create_profile_args_.keyboard_open = true;
  auto* keyboard = xe::ui::KeyboardDialog::ShowKeyboard(
      imgui_drawer(), title, std::string(create_profile_args_.gamertag),
      xe::ui::KeyboardDialog::InputType::kText, nullptr, "CreateProfileUI",
      "OnScreenKeyboard");
  keyboard->set_close_callback([this, keyboard]() {
    auto& args = create_profile_args_;
    args.keyboard_open = false;
    if (keyboard->was_cancelled()) {
      pending_close_ = true;
      return;
    }
    const std::string& result = keyboard->result_text();
    args.valid_gamertag = emulator_->kernel_state()
                              ->xam_state()
                              ->profile_manager()
                              ->IsGamertagValid(result);
    xe::string_util::copy_truncating(args.gamertag, result,
                                     sizeof(args.gamertag));
  });
}

void CreateProfileUI::DrawConsoleScreens(ImGuiIO& io) {
  auto& args = create_profile_args_;
  if (args.keyboard_open) {
    return;
  }

  if (!screen_) {
    if (!args.valid_gamertag) {
      AskForName(args.gamertag[0]
                     ? "Use 1-15 letters and numbers, starting with a letter"
                     : "Enter Profile Name");
      return;
    }
    screen_ = std::make_unique<xui::CreateProfileScreen>(args.gamertag);
    auto* overlay = xui::SharedOverlay();
    if (!overlay || !overlay->Push(screen_.get())) {
      screen_.reset();
      use_console_screens_ = false;
      return;
    }
    picture_shown_ = false;
    imgui_drawer()->CloseInputGate();
    return;
  }

  if (!picture_shown_ && args.downloaded_gamerpics.valid() &&
      args.downloaded_gamerpics.wait_for(0s) == std::future_status::ready) {
    screen_->SetGamerPicture(args.downloaded_gamerpics.get().first);
    picture_shown_ = true;
  }

  const auto& input =
      imgui_drawer()->GetFocusManager()->XamInputFocus("CreateProfileUI");
  if (input.NavUp() || ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
    screen_->MoveFocus(-1);
  }
  if (input.NavDown() || ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
    screen_->MoveFocus(1);
  }
  if (input.Activated() || ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
      ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)) {
    screen_->Activate();
  } else if (input.ShouldClose() ||
             ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
    screen_->Cancel();
  }

  using Choice = xui::CreateProfileScreen::Choice;
  const Choice choice = screen_->choice();
  if (choice == Choice::kPending) {
    return;
  }
  CloseConsoleScreen();

  if (choice == Choice::kBack) {
    args.valid_gamertag = false;
    AskForName("Enter Profile Name");
    return;
  }

  auto profile_manager =
      emulator_->kernel_state()->xam_state()->profile_manager();
  const uint32_t signed_in = profile_manager->SignedInProfilesCount();
  const bool customize =
      choice == Choice::kCustomize && signed_in < XUserMaxUserCount;

  uint64_t xuid = 0;
  const bool created =
      CreateProfileFromArgs(emulator_, args, customize || !signed_in, &xuid);
  pending_close_ = true;
  imgui_drawer()->GetFocusManager()->UIDropFocus("CreateProfileUI");
  if (!created) {
    xe::ui::ImGuiDialog::ShowMessageBox(imgui_drawer(), "Create Profile",
                                        "The profile could not be saved.");
  } else if (customize) {
    new GamercardUI(emulator_->display_window(), imgui_drawer(),
                    emulator_->kernel_state(), xuid);
  }
}

void CreateProfileUI::OnDraw(ImGuiIO& io) {
  auto* drawer = imgui_drawer();
  auto* focus_manager = drawer->GetFocusManager();

  // UIFocusManager: Wait for button release before closing
  // This prevents input bleed to the parent dialog
  if (pending_close_) {
    if (!drawer->IsAnyGamepadActionPressed()) {
      focus_manager->UIDropFocus("CreateProfileUI");
      Close();
    }
    return;
  }

  if (!started_) {
    started_ = true;
    use_console_screens_ = xui::CreateProfileScreen::IsInstalled();
    if (use_console_screens_) {
      focus_manager->UISetFocus("CreateProfileUI");
    }
  }
  if (use_console_screens_) {
    DrawConsoleScreens(io);
    return;
  }

  // While the on-screen keyboard is open, keep this dialog alive but do NOT
  // draw the "Create Profile" popup. The keyboard is its own modal popup; ImGui
  // closes a same-level popup when another opens, so drawing both fights and
  // tears this dialog down (losing the entered name). Force a re-open once the
  // keyboard closes - keyboard_open is cleared in the keyboard's close callback
  // (which also writes the entered gamertag into args.gamertag).
  if (create_profile_args_.keyboard_open) {
    create_profile_args_.dialog_open = false;
    return;
  }

  if (!create_profile_args_.dialog_open) {
    focus_manager->UISetFocus("CreateProfileUI");
    ImGui::OpenPopup("Create Profile");
    create_profile_args_.dialog_open = true;
  }

  const auto& input = focus_manager->XamInputFocus("CreateProfileUI");

  if (input.ShouldClose()) {
    create_profile_args_.dialog_open = false;
    pending_close_ = true;
    return;
  }

  if (!xeDrawCreateProfile(imgui_drawer(), emulator_, create_profile_args_)) {
    pending_close_ = true;
  }
}

void CreateProfileUI::Initialize() {
  const auto gamerpic_key = GetDefaultGamerPictureKey();

  if (gamerpic_key.has_value()) {
    create_profile_args_.gamerpic_key = gamerpic_key;
    create_profile_args_.downloaded_gamerpics =
        kernel_state()->GetXboxLiveAPI()->DownloadCompleteGamerpic(
            gamerpic_key.value());
  }
}

std::optional<GamerPictureKey> CreateProfileUI::GetDefaultGamerPictureKey() {
  const auto default_picture_key = std::find_if(
      default_setting_values.cbegin(), default_setting_values.cend(),
      [](const UserSetting& setting) {
        return setting.get_setting_id() ==
               static_cast<uint32_t>(
                   UserSettingId::XPROFILE_GAMERCARD_PICTURE_KEY);
      });

  if (default_picture_key == default_setting_values.cend()) {
    return std::nullopt;
  }

  const UserSetting setting = *default_picture_key;

  const auto gamerpic_key = *reinterpret_cast<const GamerPictureKey*>(
      xe::to_utf8(std::get<std::u16string>(setting.get_host_data())).c_str());

  return gamerpic_key;
}

bool xeDrawCreateProfile(xe::ui::ImGuiDrawer* imgui_drawer, Emulator* emulator,
                         CreateProfileUIArgs& args) {
  auto profile_manager =
      emulator->kernel_state()->xam_state()->profile_manager();

  if (!ImGui::BeginPopupModal("Create Profile", &args.dialog_open,
                              ImGuiWindowFlags_NoCollapse |
                                  ImGuiWindowFlags_AlwaysAutoResize |
                                  ImGuiWindowFlags_HorizontalScrollbar)) {
    return false;
  }

  const float window_width = ImGui::GetContentRegionAvail().x;

  float btn_height = 25;
  float btn_width =
      (window_width * 0.5f) - (ImGui::GetStyle().ItemSpacing.x * 0.5f);
  ImVec2 half_width_btn = ImVec2(btn_width, btn_height);

  if (args.downloaded_gamerpics.valid() &&
      args.downloaded_gamerpics.wait_for(0s) == std::future_status::ready) {
    const std::pair<std::vector<uint8_t>, std::vector<uint8_t>> gamerpics =
        args.downloaded_gamerpics.get();

    args.big_gamerpic_texture = imgui_drawer->LoadImGuiIcon(gamerpics.first);
  }

  ImTextureID gamerpic =
      reinterpret_cast<ImTextureID>(imgui_drawer->GetLoadingTileIcon());

  if (args.big_gamerpic_texture) {
    gamerpic = reinterpret_cast<ImTextureID>(args.big_gamerpic_texture.get());
  }

  ImGui::Image(gamerpic, xe::ui::default_image_icon_size);

  ImGui::SameLine();

  ImGui::BeginGroup();

  ImGui::TextUnformatted("Gamertag:");

  // Gamertag entry goes through the on-screen keyboard so it works with a
  // controller. The result is written straight back into args.gamertag (owned
  // by the dialog), so it survives the keyboard stealing ImGui focus - the
  // generic char-injection path can't reach this field once the OSK closes.
  const std::string gamertag_display =
      args.gamertag[0] ? std::string(args.gamertag) : "(click to enter)";
  if (ImGui::Button(gamertag_display.c_str(), ImVec2(200, 0)) &&
      !args.keyboard_open) {
    args.keyboard_open = true;
    CreateProfileUIArgs* args_ptr = &args;
    auto* profile_manager_ptr = profile_manager;
    auto* keyboard = xe::ui::KeyboardDialog::ShowKeyboard(
        imgui_drawer, "Enter Gamertag", std::string(args.gamertag),
        xe::ui::KeyboardDialog::InputType::kText, nullptr, "CreateProfileUI",
        "OnScreenKeyboard");
    keyboard->set_close_callback([args_ptr, profile_manager_ptr, keyboard]() {
      if (!keyboard->was_cancelled()) {
        const std::string& result = keyboard->result_text();
        size_t i = 0;
        for (; i + 1 < sizeof(args_ptr->gamertag) && i < result.size(); ++i) {
          args_ptr->gamertag[i] = result[i];
        }
        args_ptr->gamertag[i] = '\0';
        args_ptr->valid_gamertag = profile_manager_ptr->IsGamertagValid(
            std::string(args_ptr->gamertag));
      }
      args_ptr->keyboard_open = false;
    });
  }

  ImGui::Checkbox("Xbox Live Enabled", &args.live_enabled);

  ImGui::EndGroup();

  ImGui::BeginDisabled(!args.valid_gamertag);
  if (ImGui::Button("Create", half_width_btn)) {
    CreateProfileFromArgs(emulator, args,
                          profile_manager->GetAccountCount() == 0, nullptr);
    std::ranges::fill(args.gamertag, '\0');
    ImGui::CloseCurrentPopup();
  }
  ImGui::EndDisabled();
  ImGui::SameLine();

  if (ImGui::Button("Cancel", half_width_btn)) {
    std::ranges::fill(args.gamertag, '\0');
    ImGui::CloseCurrentPopup();
  }

  ImGui::EndPopup();

  return true;
}

}  // namespace ui
}  // namespace xam
}  // namespace kernel
}  // namespace xe
