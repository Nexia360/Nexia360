/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_UI_IMGUI_DRAWER_H_
#define XENIA_UI_IMGUI_DRAWER_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "third_party/imgui/imgui.h"
#include "xenia/hid/input_system.h"
#include "xenia/ui/immediate_drawer.h"
#include "xenia/ui/presenter.h"
#include "xenia/ui/ui_focus_manager.h"
#include "xenia/ui/window.h"
#include "xenia/ui/window_listener.h"

struct ImDrawData;
struct ImGuiContext;
struct ImGuiIO;
enum ImGuiKey : int;

namespace xe {
namespace ui {

class ImGuiDialog;
class ImGuiNotification;
class KeyboardDialog;
class Window;

using IconsData = std::map<uint32_t, std::span<const uint8_t>>;

constexpr ImVec2 default_image_icon_size = ImVec2(64.f, 64.f);

class ImGuiDrawer : public WindowInputListener, public UIDrawer {
 public:
  ImGuiDrawer(Window* window, size_t z_order);
  ~ImGuiDrawer();

  ImGuiIO& GetIO();

  void AddDialog(ImGuiDialog* dialog);
  void RemoveDialog(ImGuiDialog* dialog);

  void AddNotification(ImGuiNotification* notification);
  void RemoveNotification(ImGuiNotification* notification);

  // SetPresenter may be called from the destructor.
  void SetPresenter(Presenter* new_presenter);
  void SetImmediateDrawer(ImmediateDrawer* new_immediate_drawer);
  void SetPresenterAndImmediateDrawer(Presenter* new_presenter,
                                      ImmediateDrawer* new_immediate_drawer) {
    SetPresenter(new_presenter);
    SetImmediateDrawer(new_immediate_drawer);
  }

  void Draw(UIDrawContext& ui_draw_context) override;

  // So another UI drawer can be attached to the same surface.
  Presenter* presenter() const { return presenter_; }
  ImmediateDrawer* immediate_drawer() const { return immediate_drawer_; }

  void ClearDialogs();
  void EnableNotifications(bool enable) { are_notifications_enabled_ = enable; }

  std::unique_ptr<ImmediateTexture> LoadImGuiIcon(
      std::span<const uint8_t> data);
  std::map<uint32_t, std::unique_ptr<ImmediateTexture>> LoadIcons(
      IconsData data);

  ImmediateTexture* GetNotificationIcon(uint8_t user_index) {
    if (user_index >= notification_icon_textures_.size()) {
      user_index = 0;
    }
    return notification_icon_textures_.at(user_index).get();
  }

  ImmediateTexture* GetLockedAchievementIcon() {
    return locked_achievement_icon_.get();
  }

  ImmediateTexture* GetLoadingTileIcon() { return loading_tile_icon_.get(); }

  // THE ONLY SAFE WAY FOR A DIALOG TO FREE A TEXTURE. ImGui records draw
  // commands holding a raw ImmediateTexture*, and they are not consumed until
  // RenderDrawLists later in the SAME paint - while ImGuiDialog::Draw deletes
  // a closing dialog the moment its OnDraw returns, well before that. Freeing
  // a texture from a dialog destructor therefore hands D3D12 a dead pointer.
  // Textures parked here are released once the frame has been rendered.
  void ReleaseTextureDeferred(std::unique_ptr<ImmediateTexture> texture) {
    if (texture) {
      textures_pending_release_.push_back(std::move(texture));
    }
  }

  ImFont* GetTitleFont() {
    if (!GetIO().Fonts->Fonts[1]->IsLoaded()) {
      return GetIO().Fonts->Fonts[0];
    }
    return GetIO().Fonts->Fonts[1];
  }

  void LoadInputSystem(hid::InputSystem* input_system);
  void SetGuideButtonAction(std::function<void(uint8_t)> func);

  bool IsAnyDialogOpen() const { return !dialogs_.empty(); };

  // Called with true when the first dialog opens and false when the last one
  // closes. The emulator uses it to keep the pad away from the guest while any
  // host dialog is on screen - the dialog and the title read the same pad.
  void SetDialogPresenceCallback(std::function<void(bool)> callback) {
    dialog_presence_callback_ = std::move(callback);
  }

  // Controller navigation support (Nexia)
  bool IsControllerNavigationEnabled() const {
    return controller_navigation_enabled_;
  }
  void SetControllerNavigationEnabled(bool enabled) {
    controller_navigation_enabled_ = enabled;
  }

  // Get the UI Focus Manager for dialog navigation (Nexia)
  UIFocusManager* GetFocusManager() { return &focus_manager_; }

  // THE DIALOG STACK. dialogs_ is append-ordered, so the last entry is the
  // most recently opened - opening a child pushes it, closing pops it, and
  // whatever was underneath becomes the top again. A modal dialog that is not
  // the top must suspend itself: ImGui allows one popup per level, and a
  // suspended parent that keeps drawing would fight its own child for the slot.
  ImGuiDialog* GetTopDialog() const {
    return dialogs_.empty() ? nullptr : dialogs_.back();
  }

  // Shut the input gate. Called automatically when a dialog is added; also
  // available to anything that opens a menu without adding a dialog.
  void CloseInputGate() {
    input_gate_closed_ = true;
    gate_suppressing_ = true;
  }

  // True while the gate is swallowing input.
  bool IsInputGateClosed() const { return input_gate_closed_; }

  // Show on-screen keyboard for text input fields when using controller (Nexia)
  void CheckAndShowKeyboardForTextInput();

 protected:
  void OnKeyDown(KeyEvent& e) override;
  void OnKeyUp(KeyEvent& e) override;
  void OnKeyChar(KeyEvent& e) override;
  void OnMouseDown(MouseEvent& e) override;
  void OnMouseMove(MouseEvent& e) override;
  void OnMouseUp(MouseEvent& e) override;
  void OnMouseWheel(MouseEvent& e) override;
  void OnTouchEvent(TouchEvent& e) override;
  // For now, no need for OnDpiChanged because redrawing is done continuously.

 private:
  void Initialize();
  void InitializeFonts(const float font_size);
  bool LoadCustomFont(ImGuiIO& io, ImFontConfig& font_config, float font_size);
  bool LoadWindowsFont(ImGuiIO& io, ImFontConfig& font_config, float font_size);
  bool LoadJapaneseFont(ImGuiIO& io, float font_size);

  void SetupNotificationTextures();
  void SetupFontTexture();

  void RenderDrawLists(ImDrawData* data, UIDrawContext& ui_draw_context);

  void ClearInput();
  void OnKey(KeyEvent& e, bool is_down);
  void UpdateMousePosition(float x, float y);
  void SwitchToPhysicalMouseAndUpdateMousePosition(const MouseEvent& e);

  bool IsDrawingDialogs() const { return dialog_loop_next_index_ != SIZE_MAX; }
  void DetachIfLastWindowRemoved();
  void UpdateGamepads();

  std::optional<ImGuiKey> VirtualKeyToImGuiKey(VirtualKey vkey);

  // Controller support (Nexia)
  bool IsControllerKey(VirtualKey vkey) const;
  void PollXInput();

  Window* window_;
  size_t z_order_;

  ImGuiContext* internal_state_ = nullptr;
  hid::InputSystem* input_system_ = nullptr;

  std::function<void(uint8_t)> onGuidePressFunction_;
  std::function<void(bool)> dialog_presence_callback_;
  // All currently-attached dialogs that get drawn.
  std::vector<ImGuiDialog*> dialogs_;

  // All queued notifications. Notification at index 0 is currently presented
  // one.
  std::vector<ImGuiNotification*> notifications_;
  // Using an index, not an iterator, because after the erasure, the adjustment
  // must be done for the vector element indices that would be in the iterator
  // range that would be invalidated.
  // SIZE_MAX if not currently in the dialog loop.
  size_t dialog_loop_next_index_ = SIZE_MAX;

  Presenter* presenter_ = nullptr;

  ImmediateDrawer* immediate_drawer_ = nullptr;
  // Resources specific to an immediate drawer - must be destroyed before
  // detaching the presenter.
  std::unique_ptr<ImmediateTexture> font_texture_;
  std::unique_ptr<ImmediateTexture> locked_achievement_icon_;
  std::unique_ptr<ImmediateTexture> loading_tile_icon_;

  std::vector<std::unique_ptr<ImmediateTexture>> notification_icon_textures_;

  // Freed after the frame that may still reference them has been rendered -
  // see ReleaseTextureDeferred.
  std::vector<std::unique_ptr<ImmediateTexture>> textures_pending_release_;

  // If there's an active pointer, the ImGui mouse is controlled by this touch.
  // If it's TouchEvent::kPointerIDNone, the ImGui mouse is controlled by the
  // mouse.
  uint32_t touch_pointer_id_ = TouchEvent::kPointerIDNone;
  // Whether after the next frame (since the mouse up event needs to be handled
  // with the correct mouse position still), the ImGui mouse position should be
  // reset (for instance, after releasing a touch), so it's not hovering over
  // anything.
  bool reset_mouse_position_after_next_frame_ = false;

  double frame_time_tick_frequency_;
  uint64_t last_frame_time_ticks_;

  bool are_notifications_enabled_ = true;

  // === Nexia controller navigation state ===
  bool controller_navigation_enabled_ = false;

  // UI Focus Manager for gamepad dialog navigation
  UIFocusManager focus_manager_;

  // Active on-screen keyboard dialog (if any)
  KeyboardDialog* active_keyboard_dialog_ = nullptr;

  // Rising-edge tracking for auto-showing the OSK when a text field activates.
  bool prev_want_text_input_ = false;

  // Guide button handling
  bool guide_button_pressed_ = false;
  uint64_t guide_button_press_time_ = 0;
  static constexpr uint64_t kGuideLongPressMs = 500;  // 500ms for long press

  // Callbacks for guide button
  std::function<void(uint32_t)> on_guide_short_press_;  // user_index
  std::function<void(uint32_t)> on_guide_long_press_;   // user_index

  // Gamepad button states - tracked internally, not sent to ImGui
  bool gamepad_a_pressed_ = false;
  bool gamepad_b_pressed_ = false;
  bool gamepad_back_pressed_ = false;
  bool gamepad_start_pressed_ = false;
  bool gamepad_buttons_were_pressed_ = false;

  // Previous frame button states for release detection
  bool gamepad_a_was_pressed_ = false;
  bool gamepad_b_was_pressed_ = false;
  bool gamepad_back_was_pressed_ = false;

  // "Just released" flags - set for one frame when button released
  bool gamepad_a_just_released_ = false;
  bool gamepad_b_just_released_ = false;
  bool gamepad_back_just_released_ = false;

  // Input gate. Shut whenever a dialog is added; reopens only once the
  // controller reports nothing at all - no button, trigger, d-pad or stick.
  // Until then no gamepad input reaches ImGui or any dialog, so the press that
  // opened the dialog can never act inside it.
  bool input_gate_closed_ = false;
  bool gate_suppressing_ = false;

  // ImGui popup stack depth last frame, to notice nested modals opening.
  int last_open_popup_count_ = 0;
  bool popup_dismissed_this_frame_ = false;

  // Previous d-pad/stick state, so only the rising edge reaches ImGui and
  // navigation never repeats while a direction is held.
  bool prev_dpad_up_ = false;
  bool prev_dpad_down_ = false;
  bool prev_dpad_left_ = false;
  bool prev_dpad_right_ = false;
  bool prev_lstick_up_ = false;
  bool prev_lstick_down_ = false;
  bool prev_lstick_left_ = false;
  bool prev_lstick_right_ = false;

  // The sticks as this frame's poll saw them, so a dialog that wants an
  // analog value has it without opening its own connection to the pad. Zeroed
  // while the gate is shut, like everything else.
  // The raw button word this frame's poll read, so a dialog can tell a button
  // the pad never sent from one something else swallowed.
  uint16_t gamepad_buttons_ = 0;

  // The triggers as this frame's poll saw them; the focus manager carries the
  // buttons and the d-pad but not these.
  bool gamepad_left_trigger_ = false;
  bool gamepad_right_trigger_ = false;

  float gamepad_left_stick_x_ = 0.0f;
  float gamepad_left_stick_y_ = 0.0f;
  float gamepad_right_stick_x_ = 0.0f;
  float gamepad_right_stick_y_ = 0.0f;

  // Close request - set when Back/B pressed, cleared when all buttons released
  bool gamepad_close_requested_ = false;

  // Gamepad button release callback system
  std::function<void()> pending_gamepad_callback_;

 public:
  void SetGuideButtonCallbacks(std::function<void(uint32_t)> short_press,
                               std::function<void(uint32_t)> long_press) {
    on_guide_short_press_ = short_press;
    on_guide_long_press_ = long_press;
  }

  // Query current button states (for dialogs to check)
  bool IsGamepadAPressed() const { return gamepad_a_pressed_; }
  bool IsGamepadBPressed() const { return gamepad_b_pressed_; }
  bool IsGamepadBackPressed() const { return gamepad_back_pressed_; }
  bool IsGamepadStartPressed() const { return gamepad_start_pressed_; }

  // The sticks, -1 to 1, y positive upwards. A dialog that needs an analog
  // reading takes it from here rather than polling the pad itself; a second
  // reader sees none of the gating this one applies.
  uint16_t GamepadButtons() const { return gamepad_buttons_; }

  bool IsGamepadLeftTriggerPressed() const { return gamepad_left_trigger_; }
  bool IsGamepadRightTriggerPressed() const { return gamepad_right_trigger_; }

  float GamepadLeftStickX() const { return gamepad_left_stick_x_; }
  float GamepadLeftStickY() const { return gamepad_left_stick_y_; }
  float GamepadRightStickX() const { return gamepad_right_stick_x_; }
  float GamepadRightStickY() const { return gamepad_right_stick_y_; }
  bool IsAnyGamepadActionPressed() const {
    return gamepad_a_pressed_ || gamepad_b_pressed_ || gamepad_back_pressed_ ||
           gamepad_start_pressed_;
  }

  // Check if button was just released this frame
  bool WasGamepadAJustReleased() const { return gamepad_a_just_released_; }
  bool WasGamepadBJustReleased() const { return gamepad_b_just_released_; }
  bool WasGamepadBackJustReleased() const {
    return gamepad_back_just_released_;
  }
  bool WasGamepadCloseReleased() const {
    return (gamepad_b_just_released_ || gamepad_back_just_released_) &&
           !popup_dismissed_this_frame_;
  }

  // Helper: Check if a button should be "clicked" via gamepad
  // Call this AFTER drawing a button with ImGui::Button()
  // Returns true if A was just released AND the button is focused
  bool GamepadButtonActivated() const {
    return gamepad_a_just_released_ && ImGui::IsItemFocused();
  }

  // Request close - call when Back/B pressed
  void RequestGamepadClose() { gamepad_close_requested_ = true; }

  // Check if close requested AND all buttons released (safe to close)
  bool ShouldCloseFromGamepad() {
    if (gamepad_close_requested_ && !IsAnyGamepadActionPressed()) {
      gamepad_close_requested_ = false;
      return true;
    }
    return false;
  }

  // Check if close is pending (buttons still held)
  bool IsGamepadClosePending() const { return gamepad_close_requested_; }

  // Queue a callback to be fired when all gamepad buttons are released
  void QueueGamepadCallback(std::function<void()> callback) {
    pending_gamepad_callback_ = callback;
  }

  // Check if a gamepad callback is pending
  bool HasPendingGamepadCallback() const {
    return pending_gamepad_callback_ != nullptr;
  }
};

}  // namespace ui
}  // namespace xe

#endif  // XENIA_UI_IMGUI_DRAWER_H_
