/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/xam_ui.h"

#include <cstring>
#include <map>
#include <mutex>

#include "xenia/app/emulator_window.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/png_utils.h"
#include "xenia/base/system.h"
#include "xenia/base/utf8.h"
#include "xenia/emulator.h"
#include "xenia/hid/input_system.h"
#include "xenia/kernel/XLiveAPI.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/friends_util.h"
#include "xenia/kernel/util/nexia_party.h"
#include "xenia/kernel/util/played_db.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/util/title_update_manager.h"
#include "xenia/kernel/xam/system_ui_host.h"
#include "xenia/kernel/xam/xam_content_device.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xui_assets.h"
#include "xenia/kernel/xam/xui_game_library.h"
#include "xenia/ui/file_picker.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/imgui_guest_notification.h"
#include "xenia/ui/imgui_host_notification.h"
#include "xenia/ui/keyboard_ui.h"

#include "xenia/kernel/xam/ui/community_sessions_ui.h"
#include "xenia/kernel/xam/ui/create_profile_ui.h"
#include "xenia/kernel/xam/ui/friends_ui.h"
#include "xenia/kernel/xam/ui/game_achievements_ui.h"
#include "xenia/kernel/xam/ui/gamercard_from_xuid_ui.h"
#include "xenia/kernel/xam/ui/gamercard_ui.h"
#include "xenia/kernel/xam/ui/passcode_ui.h"
#include "xenia/kernel/xam/ui/signin_ui.h"
#include "xenia/kernel/xam/ui/title_info_ui.h"

DEFINE_bool(storage_selection_dialog, false,
            "Show storage device selection dialog when the game requests it.",
            "UI");

DEFINE_bool(create_profile_xex, false,
            "Run the console's own createprofile.xex when the dashboard asks "
            "for a new profile. Experimental.",
            "UI");

DECLARE_int32(license_mask);

DECLARE_int32(network_mode);

DECLARE_bool(upnp);

constexpr std::chrono::milliseconds kUIDelayMillis(200);

namespace xe {
namespace kernel {
namespace xam {
// TODO(gibbed): This is all one giant WIP that seems to work better than the
// previous immediate synchronous completion of dialogs.
//
// The deferred execution of dialog handling is done in such a way that there is
// a pre-, peri- (completion), and post- callback steps.
//
// pre();
// result = completion();
// CompleteOverlapped(result);
// post();
//
// There are games that are batshit insane enough to wait for the X_OVERLAPPED
// to be completed (ie not X_ERROR_PENDING) before creating a listener to
// receive a notification, which is why we have distinct pre- and post- steps.
//
// We deliberately delay the XN_SYS_UI = false notification to give games time
// to create a listener (if they're insane enough do this).
template <typename T>
X_RESULT xeXamDispatchDialog(T* dialog,
                             std::function<X_RESULT(T*)> close_callback,
                             uint32_t overlapped) {
  auto pre = []() {
    kernel_state()->BroadcastNotification(kXNotificationSystemUI, true);
  };
  auto run = [dialog, close_callback]() -> X_RESULT {
    X_RESULT result;
    dialog->set_close_callback([&dialog, &result, &close_callback]() {
      result = close_callback(dialog);
    });
    xe::threading::Fence fence;
    xe::ui::WindowedAppContext& app_context =
        kernel_state()->emulator()->display_window()->app_context();
    if (app_context.CallInUIThreadSynchronous(
            [&dialog, &fence]() { dialog->Then(&fence); })) {
      fence.Wait();
      kernel_state()->xam_state()->is_xam_dialog_present_.store(false);
    } else {
      delete dialog;
    }
    // dialog should be deleted at this point!
    return result;
  };
  auto post = []() {
    std::jthread t([] {
      xe::threading::Sleep(kUIDelayMillis);
      kernel_state()->BroadcastNotification(kXNotificationSystemUI, false);
    });
    t.detach();
  };
  if (!overlapped) {
    pre();
    auto result = run();
    post();
    return result;
  } else {
    kernel_state()->CompleteOverlappedDeferred(run, overlapped, pre, post);
    return X_ERROR_IO_PENDING;
  }
}

template <typename T>
X_RESULT xeXamDispatchDialogEx(
    T* dialog, std::function<X_RESULT(T*, uint32_t&, uint32_t&)> close_callback,
    uint32_t overlapped) {
  auto pre = []() {
    kernel_state()->BroadcastNotification(kXNotificationSystemUI, true);
  };
  auto run = [dialog, close_callback](uint32_t& extended_error,
                                      uint32_t& length) -> X_RESULT {
    auto display_window = kernel_state()->emulator()->display_window();
    X_RESULT result;
    dialog->set_close_callback(
        [&dialog, &result, &extended_error, &length, &close_callback]() {
          result = close_callback(dialog, extended_error, length);
        });
    xe::threading::Fence fence;
    if (display_window->app_context().CallInUIThreadSynchronous(
            [&dialog, &fence]() { dialog->Then(&fence); })) {
      fence.Wait();
      kernel_state()->xam_state()->is_xam_dialog_present_.store(false);
    } else {
      delete dialog;
    }
    // dialog should be deleted at this point!
    return result;
  };
  auto post = []() {
    xe::threading::Sleep(kUIDelayMillis);
    kernel_state()->BroadcastNotification(kXNotificationSystemUI, false);
  };
  if (!overlapped) {
    pre();
    uint32_t extended_error, length;
    auto result = run(extended_error, length);
    post();
    // TODO(gibbed): do something with extended_error/length?
    return result;
  } else {
    kernel_state()->CompleteOverlappedDeferredEx(run, overlapped, pre, post);
    return X_ERROR_IO_PENDING;
  }
}

X_RESULT xeXamDispatchHeadless(std::function<X_RESULT()> run_callback,
                               uint32_t overlapped) {
  auto pre = []() {
    kernel_state()->BroadcastNotification(kXNotificationSystemUI, true);
    xe::threading::Sleep(std::chrono::milliseconds(25));
  };
  auto post = []() {
    std::jthread t([]() {
      xe::threading::Sleep(kUIDelayMillis);
      kernel_state()->BroadcastNotification(kXNotificationSystemUI, false);
    });

    t.detach();
  };
  if (!overlapped) {
    pre();
    auto result = run_callback();
    post();
    return result;
  } else {
    kernel_state()->CompleteOverlappedDeferred(run_callback, overlapped, pre,
                                               post);
    return X_ERROR_IO_PENDING;
  }
}

X_RESULT xeXamDispatchHeadlessEx(
    std::function<X_RESULT(uint32_t&, uint32_t&)> run_callback,
    uint32_t overlapped) {
  auto pre = []() {
    kernel_state()->BroadcastNotification(kXNotificationSystemUI, true);
  };
  auto post = []() {
    xe::threading::Sleep(kUIDelayMillis);
    kernel_state()->BroadcastNotification(kXNotificationSystemUI, false);
  };
  if (!overlapped) {
    pre();
    uint32_t extended_error, length;
    auto result = run_callback(extended_error, length);
    post();
    // TODO(gibbed): do something with extended_error/length?
    return result;
  } else {
    kernel_state()->CompleteOverlappedDeferredEx(run_callback, overlapped, pre,
                                                 post);
    return X_ERROR_IO_PENDING;
  }
}

template <typename T>
X_RESULT xeXamDispatchDialogAsync(T* dialog,
                                  std::function<void(T*)> close_callback) {
  // The guest's input stops while a system dialog is up (xam_input.cc gates on
  // IsUIActive), and the close below lets it go again. Only some callers set
  // this before dispatching; the gamercard, achievements, edit profile,
  // friends and sessions dialogs did not, so the d-pad and buttons kept
  // reaching the dashboard menu underneath them.
  kernel_state()->xam_state()->is_xam_dialog_present_.store(true);
  kernel_state()->BroadcastNotification(kXNotificationSystemUI, true);
  // Important to pass captured vars by value here since we return from this
  // without waiting for the dialog to close so the original local vars will be
  // destroyed.
  dialog->set_close_callback([dialog, close_callback]() {
    close_callback(dialog);

    kernel_state()->xam_state()->is_xam_dialog_present_.store(false);

    auto run = []() -> void {
      xe::threading::Sleep(kUIDelayMillis);
      kernel_state()->BroadcastNotification(kXNotificationSystemUI, false);
    };

    std::thread thread(run);
    thread.detach();
  });

  return X_ERROR_SUCCESS;
}

X_RESULT xeXamDispatchHeadlessAsync(std::function<void()> run_callback) {
  kernel_state()->BroadcastNotification(kXNotificationSystemUI, true);

  auto display_window = kernel_state()->emulator()->display_window();
  display_window->app_context().CallInUIThread([run_callback]() {
    run_callback();

    kernel_state()->xam_state()->is_xam_dialog_present_.store(false);

    auto run = []() -> void {
      xe::threading::Sleep(kUIDelayMillis);
      kernel_state()->BroadcastNotification(kXNotificationSystemUI, false);
    };

    std::thread thread(run);
    thread.detach();
  });

  return X_ERROR_SUCCESS;
}

void MessageBoxDialog::OnDraw(ImGuiIO& io) {
  auto* drawer = imgui_drawer();
  auto* focus_manager = drawer->GetFocusManager();

  // Wait for button release before closing to prevent input bleed
  if (pending_close_) {
    if (!drawer->IsAnyGamepadActionPressed()) {
      focus_manager->UIDropFocus("MessageBox");
      Close();
    }
    return;
  }

  // Enable gamepad navigation
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
  io.BackendFlags |= ImGuiBackendFlags_HasGamepad;

  bool first_draw = false;
  if (!has_opened_) {
    // Register with focus manager - starts 500ms input cooldown
    focus_manager->UISetFocus("MessageBox");
    ImGui::OpenPopup(title_.c_str());
    has_opened_ = true;
    first_draw = true;
  }

  // Get input from focus manager (returns no input during 500ms cooldown)
  const auto& input = focus_manager->XamInputFocus("MessageBox");

  if (input.ShouldClose()) {
    chosen_button_ = cancel_button_;
    ImGui::CloseCurrentPopup();
    pending_close_ = true;
    return;
  }

  if (ImGui::BeginPopupModal(title_.c_str(), nullptr,
                             ImGuiWindowFlags_AlwaysAutoResize)) {
    if (description_.size()) {
      ImGui::Text("%s", description_.c_str());
    }
    if (first_draw) {
      ImGui::SetKeyboardFocusHere();
    }

    for (size_t i = 0; i < buttons_.size(); ++i) {
      bool clicked = ImGui::Button(buttons_[i].c_str());
      bool is_focused = ImGui::IsItemFocused();

      // A button activates on release: single button dialog OR focused button
      if (input.Activated() && (buttons_.size() == 1 || is_focused)) {
        clicked = true;
      }

      if (clicked) {
        chosen_button_ = static_cast<uint32_t>(i);
        ImGui::CloseCurrentPopup();
        pending_close_ = true;
      }
      if (i < buttons_.size() - 1) {
        ImGui::SameLine();
      }
    }
    ImGui::Spacing();
    ImGui::Spacing();
    ImGui::EndPopup();
  } else {
    // BeginPopupModal returned false - popup was closed externally
    focus_manager->UIDropFocus("MessageBox");
    Close();
  }
}

void KeyboardInputDialog::OnDraw(ImGuiIO& io) {
  auto* drawer = imgui_drawer();
  auto* focus_manager = drawer->GetFocusManager();

  // Wait for button release before closing to prevent input bleed
  if (pending_close_) {
    if (!drawer->IsAnyGamepadActionPressed()) {
      focus_manager->UIDropFocus("KeyboardInputDialog");
      Close();
    }
    return;
  }

  bool first_draw = false;
  if (!has_opened_) {
    focus_manager->UISetFocus("KeyboardInputDialog");
    ImGui::OpenPopup(title_.c_str());
    has_opened_ = true;
    first_draw = true;
  }

  const auto& input = focus_manager->XamInputFocus("KeyboardInputDialog");

  if (input.ShouldClose()) {
    text_ = "";
    cancelled_ = true;
    ImGui::CloseCurrentPopup();
    pending_close_ = true;
    return;
  }

  if (ImGui::BeginPopupModal(title_.c_str(), nullptr,
                             ImGuiWindowFlags_AlwaysAutoResize)) {
    if (description_.size()) {
      ImGui::TextWrapped("%s", description_.c_str());
    }
    if (first_draw) {
      ImGui::SetKeyboardFocusHere();
    }
    ImGui::PushID("input_text");
    bool input_submitted =
        ImGui::InputText("##body", text_buffer_.data(), text_buffer_.size(),
                         ImGuiInputTextFlags_EnterReturnsTrue);
    // Context menu for paste functionality
    if (ImGui::BeginPopupContextItem("input_context_menu")) {
      if (ImGui::MenuItem("Paste")) {
        if (ImGui::GetClipboardText() != nullptr) {
          std::string clipboard_text = ImGui::GetClipboardText();
          xe::string_util::copy_truncating(text_buffer_.data(), clipboard_text,
                                           text_buffer_.size());
        }
      }
      ImGui::EndPopup();
    }
    ImGui::PopID();
    if (input_submitted) {
      text_ = std::string(text_buffer_.data(), text_buffer_.size());
      cancelled_ = false;
      ImGui::CloseCurrentPopup();
      pending_close_ = true;
    }

    bool ok_clicked = ImGui::Button("OK");
    bool ok_focused = ImGui::IsItemFocused();
    if (input.Activated() && ok_focused) {
      ok_clicked = true;
    }
    if (ok_clicked) {
      text_ = std::string(text_buffer_.data(), text_buffer_.size());
      cancelled_ = false;
      ImGui::CloseCurrentPopup();
      pending_close_ = true;
    }

    ImGui::SameLine();

    bool cancel_clicked = ImGui::Button("Cancel");
    bool cancel_focused = ImGui::IsItemFocused();
    if (input.Activated() && cancel_focused) {
      cancel_clicked = true;
    }
    if (cancel_clicked) {
      text_ = "";
      cancelled_ = true;
      ImGui::CloseCurrentPopup();
      pending_close_ = true;
    }
    ImGui::Spacing();
    ImGui::EndPopup();
  } else {
    focus_manager->UIDropFocus("KeyboardInputDialog");
    Close();
  }
}

static dword_result_t XamShowMessageBoxUi(
    dword_t user_index, lpu16string_t title_ptr, lpu16string_t text_ptr,
    dword_t button_count, lpdword_t button_ptrs, dword_t active_button,
    dword_t flags, pointer_t<MESSAGEBOX_RESULT> result_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped) {
  std::string title = title_ptr ? xe::to_utf8(title_ptr.value()) : "";
  std::string text = text_ptr ? xe::to_utf8(text_ptr.value()) : "";

  std::vector<std::string> buttons;
  for (uint32_t i = 0; i < button_count; ++i) {
    uint32_t button_ptr = button_ptrs[i];
    auto button = xe::load_and_swap<std::u16string>(
        kernel_state()->memory()->TranslateVirtual(button_ptr));

    if (!button.empty()) {
      buttons.push_back(xe::to_utf8(button));
    }
  }

  if (buttons.empty()) {
    buttons.push_back("OK");
  }

  X_RESULT result;
  if (cvars::headless) {
    // Auto-pick the focused button.
    auto run = [result_ptr, active_button]() -> X_RESULT {
      result_ptr->ButtonPressed = static_cast<uint32_t>(active_button);
      return X_ERROR_SUCCESS;
    };

    result = xeXamDispatchHeadless(run, overlapped);
  } else {
    switch (flags & 0xF) {
      case XMBox_NOICON: {
      } break;
      case XMBox_ERRORICON: {
      } break;
      case XMBox_WARNINGICON: {
      } break;
      case XMBox_ALERTICON: {
      } break;
    }

    if (kernel_state()->xam_state()->IsUIActive()) {
      return X_ERROR_ACCESS_DENIED;
    }

    kernel_state()->xam_state()->is_xam_dialog_present_.store(true);

    const Emulator* emulator = kernel_state()->emulator();
    xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();

    if (flags & XMBox_PASSCODEMODE || flags & XMBox_VERIFYPASSCODEMODE) {
      auto close = [result_ptr,
                    active_button](ui::ProfilePasscodeUI* dialog) -> X_RESULT {
        if (dialog->SelectedSignedIn()) {
          // Logged in
          return X_ERROR_SUCCESS;
        } else {
          return X_ERROR_FUNCTION_FAILED;
        }
      };

      result = xeXamDispatchDialog<ui::ProfilePasscodeUI>(
          new ui::ProfilePasscodeUI(imgui_drawer, title, text, result_ptr),
          close, overlapped);
    } else {
      auto close = [result_ptr](MessageBoxDialog* dialog) -> X_RESULT {
        result_ptr->ButtonPressed = dialog->chosen_button();
        kernel_state()->xam_state()->is_xam_dialog_present_.store(false);
        return X_ERROR_SUCCESS;
      };

      result = xeXamDispatchDialog<MessageBoxDialog>(
          new MessageBoxDialog(imgui_drawer, title, text, buttons,
                               static_cast<uint32_t>(active_button)),
          close, overlapped);
    }
  }

  return result;
}

dword_result_t XamIsUIActive_entry() {
  return kernel_state()->xam_state()->IsUIActive();
}
DECLARE_XAM_EXPORT2(XamIsUIActive, kUI, kImplemented, kHighFrequency);

// https://www.se7ensins.com/forums/threads/working-xshowmessageboxui.844116/
dword_result_t XamShowMessageBoxUI_entry(
    dword_t user_index, lpu16string_t title_ptr, lpu16string_t text_ptr,
    dword_t button_count, lpdword_t button_ptrs, dword_t active_button,
    dword_t flags, pointer_t<MESSAGEBOX_RESULT> result_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped) {
  return XamShowMessageBoxUi(user_index, title_ptr, text_ptr, button_count,
                             button_ptrs, active_button, flags, result_ptr,
                             overlapped);
}
DECLARE_XAM_EXPORT1(XamShowMessageBoxUI, kUI, kImplemented);

dword_result_t XamShowMessageBoxUIEx_entry(
    dword_t user_index, lpu16string_t title_ptr, lpu16string_t text_ptr,
    dword_t button_count, lpdword_t button_ptrs, dword_t active_button,
    dword_t flags, dword_t unknown_unused,
    pointer_t<MESSAGEBOX_RESULT> result_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped) {
  return XamShowMessageBoxUi(user_index, title_ptr, text_ptr, button_count,
                             button_ptrs, active_button, flags, result_ptr,
                             overlapped);
}
DECLARE_XAM_EXPORT1(XamShowMessageBoxUIEx, kUI, kImplemented);

// XamShowMessageBoxUI with the tracking ID of a Kinect skeleton first.
// TODO(knuckleslee): Selecting the buttons with Kinect is not supported.
dword_result_t XamShowNuiMessageBoxUI_entry(
    dword_t tracking_id, dword_t user_index, lpu16string_t title_ptr,
    lpu16string_t text_ptr, dword_t button_count, lpdword_t button_ptrs,
    dword_t active_button, dword_t flags,
    pointer_t<MESSAGEBOX_RESULT> result_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped) {
  auto result = kernel_state()->nui()->NuiHudCheck(tracking_id);
  if (result) {
    return result;
  }
  return XamShowMessageBoxUi(user_index, title_ptr, text_ptr, button_count,
                             button_ptrs, active_button, flags | 0x2000,
                             result_ptr, overlapped);
}
DECLARE_XAM_EXPORT1(XamShowNuiMessageBoxUI, kUI, kSketchy);

dword_result_t XNotifyQueueUI_entry(dword_t exnq, dword_t dwUserIndex,
                                    qword_t qwAreas,
                                    lpu16string_t displayText_ptr,
                                    lpvoid_t contextData) {
  std::string displayText = "";
  const uint8_t position_id = static_cast<uint8_t>(qwAreas);

  if (displayText_ptr) {
    displayText = xe::to_utf8(displayText_ptr.value());
  }

  XELOGI("XNotifyQueueUI: {}", displayText);

  const Emulator* emulator = kernel_state()->emulator();
  xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();

  new xe::ui::XNotifyWindow(imgui_drawer, "", displayText, dwUserIndex,
                            position_id);

  // XNotifyQueueUI -> XNotifyQueueUIEx -> XMsgProcessRequest ->
  // XMsgStartIORequestEx & XMsgInProcessCall
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XNotifyQueueUI, kUI, kSketchy);

// https://www.se7ensins.com/forums/threads/release-how-to-use-xshowkeyboardui-release.906568/
dword_result_t XamShowKeyboardUI_entry(
    dword_t user_index, dword_t flags, lpu16string_t default_text,
    lpu16string_t title, lpu16string_t description, lpu16string_t buffer,
    dword_t buffer_length, pointer_t<XAM_OVERLAPPED> overlapped) {
  if (!buffer) {
    return X_ERROR_INVALID_PARAMETER;
  }

  assert_not_null(overlapped);

  auto buffer_size = static_cast<size_t>(buffer_length) * sizeof(char16_t);

  X_RESULT result;
  if (cvars::headless) {
    auto run = [default_text, buffer, buffer_length,
                buffer_size]() -> X_RESULT {
      // Redirect default_text back into the buffer.
      if (!default_text) {
        std::memset(buffer, 0, buffer_size);
      } else {
        string_util::copy_and_swap_truncating(buffer, default_text.value(),
                                              buffer_length);
      }
      return X_ERROR_SUCCESS;
    };
    result = xeXamDispatchHeadless(run, overlapped);
  } else {
    const Emulator* emulator = kernel_state()->emulator();
    xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();

    std::string title_str = title ? xe::to_utf8(title.value()) : "Enter Text";
    std::string def_text_str =
        default_text ? xe::to_utf8(default_text.value()) : "";

    // Route guest text entry to our on-screen keyboard (keyboard_ui), so the
    // field is usable with a controller instead of only a host keyboard.
    auto close = [buffer, buffer_length](xe::ui::KeyboardDialog* dialog,
                                         uint32_t& extended_error,
                                         uint32_t& length) -> X_RESULT {
      if (dialog->was_cancelled()) {
        extended_error = X_ERROR_CANCELLED;
        length = 0;
        return X_ERROR_SUCCESS;
      } else {
        auto text = xe::to_utf16(dialog->result_text());
        string_util::copy_and_swap_truncating(buffer, text, buffer_length);
        extended_error = X_ERROR_SUCCESS;
        length = 0;
        return X_ERROR_SUCCESS;
      }
    };

    if (kernel_state()->xam_state()->IsUIActive()) {
      return X_ERROR_ACCESS_DENIED;
    }

    kernel_state()->xam_state()->is_xam_dialog_present_.store(true);

    result = xeXamDispatchDialogEx<xe::ui::KeyboardDialog>(
        xe::ui::KeyboardDialog::ShowKeyboard(
            imgui_drawer, title_str, def_text_str,
            xe::ui::KeyboardDialog::InputType::kText,
            nullptr),  // Callback not used - we use the close callback instead
        close, overlapped);
  }
  return result;
}
DECLARE_XAM_EXPORT1(XamShowKeyboardUI, kUI, kImplemented);

dword_result_t XamShowDeviceSelectorUI_entry(
    dword_t user_index, dword_t content_type, dword_t content_flags,
    qword_t total_requested, lpdword_t device_id_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped) {
  if (!overlapped) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if ((user_index >= XUserMaxUserCount && user_index != XUserIndexAny) ||
      (content_flags & 0x83F00008) != 0 || !device_id_ptr) {
    XOverlappedSetExtendedError(overlapped, X_ERROR_INVALID_PARAMETER);
    return X_ERROR_INVALID_PARAMETER;
  }

  std::vector<const DummyDeviceInfo*> devices = ListStorageDevices();

  if (cvars::headless || !cvars::storage_selection_dialog) {
    // Default to the first storage device (HDD) if headless.
    return xeXamDispatchHeadless(
        [device_id_ptr, devices]() -> X_RESULT {
          if (devices.empty()) {
            return X_ERROR_CANCELLED;
          }

          const DummyDeviceInfo* device_info = devices.front();
          *device_id_ptr = static_cast<uint32_t>(device_info->device_id);
          return X_ERROR_SUCCESS;
        },
        overlapped);
  }

  auto close = [device_id_ptr, devices](MessageBoxDialog* dialog) -> X_RESULT {
    uint32_t button = dialog->chosen_button();
    if (button >= devices.size()) {
      return X_ERROR_CANCELLED;
    }

    const DummyDeviceInfo* device_info = devices.at(button);
    *device_id_ptr = static_cast<uint32_t>(device_info->device_id);
    return X_ERROR_SUCCESS;
  };

  if (kernel_state()->xam_state()->IsUIActive()) {
    return X_ERROR_ACCESS_DENIED;
  }

  kernel_state()->xam_state()->is_xam_dialog_present_.store(true);

  std::string title = "Select storage device";
  std::string desc = "";

  cxxopts::OptionNames buttons;
  for (auto& device_info : devices) {
    buttons.push_back(to_utf8(device_info->name));
  }
  buttons.push_back("Cancel");

  const Emulator* emulator = kernel_state()->emulator();
  xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();
  return xeXamDispatchDialog<MessageBoxDialog>(
      new MessageBoxDialog(imgui_drawer, title, desc, buttons, 0), close,
      overlapped);
}
DECLARE_XAM_EXPORT1(XamShowDeviceSelectorUI, kUI, kImplemented);

// XamShowDeviceSelectorUI with the tracking ID of a Kinect skeleton first.
dword_result_t XamShowNuiDeviceSelectorUI_entry(
    dword_t tracking_id, dword_t user_index, dword_t content_type,
    dword_t content_flags, qword_t total_requested, lpdword_t device_id_ptr,
    pointer_t<XAM_OVERLAPPED> overlapped) {
  auto result = kernel_state()->nui()->NuiHudCheck(tracking_id);
  if (result) {
    return result;
  }
  return XamShowDeviceSelectorUI_entry(user_index, content_type, content_flags,
                                       total_requested, device_id_ptr,
                                       overlapped);
}
DECLARE_XAM_EXPORT1(XamShowNuiDeviceSelectorUI, kUI, kSketchy);

std::string disc_title = "Disc Read Error";
std::string disc_desc =
    "There's been an issue reading content from the game disc.\nThis is "
    "likely caused by bad or unimplemented file IO calls.";

dword_result_t XamShowDirtyDiscErrorUI_entry(dword_t user_index) {
  // uses XamIsDataCenterMode & XamShowAndWaitForMessageBoxEx, same as
  // XamShowNuiDirtyDiscErrorUI except flag = 1, user index always set to
  // XUserIndexAny
  if (cvars::headless) {
    assert_always();
    return X_ERROR_SUCCESS;
  }

  const Emulator* emulator = kernel_state()->emulator();
  xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();
  xeXamDispatchDialog<MessageBoxDialog>(
      new MessageBoxDialog(imgui_drawer, disc_title, disc_desc, {"OK"}, 0),
      [](MessageBoxDialog*) -> X_RESULT { return X_ERROR_SUCCESS; }, 0);
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamShowDirtyDiscErrorUI, kUI, kStub);

dword_result_t XamShowNuiDirtyDiscErrorUI_entry(dword_t tracking_id) {
  auto result = kernel_state()->nui()->NuiHudCheck(tracking_id);
  if (result) {
    return result;
  }
  // XamShowAndWaitForMessageBoxEx, same as XamShowDirtyDiscErrorUI except flag
  // = 0x2001, user index always set to XUserIndexAny
  if (cvars::headless) {
    assert_always();
    return X_ERROR_SUCCESS;
  }

  const Emulator* emulator = kernel_state()->emulator();
  xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();
  xeXamDispatchDialog<MessageBoxDialog>(
      new MessageBoxDialog(imgui_drawer, disc_title, disc_desc, {"OK"}, 0),
      [](MessageBoxDialog*) -> X_RESULT { return X_ERROR_SUCCESS; }, 0);
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamShowNuiDirtyDiscErrorUI, kUI, kStub);

dword_result_t XamShowPartyUI_entry(dword_t user_index) {
  if (!kernel_state()->xam_state()->user_tracker()->LoggedInToLive()) {
    return X_ERROR_ACCESS_DENIED;
  }

  return NexiaParty::Get().OpenPanel() ? X_ERROR_SUCCESS
                                       : X_ERROR_FUNCTION_FAILED;
}
DECLARE_XAM_EXPORT1(XamShowPartyUI, kUI, kImplemented);

// XamSetDashContext / XamGetDashContext live in xam_info.cc.

// https://gitlab.com/GlitchyScripts/xlivelessness/-/blob/master/xlivelessness/xlive/xdefs.hpp?ref_type=heads#L1235
dword_result_t XamShowMarketplaceUIEx_entry(dword_t user_index, dword_t ui_type,
                                            qword_t offer_id,
                                            dword_t offer_type,
                                            dword_t content_category,
                                            unknown_t unk6, unknown_t unk7,
                                            dword_t title_id) {
  // ui_type:
  // 0 - view all content for the current title
  // 1 - view content specified by offer id
  // offer_types:
  // filter for content list, usually just -1
  // content_category:
  // filter on item types for games (e.g. cars, maps, weapons, etc)
  if (user_index >= XUserMaxUserCount || ui_type >= MaxEntrypoint) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_ERROR_NO_SUCH_USER;
  }

  if (cvars::headless) {
    return xeXamDispatchHeadlessAsync([]() {});
  }

  if (kernel_state()->xam_state()->IsUIActive()) {
    return X_ERROR_ACCESS_DENIED;
  }

  kernel_state()->xam_state()->is_xam_dialog_present_.store(true);

  bool is_xbla_unlock_offer =
      (offer_id == ((uint64_t(kernel_state()->title_id()) << 32) | 1ull));

  auto close = [ui_type,
                is_xbla_unlock_offer](MessageBoxDialog* dialog) -> void {
    if (ui_type == 1 && is_xbla_unlock_offer) {
      uint32_t button = dialog->chosen_button();
      if (button == 0) {
        cvars::license_mask = 1;

        kernel_state()->BroadcastNotification(
            kXNotificationLiveContentInstalled, 0);
      }
    }
  };

  std::string title = "Xbox Marketplace";
  std::string desc = "";
  cxxopts::OptionNames buttons;

  switch (ui_type) {
    case X_MARKETPLACE_ENTRYPOINT::ContentList:
      desc =
          "Game requested to open marketplace page with all content for the "
          "current title ID.";
      break;
    case X_MARKETPLACE_ENTRYPOINT::ContentItem:
      desc = fmt::format(
          "Game requested to open marketplace page for offer ID 0x{:016X}.",
          static_cast<uint64_t>(offer_id));
      break;
    case X_MARKETPLACE_ENTRYPOINT::MembershipList:
      desc =
          "Game requested to open marketplace page with all Xbox Live "
          "memberships.";
      break;
    case X_MARKETPLACE_ENTRYPOINT::MembershipItem:
      desc = fmt::format(
          "Game requested to open marketplace page for an Xbox Live "
          "membership offer 0x{:016X}.",
          static_cast<uint64_t>(offer_id));
      break;
    case X_MARKETPLACE_ENTRYPOINT::ContentList_Background:
      // Used when accessing microsoft points
      desc = fmt::format(
          "Xbox Marketplace requested access to Microsoft Points offer page "
          "0x{:016X}.",
          static_cast<uint64_t>(offer_id));
      break;
    case X_MARKETPLACE_ENTRYPOINT::ContentItem_Background:
      // Used when accessing credit card information and calls
      // XamShowCreditCardUI
      desc = fmt::format(
          "Xbox Marketplace requested access to credit card information page "
          "0x{:016X}.",
          static_cast<uint64_t>(offer_id));
      break;
    case X_MARKETPLACE_ENTRYPOINT::ForcedNameChangeV1:
      // Used by XamShowForcedNameChangeUI v1888
      desc = fmt::format("Changing gamertag currently not implemented.");
      break;
    case X_MARKETPLACE_ENTRYPOINT::ForcedNameChangeV2:
      // Used by XamShowForcedNameChangeUI NXE and up
      desc = fmt::format("Changing gamertag currently not implemented.");
      break;
    case X_MARKETPLACE_ENTRYPOINT::GamerTagPurchase:
      // Used by dashboard when selecting change gamertag in profile menu
      desc = fmt::format("Changing gamertag currently not implemented.");
      break;
    case X_MARKETPLACE_ENTRYPOINT::ActiveDownloads:
      // Used in profile tabs when clicking active downloads
      desc = fmt::format(
          "There are no current plans to download files from Xbox "
          "Marketplace.");
      break;
    default:
      desc = fmt::format("Unknown marketplace op {:d}",
                         static_cast<uint32_t>(ui_type));
      break;
  }

  desc +=
      "\nNote that since Nexia cannot access Xbox Marketplace, any DLC must be "
      "installed manually using File -> Install Content.";

  switch (ui_type) {
    case X_MARKETPLACE_ENTRYPOINT::ContentList:
    default:
      buttons.push_back("OK");
      break;
    case X_MARKETPLACE_ENTRYPOINT::ContentItem:
      if (is_xbla_unlock_offer) {
        desc +=
            "\n\nTo start trial games in full mode, set license_mask to 1 in "
            "Nexia config file.\n\nDo you wish to change license_mask to 1 for "
            "*this session*?";
        buttons.push_back("Yes");
        buttons.push_back("No");
      } else {
        buttons.push_back("OK");
      }
      break;
  }

  const Emulator* emulator = kernel_state()->emulator();
  xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();
  return xeXamDispatchDialogAsync<MessageBoxDialog>(
      new MessageBoxDialog(imgui_drawer, title, desc, buttons, 0), close);
}
DECLARE_XAM_EXPORT1(XamShowMarketplaceUIEx, kUI, kSketchy);

dword_result_t XamShowMarketplaceUI_entry(dword_t user_index, dword_t ui_type,
                                          qword_t offer_id, dword_t offer_type,
                                          dword_t content_category,
                                          dword_t title_id) {
  return XamShowMarketplaceUIEx_entry(user_index, ui_type, offer_id, offer_type,
                                      content_category, 0, 0, title_id);
}
DECLARE_XAM_EXPORT1(XamShowMarketplaceUI, kUI, kSketchy);

dword_result_t XamShowMarketplaceDownloadItemsUI_entry(
    dword_t user_index, dword_t ui_type, lpqword_t offers, dword_t num_offers,
    lpdword_t hresult_ptr, pointer_t<XAM_OVERLAPPED> overlapped) {
  if (user_index >= XUserMaxUserCount || !offers || num_offers > 6) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    if (overlapped) {
      kernel_state()->CompleteOverlappedImmediate(overlapped,
                                                  X_ERROR_NO_SUCH_USER);
      return X_ERROR_IO_PENDING;
    }
    return X_ERROR_NO_SUCH_USER;
  }

  if (cvars::headless) {
    return xeXamDispatchHeadless(
        [hresult_ptr]() -> X_RESULT {
          if (hresult_ptr) {
            *hresult_ptr = X_E_SUCCESS;
          }
          return X_ERROR_SUCCESS;
        },
        overlapped);
  }

  if (kernel_state()->xam_state()->IsUIActive()) {
    return X_ERROR_ACCESS_DENIED;
  }

  kernel_state()->xam_state()->is_xam_dialog_present_.store(true);

  auto close = [hresult_ptr](MessageBoxDialog* dialog) -> X_RESULT {
    if (hresult_ptr) {
      // TODO
      *hresult_ptr = X_E_SUCCESS;
    }
    return X_ERROR_SUCCESS;
  };

  std::string title = "Xbox Marketplace";
  std::string desc = "";
  cxxopts::OptionNames buttons = {"OK"};

  switch (ui_type) {
    case X_MARKETPLACE_DOWNLOAD_ITEMS_ENTRYPOINTS::FREEITEMS:
      desc =
          "Game requested to open download page for the following free offer "
          "IDs:";
      break;
    case X_MARKETPLACE_DOWNLOAD_ITEMS_ENTRYPOINTS::PAIDITEMS:
      desc =
          "Game requested to open download page for the following offer IDs:";
      break;
    default:
      return X_ERROR_INVALID_PARAMETER;
  }

  for (uint32_t i = 0; i < num_offers; i++) {
    desc += fmt::format("\n0x{:16X}", offers[i].get());
  }

  desc +=
      "\n\nNote that since Nexia cannot access Xbox Marketplace, any DLC "
      "must "
      "be installed manually using File -> Install Content.";

  const Emulator* emulator = kernel_state()->emulator();
  xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();
  return xeXamDispatchDialog<MessageBoxDialog>(
      new MessageBoxDialog(imgui_drawer, title, desc, buttons, 0), close,
      overlapped);
}
DECLARE_XAM_EXPORT1(XamShowMarketplaceDownloadItemsUI, kUI, kSketchy);

dword_result_t XamShowGoldUpgradeUI_entry(dword_t user_index, dword_t unk,
                                          dword_t title_id) {
  return X_ERROR_FUNCTION_FAILED;
}
DECLARE_XAM_EXPORT1(XamShowGoldUpgradeUI, kUI, kStub);

dword_result_t XamShowMultiplayerUpgradeUI_entry(dword_t user_index) {
  return XamShowGoldUpgradeUI_entry(user_index, 6,
                                    kernel_state()->emulator()->title_id());
}
DECLARE_XAM_EXPORT1(XamShowMultiplayerUpgradeUI, kUI, kImplemented);

dword_result_t XamShowForcedNameChangeUI_entry(dword_t user_index) {
  return XamShowMarketplaceUIEx_entry(
      user_index, X_MARKETPLACE_ENTRYPOINT::ForcedNameChangeV2, 0, 0xffffffff,
      0, 0, 0, 0);
}
DECLARE_XAM_EXPORT1(XamShowForcedNameChangeUI, kUI, kImplemented);

bool xeDrawProfileContent(xe::ui::ImGuiDrawer* imgui_drawer,
                          const uint64_t xuid, const uint8_t user_index,
                          const X_XAMACCOUNTINFO* account,
                          const xe::ui::ImmediateTexture* profile_icon,
                          std::function<bool()> context_menu,
                          std::function<void()> on_profile_change,
                          uint64_t* selected_xuid) {
  const ImVec2 start_position = ImGui::GetCursorPos();

  ImGui::BeginGroup();
  {
    if (profile_icon) {
      ImGui::Image(reinterpret_cast<ImTextureID>(profile_icon),
                   xe::ui::default_image_icon_size);
    } else {
      if (user_index < XUserMaxUserCount) {
        const auto icon = imgui_drawer->GetNotificationIcon(user_index);
        ImGui::Image(reinterpret_cast<ImTextureID>(icon),
                     xe::ui::default_image_icon_size);
      } else {
        ImGui::Dummy(xe::ui::default_image_icon_size);
      }
    }

    ImGui::SameLine();

    ImGui::BeginGroup();
    {
      ImGui::TextUnformatted(
          fmt::format("User: {}\n", account->GetGamertagString()).c_str());
      ImGui::TextUnformatted(fmt::format("XUID: {:016X}  \n", xuid).c_str());

      const std::string live_enabled = fmt::format(
          "Xbox Live Enabled: {}", account->IsLiveEnabled() ? "True" : "False");

      ImGui::TextUnformatted(live_enabled.c_str());

      if (user_index != XUserIndexAny) {
        ImGui::TextUnformatted(
            fmt::format("Assigned to slot: {}\n", user_index + 1).c_str());
      } else {
        ImGui::TextUnformatted(fmt::format("Profile is not signed in").c_str());
      }
    }
    ImGui::EndGroup();
  }
  ImGui::EndGroup();

  if (xuid && selected_xuid) {
    const ImVec2 end_draw_position =
        ImVec2(ImGui::GetCursorPos().x - start_position.x,
               ImGui::GetCursorPos().y - start_position.y);

    ImGui::SetCursorPos(start_position);
    if (ImGui::Selectable("##Selectable", *selected_xuid == xuid,
                          ImGuiSelectableFlags_SpanAllColumns,
                          end_draw_position)) {
      *selected_xuid = xuid;
      ImGui::OpenPopup("Profile Menu");
    }

    if (context_menu) {
      return context_menu();
    }
  }

  return true;
}

bool xeDrawFriendContent(xe::ui::ImGuiDrawer* imgui_drawer,
                         UserProfile* profile,
                         std::shared_ptr<xe::ui::ImmediateTexture> icon_texture,
                         const X_ONLINE_FRIEND& presence,
                         uint64_t* selected_xuid_, uint64_t* removed_xuid_) {
  if (icon_texture) {
    ImGui::Image(reinterpret_cast<ImTextureID>(icon_texture.get()),
                 xe::ui::default_image_icon_size);
    ImGui::SameLine();
  } else {
    ImGui::Image(
        reinterpret_cast<ImTextureID>(imgui_drawer->GetLoadingTileIcon()),
        xe::ui::default_image_icon_size);
    ImGui::SameLine();
  }

  ImVec2 start_drawing_position = ImGui::GetCursorPos();

  ImGui::TextUnformatted(presence.Gamertag);

  uint32_t index = 1;

  const uint32_t title_id = presence.title_id.get();

  if (title_id) {
    ImGui::SameLine();
    ImGui::SetCursorPos(start_drawing_position);
    ImGui::SetCursorPosY(start_drawing_position.y + ImGui::GetTextLineHeight());

    if (title_id == kernel_state()->title_id()) {
      ImGui::TextUnformatted(
          fmt::format("Game: {}", kernel_state()->emulator()->title_name())
              .c_str());
    } else {
      ImGui::TextUnformatted(fmt::format("Title ID: {}", title_id).c_str());
    }

    index++;
  }

  ImGui::SameLine();
  ImGui::SetCursorPos(start_drawing_position);
  ImGui::SetCursorPosY(start_drawing_position.y +
                       index * ImGui::GetTextLineHeight());

  const uint64_t friend_xuid = presence.xuid.get();
  const std::string friend_xuid_str = fmt::format("{:016X}", friend_xuid);

  ImGui::TextUnformatted(
      fmt::format("Online XUID: {:016X}\n", friend_xuid).c_str());
  index++;

  const std::u16string rich_presence = xe::string_util::read_u16string_and_swap(
      reinterpret_cast<const char16_t*>(presence.wszRichPresence));

  if (!rich_presence.empty()) {
    ImGui::SameLine();
    ImGui::SetCursorPos(start_drawing_position);
    ImGui::SetCursorPosY(start_drawing_position.y +
                         index * ImGui::GetTextLineHeight());

    std::string presense_string =
        xe::string_util::trim(xe::to_utf8(rich_presence));

    presense_string =
        std::regex_replace(presense_string, std::regex("\\n"), ", ");

    ImGui::TextWrapped(fmt::format("Status: {}", presense_string).c_str());

    index++;
  }

  const ImVec2 friend_info_drawing_end_position = ImGui::GetCursorPos();

  ImGui::BeginGroup();

  float btn_height = 25;
  float btn_width = (ImGui::GetContentRegionAvail().x * 0.5f) -
                    (ImGui::GetStyle().ItemSpacing.x * 0.5f);
  ImVec2 half_width_btn = ImVec2(btn_width, btn_height);

  const float row_width = ImGui::GetContentRegionAvail().x;
  const float spacing = ImGui::GetStyle().ItemSpacing.x;

  bool are_friends =
      kernel_state()->friends_manager()->IsFriend(profile->xuid(), friend_xuid);
  bool is_self = profile->GetOnlineXUID() == presence.xuid.get();

  // A friend's row is Join / Remove / Block; anyone else's is Add / Block, so
  // the buttons divide the row into thirds or halves accordingly.
  const int row_buttons = are_friends ? 3 : 2;
  const ImVec2 row_btn_size = ImVec2(
      (row_width - spacing * (row_buttons - 1)) / row_buttons, btn_height);

  const std::string join_label =
      std::format("Join Session##{}", friend_xuid_str);

  const std::string remove_label = std::format("Remove##{}", friend_xuid_str);

  const std::string add_label = std::format("Add##{}", friend_xuid_str);

  const bool same_title = title_id == kernel_state()->title_id();

  // Join is only offered for friends - there is nothing to join on a stranger's
  // row, which is Add / Block.
  if (are_friends && !is_self) {
    ImGui::Spacing();

    ImGui::BeginDisabled(!presence.session_id.as_uint64() || !same_title);
    if (ImGui::Button(join_label.c_str(), row_btn_size)) {
      X_INVITE_INFO invite = {};

      invite.xuid_invitee = profile->GetOnlineXUID();
      invite.xuid_inviter = presence.xuid.get();
      invite.title_id = kernel_state()->title_id();
      invite.from_game_invite = true;

      profile->SetSelfInvite(invite);

      const uint32_t user_index =
          kernel_state()->xam_state()->GetUserIndexAssignedToProfileFromXUID(
              profile->xuid());

      kernel_state()->BroadcastNotification(kXNotificationLiveInviteAccepted,
                                            user_index);
    }
    ImGui::EndDisabled();

    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
      if (kernel_state()->title_id() == 0 || title_id == 0 || same_title) {
        ImGui::SetTooltip("Join gaming session");
      } else {
        ImGui::SetTooltip(
            fmt::format("{} is playing a different game", presence.Gamertag)
                .c_str());
      }
    }
  }

  // One SameLine per gap, placed by the button that follows - the middle slot
  // is Remove or Add depending on whether they are already a friend, and only
  // one of the two is ever drawn.
  if (are_friends && !is_self) {
    ImGui::SameLine();

    if (ImGui::Button(remove_label.c_str(), row_btn_size)) {
      if (kernel_state()->friends_manager()->RemoveFriend(profile->xuid(),
                                                          friend_xuid)) {
        if (removed_xuid_) {
          *removed_xuid_ = friend_xuid;
        }

        const std::string gamertag(presence.Gamertag);

        std::string description = !gamertag.empty() ? gamertag : "Success";

        kernel_state()
            ->emulator()
            ->display_window()
            ->app_context()
            .CallInUIThread([&]() {
              new xe::ui::HostNotificationWindow(imgui_drawer, "Removed Friend",
                                                 description, 0);
            });
      }
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
      ImGui::SetTooltip("Remove Friend");
    }
  }

  // Block is offered for anyone who is not us, friend or not: removing someone
  // only undoes the friendship, it does not stop them asking again.
  if (!are_friends && !is_self) {
    // First button on a stranger's row - Join is not drawn there - so it opens
    // the line rather than continuing it.
    ImGui::Spacing();

    if (ImGui::Button(add_label.c_str(), row_btn_size)) {
      bool added = kernel_state()->friends_manager()->AddFriend(profile->xuid(),
                                                                friend_xuid);

      const std::string gamertag(presence.Gamertag);

      std::string description = !gamertag.empty() ? gamertag : "Success";

      if (!added) {
        description = "Failed!";
      }

      kernel_state()
          ->emulator()
          ->display_window()
          ->app_context()
          .CallInUIThread([&]() {
            new xe::ui::HostNotificationWindow(imgui_drawer, "Added Friend",
                                               description, 0);
          });
    }

    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
      ImGui::SetTooltip("Add Friend");
    }
  }

  // Block is last in the row, after Remove (friends) or Add (everyone else).
  if (!is_self) {
    ImGui::SameLine();

    const std::string block_label = std::format("Block##{}", friend_xuid_str);

    if (ImGui::Button(block_label.c_str(), row_btn_size)) {
      kernel_state()->GetXboxLiveAPI()->BlockPlayer(profile->GetOnlineXUID(),
                                                    friend_xuid);

      // Blocking someone who is currently a friend also ends the friendship -
      // otherwise they would stay on the list unable to be re-added.
      if (are_friends) {
        kernel_state()->friends_manager()->RemoveFriend(profile->xuid(),
                                                        friend_xuid);

        if (removed_xuid_) {
          *removed_xuid_ = friend_xuid;
        }
      }

      const std::string gamertag(presence.Gamertag);
      const std::string description = !gamertag.empty() ? gamertag : "Blocked";

      kernel_state()
          ->emulator()
          ->display_window()
          ->app_context()
          .CallInUIThread([imgui_drawer, description]() {
            new xe::ui::HostNotificationWindow(imgui_drawer, "Blocked",
                                               description, 0);
          });
    }

    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
      ImGui::SetTooltip(
          "Block: removes them and refuses any future friend request, "
          "silently.");
    }
  }

  ImGui::EndGroup();

  ImVec2 buttons_row_size = ImGui::GetItemRectSize();
  ImVec2 drawing_end_position = ImGui::GetCursorPos();

  if (selected_xuid_) {
    ImGui::SetCursorPos(
        ImVec2(start_drawing_position.x + 2, start_drawing_position.y));

    const std::string selectable_label =
        std::format("##Selectable{}", friend_xuid_str);
    const std::string context_label =
        std::format("Friend Menu##{}", friend_xuid_str);

    auto selectable_area =
        ImVec2(buttons_row_size.x - (xe::ui::default_image_icon_size.x + 14),
               friend_info_drawing_end_position.y - start_drawing_position.y);

    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32(50, 100, 200, 50));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, IM_COL32(0, 0, 0, 0));
    if (ImGui::Selectable(selectable_label.c_str(), false,
                          ImGuiSelectableFlags_NoAutoClosePopups,
                          selectable_area)) {
      *selected_xuid_ = friend_xuid;
    }
    ImGui::PopStyleColor(2);

    if (ImGui::BeginPopupContextItem(context_label.c_str())) {
      if (ImGui::BeginMenu("Copy")) {
        if (ImGui::MenuItem("Gamertag")) {
          ImGui::SetClipboardText(presence.Gamertag);
        }

        ImGui::Separator();

        if (ImGui::MenuItem("XUID Online")) {
          ImGui::SetClipboardText(fmt::format("{:016X}", friend_xuid).c_str());
        }

        ImGui::EndMenu();
      }
      ImGui::EndPopup();
    }

    ImGui::SetCursorPos(drawing_end_position);
  }

  return true;
}

bool xeDrawAddFriend(xe::ui::ImGuiDrawer* imgui_drawer, UserProfile* profile,
                     ui::AddFriendArgs& args) {
  ImGuiViewport* viewport = ImGui::GetMainViewport();
  ImVec2 center = viewport->GetCenter();

  if (!args.add_friend_open) {
    args.add_friend_first_draw = false;

    // Popped off the focus stack when it is no longer showing, so the friends
    // dialog underneath takes input again.
    imgui_drawer->GetFocusManager()->UIDropFocus("AddFriendDialog");
  }

  float btn_height = 25;

  ImGui::SetNextWindowContentSize(ImVec2(200, 0));
  ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
  if (ImGui::BeginPopupModal("Add Friend", &args.add_friend_open,
                             ImGuiWindowFlags_AlwaysAutoResize)) {
    // Get input only if we have focus
    const auto& input =
        imgui_drawer->GetFocusManager()->XamInputFocus("AddFriendDialog");

    if (!args.add_friend_context_open && input.ShouldClose()) {
      // Clear the flag as well: it is what drives the pop above, and the X
      // button is the only other thing that touches it.
      args.add_friend_open = false;
      ImGui::CloseCurrentPopup();
    }

    ImGui::SetWindowFontScale(1.05f);

    ImVec2 btn_size = ImVec2(ImGui::GetContentRegionAvail().x, btn_height);

    bool max_friends = kernel_state()->friends_manager()->GetFriendsCount(
                           profile->xuid()) >= X_ONLINE_MAX_FRIENDS;

    if (max_friends) {
      ImGui::Text("Max Friends Reached!");
      ImGui::Separator();
    } else if (args.are_friends) {
      ImGui::Text("Friend Added!");
      ImGui::Separator();
    }

    const std::string xuid_string = std::string(args.add_xuid_);

    uint64_t xuid = 0;

    if (xuid_string.length() == 16) {
      if (xuid_string.starts_with("0009")) {
        xuid = string_util::from_string<uint64_t>(xuid_string, true);

        args.valid_xuid = IsOnlineXUID(xuid);
        args.are_friends =
            kernel_state()->friends_manager()->IsFriend(profile->xuid(), xuid);
      }

      if (!args.valid_xuid) {
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(240, 50, 50, 255));
        if (xuid_string.starts_with("E")) {
          ImGui::Text("This is an offline XUID!");
        } else {
          ImGui::Text("Invalid XUID!");
        }
        ImGui::PopStyleColor();

        ImGui::Separator();
      }
    } else {
      args.valid_xuid = false;
      args.are_friends = false;
    }

    ImGui::Text("Friend's Online XUID:");

    ImGui::SameLine();

    const float window_width = ImGui::GetContentRegionAvail().x;

    const uint32_t friends_count =
        kernel_state()->friends_manager()->GetFriendsCount(profile->xuid());

    const std::string friends_total = fmt::format("{}/100", friends_count);

    ImGui::SetCursorPosX((ImGui::GetCursorPosX() + window_width -
                          ImGui::CalcTextSize(friends_total.c_str()).x));

    ImGui::Text(friends_total.c_str());

    if (!args.add_friend_first_draw && std::string(args.add_xuid_).empty()) {
      args.add_friend_first_draw = true;
      ImGui::SetKeyboardFocusHere();
    }

    ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x);
    ImGui::InputTextWithHint("##AddFriend", "0009XXXXXXXXXXXX", args.add_xuid_,
                             sizeof(args.add_xuid_),
                             ImGuiInputTextFlags_CharsHexadecimal |
                                 ImGuiInputTextFlags_CharsUppercase);
    ImGui::PopItemWidth();

    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
      ImGui::SetTooltip("Right Click/Gamepad A");
    }

    if (ImGui::IsItemFocused() && input.Activated()) {
      ImGui::OpenPopup("##AddFriendContexts");
    }

    if (ImGui::BeginPopupContextItem("##AddFriendContexts")) {
      args.add_friend_context_open = true;

      if (ImGui::MenuItem("Paste")) {
        const char* clipboard = ImGui::GetClipboardText();

        if (clipboard) {
          xe::string_util::copy_truncating(args.add_xuid_, clipboard,
                                           sizeof(args.add_xuid_));
        }
      }

      ImGui::Separator();

      if (ImGui::MenuItem("Clear")) {
        memset(args.add_xuid_, 0, sizeof(args.add_xuid_));
      }

      ImGui::EndPopup();
    } else {
      args.add_friend_context_open = false;
    }

    ImGui::BeginDisabled(!args.valid_xuid || args.are_friends || max_friends);
    if (ImGui::Button("Add", btn_size)) {
      args.added_friend =
          xeRequestFriend(imgui_drawer, profile, xuid, xuid_string);
    }
    ImGui::EndDisabled();

    ImGui::EndPopup();
  }

  return true;
}

bool xeRequestFriend(xe::ui::ImGuiDrawer* imgui_drawer, UserProfile* profile,
                     uint64_t target_xuid, const std::string& description) {
  // Every add goes past the hub first: the target decides who may add them,
  // and that decision is made server side so it cannot be skipped locally.
  const auto outcome = kernel_state()->GetXboxLiveAPI()->SendFriendRequest(
      profile->GetOnlineXUID(), target_xuid);

  if (outcome == XLiveAPI::FriendRequestOutcome::kPending) {
    kernel_state()->emulator()->display_window()->app_context().CallInUIThread(
        [imgui_drawer]() {
          new xe::ui::HostNotificationWindow(
              imgui_drawer, "Approval Required",
              "Your Friend Request has been sent, you will be notified if "
              "they approve it.",
              0);
        });

    // Not a friend yet - nothing is added locally until they approve.
    return false;
  }

  const bool added = kernel_state()->friends_manager()->AddFriend(
      profile->xuid(), target_xuid);

  const std::string desc = added ? description : "Failed!";

  kernel_state()->emulator()->display_window()->app_context().CallInUIThread(
      [imgui_drawer, desc]() {
        new xe::ui::HostNotificationWindow(imgui_drawer, "Added Friend", desc,
                                           0);
      });

  return added;
}

bool xeDrawFriendsContent(
    xe::ui::ImGuiDrawer* imgui_drawer, UserProfile* profile,
    ui::FriendsUIArgs& ui_args, std::vector<X_ONLINE_FRIEND>& presences,
    std::map<uint64_t, std::shared_ptr<xe::ui::ImmediateTexture>>&
        immediate_gamerpics) {
  if (!profile) {
    return false;
  }

  ImGuiViewport* viewport = ImGui::GetMainViewport();
  ImVec2 center = viewport->GetCenter();

  ImGui::SetNextWindowSizeConstraints(ImVec2(400, 205), ImVec2(400, 600));
  ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  // A popup, because this content is ALSO drawn inline inside the netplay
  // manager's own popup (profile_dialogs.cc ManagerDialog). Drawing it as a
  // window there would float it over that dialog instead of inside it.
  if (ImGui::BeginPopupModal("Friends", &ui_args.content_args.friends_open,
                             ImGuiWindowFlags_NoCollapse |
                                 ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_AlwaysVerticalScrollbar)) {
    ImGui::SetWindowFontScale(1.05f);

    // Get input only if we have focus
    const auto& input =
        imgui_drawer->GetFocusManager()->XamInputFocus("FriendsDialog");

    if (!ui_args.content_args.add_friend_args.add_friend_open &&
        !ui_args.content_args.add_friend_args.search_filter_context_open &&
        input.ShouldClose()) {
      ImGui::CloseCurrentPopup();
    }

    const float window_width = ImGui::GetContentRegionAvail().x;

    float btn_height = 25;
    float btn_width =
        (window_width * 0.5f) - (ImGui::GetStyle().ItemSpacing.x * 0.5f);
    ImVec2 half_width_btn = ImVec2(btn_width, btn_height);

    ImGui::Text("Search:");

    if (ui_args.content_args.first_draw) {
      ui_args.content_args.first_draw = false;
      ImGui::SetKeyboardFocusHere();
    }

    ImVec2 search_pos_input_start = ImGui::GetCursorPos();

    ui_args.content_args.filter.Draw("##Search", window_width);

    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("Right Click/Gamepad A");
    }

    ImVec2 search_pos_input_end = ImGui::GetCursorPos();

    if (ImGui::IsItemFocused() && input.Activated()) {
      ImGui::OpenPopup("##SearchFilter");
    }

    if (ImGui::BeginPopupContextItem("##SearchFilter")) {
      ui_args.content_args.add_friend_args.search_filter_context_open = true;

      if (ImGui::MenuItem("Paste")) {
        const char* clipboard = ImGui::GetClipboardText();

        if (clipboard) {
          xe::string_util::copy_truncating(
              ui_args.content_args.filter.InputBuf, clipboard,
              sizeof(ui_args.content_args.filter.InputBuf));

          ui_args.content_args.filter.Build();
        }
      }

      ImGui::Separator();

      if (ImGui::MenuItem("Clear")) {
        memset(ui_args.content_args.filter.InputBuf, 0,
               sizeof(ui_args.content_args.filter.InputBuf));
        ui_args.content_args.filter.Build();
      }

      ImGui::EndPopup();
    } else {
      ui_args.content_args.add_friend_args.search_filter_context_open = false;
    }

    if (std::string(ui_args.content_args.filter.InputBuf).empty()) {
      ImGui::SetCursorPos(ImVec2(search_pos_input_start.x + 4,
                                 search_pos_input_start.y + 3.5f));
      ImGui::TextDisabled("Gamertag or XUID...");
    }

    ImGui::SetCursorPos(search_pos_input_end);

    const uint32_t friends_count =
        kernel_state()->friends_manager()->GetFriendsCount(profile->xuid());

    const std::string friends_total = fmt::format("{}/100", friends_count);

    ImGui::SetCursorPosX((ImGui::GetCursorPosX() + window_width -
                          ImGui::CalcTextSize(friends_total.c_str()).x));
    ImGui::Text(friends_total.c_str());

    ImGui::SetCursorPosY((ImGui::GetCursorPosY() - ImGui::GetTextLineHeight()) -
                         4);

    ImGui::Text("Filters:");

    ImGui::Checkbox("Joinable", &ui_args.content_args.filter_joinable);
    ImGui::SameLine();
    ImGui::Checkbox("Same Game", &ui_args.content_args.filter_title);
    ImGui::SameLine();
    ImGui::Checkbox("Hide Offline", &ui_args.content_args.filter_offline);

    ImGui::Spacing();
    ImGui::Spacing();

    if (ImGui::Button("Add Friend", half_width_btn)) {
      ui_args.content_args.add_friend_args.add_friend_open = true;

      // Push it onto the focus stack, otherwise XamInputFocus never answers
      // for it and Back/B cannot close it.
      imgui_drawer->GetFocusManager()->UIChildFocus("FriendsDialog",
                                                    "AddFriendDialog");

      ImGui::OpenPopup("Add Friend");
    }

    ImGui::SameLine();

    // Browse who is on the hub instead of needing to know a XUID.
    if (ImGui::Button("Player Search", half_width_btn)) {
      ui_args.content_args.player_search_open = true;
    }

    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("Search players, or browse who is recently active.");
    }

    if (ImGui::Button("Recent Players", half_width_btn)) {
      ui_args.content_args.recent_players_open = true;
    }

    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("Players you shared a session with in the last 48h.");
    }

    ImGui::SameLine();

    if (ImGui::Button("Blocked Players", half_width_btn)) {
      ui_args.content_args.blocked_list_open = true;
    }

    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("See who you have blocked, and unblock them.");
    }

    ImGui::Spacing();

    // Who is allowed to add this player. Enforced by the hub, not here.
    ImGui::TextUnformatted("Who can add me:");

    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);

    static const char* privacy_modes[] = {"Anyone", "Friends of friends",
                                          "Approval required"};

    if (ImGui::Combo("##FriendPrivacy", &ui_args.content_args.friend_privacy,
                     privacy_modes, std::size(privacy_modes))) {
      ui_args.content_args.publish_privacy = true;
    }

    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip(
          "Approval required stops strangers adding you, and so keeps them "
          "out of your games.");
    }

    ImGui::BeginDisabled(!friends_count);
    if (ImGui::Button("Refresh", half_width_btn)) {
      ui_args.content_args.refresh_presence = true;
    }
    ImGui::EndDisabled();

    ImGui::SameLine();

    ImGui::BeginDisabled(!friends_count);
    if (ImGui::Button("Remove All", half_width_btn)) {
      ImGui::OpenPopup("Remove All Friends");
    }
    ImGui::EndDisabled();

    xeDrawAddFriend(imgui_drawer, profile,
                    ui_args.content_args.add_friend_args);

    if (ui_args.content_args.add_friend_args.added_friend) {
      ui_args.content_args.refresh_presence = true;
      ui_args.content_args.add_friend_args.added_friend = false;
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    for (uint32_t index = 0; auto& presence : presences) {
      bool filter_gamertags =
          ui_args.content_args.filter.PassFilter(presence.Gamertag);
      bool filter_xuid = ui_args.content_args.filter.PassFilter(
          fmt::format("{:016X}", presence.xuid.get()).c_str());

      if (filter_gamertags || filter_xuid) {
        if (profile->GetOnlineXUID() == presence.xuid.get()) {
          continue;
        }

        const bool same_title =
            presence.title_id.get() == kernel_state()->title_id();

        if (ui_args.content_args.filter_joinable &&
            (!presence.session_id.as_uint64() || !same_title)) {
          continue;
        }

        if (ui_args.content_args.filter_title && !same_title) {
          continue;
        }

        if (ui_args.content_args.filter_offline &&
            (!presence.state.get() || !IsValidXUID(presence.xuid.get()))) {
          continue;
        }

        std::shared_ptr<xe::ui::ImmediateTexture> gamerpic = {};

        if (immediate_gamerpics.contains(presence.xuid.get())) {
          gamerpic = immediate_gamerpics.at(presence.xuid.get());
        }

        uint64_t selected_xuid_ = 0;
        uint64_t removed_xuid_ = 0;
        xeDrawFriendContent(imgui_drawer, profile, gamerpic, presence,
                            &selected_xuid_, &removed_xuid_);

        if (removed_xuid_) {
          presences.erase(presences.begin() + index);
          removed_xuid_ = 0;
        }

        ImGui::Separator();
        ImGui::Spacing();
        ImGui::Spacing();
      }

      index++;
    }

    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(225, 90), ImVec2(225, 90));
    if (ImGui::BeginPopupModal("Remove All Friends", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
      float btn_width = (ImGui::GetContentRegionAvail().x * 0.5f) -
                        (ImGui::GetStyle().ItemSpacing.x * 0.5f);
      ImVec2 btn_size = ImVec2(btn_width, btn_height);

      const std::string desc = "Are you sure?";

      ImVec2 desc_size = ImGui::CalcTextSize(desc.c_str());

      ImGui::SetCursorPosX((ImGui::GetWindowWidth() - desc_size.x) * 0.5f);
      ImGui::Text(desc.c_str());
      ImGui::Separator();

      if (ImGui::Button("Yes", btn_size)) {
        kernel_state()->friends_manager()->ClearFriends(profile->xuid());

        kernel_state()
            ->emulator()
            ->display_window()
            ->app_context()
            .CallInUIThread([&]() {
              new xe::ui::HostNotificationWindow(
                  imgui_drawer, "Removed All Friends", "Success", 0);
            });

        ImGui::CloseCurrentPopup();
      }

      ImGui::SameLine();

      if (ImGui::Button("Cancel", btn_size)) {
        ImGui::CloseCurrentPopup();
      }

      ImGui::EndPopup();
    }

    // Child dialogs are drawn HERE, inside this popup, so ImGui stacks them
    // one level deeper. Opened at root level instead they would replace this
    // popup, and closing them would tear down everything beneath.
    ui::xeDrawFriendsChildren(imgui_drawer, profile, ui_args);

    ImGui::EndPopup();
  }

  return true;
}

bool xeDrawSessionContent(xe::ui::ImGuiDrawer* imgui_drawer,
                          UserProfile* profile,
                          std::unique_ptr<SessionObjectJSON>& session) {
  const uint32_t user_index =
      kernel_state()->xam_state()->GetUserIndexAssignedToProfileFromXUID(
          profile->GetOnlineXUID());

  const auto& title_version = kernel_state()->emulator()->title_version();

  bool version_mismatch = title_version != session->Version();

  uint32_t num_players =
      session->FilledPublicSlotsCount() + session->FilledPrivateSlotsCount();

  ImGui::Text(fmt::format("Players: {}", num_players).c_str());

  if (!session->Version().empty()) {
    ImGui::Text(fmt::format("Version: {}", session->Version()).c_str());
  }

  ImGui::Text(fmt::format("Open Private Slots: {}",
                          session->OpenPrivateSlotsCount().get())
                  .c_str());
  ImGui::Text(fmt::format("Open Public Slots: {}",
                          session->OpenPublicSlotsCount().get())
                  .c_str());

  // Green/red rather than plain text: whether the host is on the relay decides
  // whether it is reachable at all from behind NAT, so it wants to be readable
  // at a glance.
  const bool host_on_transport = session->Transport();
  ImGui::Text("NexiaHub-Transport:");
  ImGui::SameLine();
  ImGui::PushStyleColor(ImGuiCol_Text, host_on_transport
                                           ? IM_COL32(30, 130, 20, 255)
                                           : IM_COL32(240, 50, 50, 255));
  ImGui::Text(host_on_transport ? "Yes" : "No");
  ImGui::PopStyleColor();

  ImGui::Spacing();
  ImGui::Spacing();

  const std::string join_label =
      std::format("Join Session##{}", session->SessionID());

  bool caller = MacAddress(session->MacAddress()) == GetConsoleMacAddress();

  std::string version_text = "Version mismatch!";

  auto version_width_btn = (ImGui::GetContentRegionAvail().x -
                            ImGui::CalcTextSize(version_text.c_str()).x) *
                           0.5f;

  ImGui::SetCursorPosX(version_width_btn);
  ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(240, 50, 50, 255));
  if (version_mismatch && !session->Version().empty()) {
    ImGui::Text("Version mismatch!");
  }
  ImGui::PopStyleColor();

  ImGui::Spacing();
  ImGui::Spacing();

  // What is player presence session is null?
  ImGui::BeginDisabled(!session->SessionID_UInt() || caller);
  if (ImGui::Button(join_label.c_str(),
                    ImVec2(ImGui::GetContentRegionAvail().x, 25))) {
    X_INVITE_INFO invite = {};

    invite.xuid_invitee = profile->GetOnlineXUID();
    invite.xuid_inviter = session->XUID_UInt();
    invite.title_id = kernel_state()->title_id();
    invite.from_game_invite = true;

    profile->SetSelfInvite(invite);

    kernel_state()->BroadcastNotification(kXNotificationLiveInviteAccepted,
                                          user_index);
  }
  ImGui::EndDisabled();

  if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
    if (caller) {
      ImGui::SetTooltip("Cannot join session from the same console.");
    } else {
      ImGui::SetTooltip("Join gaming session");
    }
  }

  return true;
}

bool xeDrawSessionsContent(
    xe::ui::ImGuiDrawer* imgui_drawer, UserProfile* profile,
    ui::SessionsContentArgs& sessions_args,
    std::vector<std::unique_ptr<SessionObjectJSON>>* sessions) {
  ImVec2 center = ImGui::GetMainViewport()->GetCenter();

  ImGui::SetNextWindowSizeConstraints(ImVec2(300, 150), ImVec2(300, 600));
  ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
  auto* sessions_focus_manager = imgui_drawer->GetFocusManager();

  if (ImGui::BeginPopupModal("Sessions", &sessions_args.sessions_open,
                             ImGuiWindowFlags_NoCollapse |
                                 ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_AlwaysVerticalScrollbar)) {
    // Get input only if we have focus
    const auto& input = sessions_focus_manager->XamInputFocus("SessionsDialog");

    ImGui::SetWindowFontScale(1.05f);

    if (input.ShouldClose()) {
      ImGui::CloseCurrentPopup();
    }

    bool in_game = kernel_state()->emulator()->title_id();

    if (in_game) {
      ImGui::Text(
          fmt::format("{}", kernel_state()->emulator()->title_name()).c_str());
    }

    ImGui::Spacing();
    ImGui::Spacing();

    ImGui::Text(
        fmt::format("Available Sessions: {}", sessions->size()).c_str());

    ImGui::Spacing();
    ImGui::Spacing();

    ImGui::Checkbox("Hide My Sessions", &sessions_args.filter_own);

    ImGui::Spacing();

    if (ImGui::Button("Refresh",
                      ImVec2(ImGui::GetContentRegionAvail().x, 25))) {
      sessions->clear();
      sessions_args.refresh_sessions = true;
    }

    ImGui::Separator();

    ImGui::Spacing();
    ImGui::Spacing();

    if (sessions_args.refresh_sessions || sessions_args.refresh_sessions_sync) {
      auto run = [sessions]() {
        *sessions = kernel_state()->GetXboxLiveAPI()->GetTitleSessions();
      };

      if (sessions_args.refresh_sessions_sync) {
        run();

        sessions_args.refresh_sessions_sync = false;
      } else {
        std::thread refresh_sessions_thread(run);
        refresh_sessions_thread.detach();

        sessions_args.refresh_sessions = false;
      }
    }

    for (auto& session : *sessions) {
      bool caller = MacAddress(session->MacAddress()) == GetConsoleMacAddress();
      if (sessions_args.filter_own && caller) {
        continue;
      }

      xeDrawSessionContent(imgui_drawer, profile, session);

      ImGui::Separator();
      ImGui::Spacing();
      ImGui::Spacing();
    }

    ImGui::EndPopup();
  }

  return true;
}

bool xeDrawMyDeletedProfiles(
    xe::ui::ImGuiDrawer* imgui_drawer, ui::MyDeletedProfilesArgs& args,
    std::map<uint64_t, std::string>* deleted_profiles) {
  if (!deleted_profiles) {
    return false;
  }

  ImGuiViewport* viewport = ImGui::GetMainViewport();
  ImVec2 center = viewport->GetCenter();

  float btn_height = 25;
  ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSizeConstraints(ImVec2(250, 115), ImVec2(250, 415));
  if (ImGui::BeginPopupModal("Deleted Profiles", &args.deleted_profiles_open,
                             ImGuiWindowFlags_AlwaysAutoResize)) {
    // Get input only if we have focus
    const auto& input =
        imgui_drawer->GetFocusManager()->XamInputFocus("DeletedProfilesDialog");

    if (input.ShouldClose()) {
      ImGui::CloseCurrentPopup();
    }

    float btn_width = (ImGui::GetContentRegionAvail().x * 0.5f) -
                      (ImGui::GetStyle().ItemSpacing.x * 0.5f);
    ImVec2 btn_size = ImVec2(btn_width, btn_height);

    const std::string desc =
        fmt::format("Deleted Profiles: {}", deleted_profiles->size());

    ImVec2 desc_size = ImGui::CalcTextSize(desc.c_str());

    ImGui::SetCursorPosX((ImGui::GetWindowWidth() - desc_size.x) * 0.5f);
    ImGui::Text(desc.c_str());
    ImGui::Separator();
    ImGui::Spacing();

    for (const auto& [xuid, gamertag] : *deleted_profiles) {
      ImGui::Spacing();
      ImGui::Spacing();

      std::string xuid_str = fmt::format("XUID: {:016X}", xuid);
      std::string gamertag_str = fmt::format("Gamertag: {}", gamertag);

      ImGui::Text(xuid_str.c_str());
      ImGui::Text(gamertag_str.c_str());

      ImGui::Separator();
    }

    ImGui::EndPopup();
  }

  return true;
}

void xeDrawUPnPAndPorts(xe::ui::ImGuiDrawer* imgui_drawer,
                        ui::UPnPAndPortsArgs& args, UPnP* upnp) {
  ImGuiViewport* viewport = ImGui::GetMainViewport();
  ImVec2 center = viewport->GetCenter();

  float btn_height_padding = ImGui::GetStyle().FramePadding.x * 2.5f;
  float btn_width_padding = ImGui::GetStyle().FramePadding.x * 5.0f;

  auto centre_text = [](std::string text) {
    ImVec2 text_size = ImGui::CalcTextSize(text.c_str());
    ImGui::SetCursorPosX((ImGui::GetWindowWidth() - text_size.x) * 0.5f);
    ImGui::Text(text.c_str());
    ImGui::Separator();
  };

  if (args.first_draw) {
    args.first_draw = false;

    if (cvars::upnp && upnp) {
      upnp->Start();
    }
  }

  float btn_height = 25;
  ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSizeConstraints(ImVec2(500, 0), ImVec2(500, 500));
  if (ImGui::BeginPopupModal("UPnP and Ports", &args.dialog_open,
                             ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_NoResize |
                                 ImGuiWindowFlags_NoMove)) {
    // Get input only if we have focus
    const auto& input =
        imgui_drawer->GetFocusManager()->XamInputFocus("UPnPAndPortsDialog");

    if (input.ShouldClose()) {
      ImGui::CloseCurrentPopup();
    }

    std::string lbl_toggle_upnp = cvars::upnp ? "Disable UPnP" : "Enable UPnP";
    ImVec2 toggle_upnp_lbl_size = ImGui::CalcTextSize(lbl_toggle_upnp.c_str());
    ImVec2 toggle_upnp_btn_size =
        ImVec2(toggle_upnp_lbl_size.x + btn_width_padding,
               toggle_upnp_lbl_size.y + btn_height_padding);

    if (ImGui::Button(lbl_toggle_upnp.c_str(), toggle_upnp_btn_size)) {
      const bool upnp_state = !cvars::upnp;

      UPnP::SetUPnPState(upnp_state);

      if (upnp) {
        if (upnp_state) {
          if (!upnp->IsActive()) {
            upnp->Start();
          }

          upnp->OpenTrackedPorts();
        } else {
          upnp->CloseOpenPorts();
        }
      }
    }

    if (cvars::upnp && upnp && upnp->IsActive() &&
        kernel_state()->emulator()->is_title_open()) {
      std::string lbl_refresh_ports = "Refresh Ports";
      ImVec2 refresh_ports_lbl_size =
          ImGui::CalcTextSize(lbl_refresh_ports.c_str());
      ImVec2 refresh_upnp_btn_size =
          ImVec2(refresh_ports_lbl_size.x + btn_width_padding,
                 refresh_ports_lbl_size.y + btn_height_padding);

      ImGui::SameLine();

      ImGui::BeginDisabled(upnp->GetOpenedPorts().empty());
      if (ImGui::Button("Refresh Ports", refresh_upnp_btn_size)) {
        upnp->RefreshPorts();
      }
      ImGui::EndDisabled();
    }

    ImGui::SameLine();

    std::string lbl_wiki_desc = "UPnP & Port Forwarding";
    ImVec2 wiki_desc_size = ImGui::CalcTextSize(lbl_wiki_desc.c_str());

    const float pos_x = ImGui::GetCursorPosX();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                         ImGui::GetContentRegionAvail().x - wiki_desc_size.x);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() -
                         ImGui::GetStyle().ItemSpacing.y);
    ImGui::TextLinkOpenURL(lbl_wiki_desc.c_str(),
                           "https://github.com/AdrianCassar/xenia-canary/"
                           "wiki/UPnP-&-Port-Forwarding");
    ImGui::SetCursorPosX(pos_x);

    ImGui::Spacing();
    ImGui::Separator();

    if (!upnp) {
      centre_text("UPnP failed to initialize!");
      ImGui::EndPopup();
      return;
    }

    if (cvars::upnp) {
      if (upnp->IsActive()) {
        ImGui::Text("UPnP device found!");
        ImGui::Spacing();
      } else {
        ImGui::Text(
            "No UPnP devices discovered! Please check UPnP is supported or "
            "enabled on your router.");
        ImGui::Spacing();
      }
    }

    if (!kernel_state()->emulator()->is_title_open()) {
      centre_text("Game is not running!");
      ImGui::EndPopup();
      return;
    }

    if (kernel_state()->emulator()->is_title_open()) {
      if (!cvars::upnp || !upnp->IsActive()) {
        if (!upnp->GetTrackedPorts().empty()) {
          ImGui::Text("Tracked Ports:");
          ImGui::Spacing();

          auto& tracked_ports = upnp->GetTrackedPorts();

          if (ImGui::BeginTable("##PortsTable", 2,
                                ImGuiTableFlags_SizingStretchProp |
                                    ImGuiTableFlags_Borders)) {
            ImGui::TableSetupColumn("Protocol");
            ImGui::TableSetupColumn("Port");

            ImGui::TableHeadersRow();

            for (const auto& [protocol, internal_ports] : tracked_ports) {
              for (const auto& internal_port : internal_ports) {
                ImGui::TableNextRow();

                ImGui::TableNextColumn();
                ImGui::Text(protocol.c_str());

                ImGui::TableNextColumn();
                ImGui::Text(fmt::format("{}", internal_port).c_str());
              }
            }
            ImGui::EndTable();
          }
        } else {
          centre_text("No ports are tracked!");
        }
      } else if (upnp->IsActive()) {
        if (!upnp->GetTrackedPorts().empty()) {
          auto& tracked_ports = upnp->GetTrackedPorts();

          ImGui::Spacing();

          if (upnp->IsVariableLeaseSupported()) {
            ImGui::TextWrapped(
                "Your router supports variable UPnP lease times. UPnP ports "
                "have "
                "a lease time of 1 hour, every 45 minutes UPnP will reset the "
                "lease time to 1 hour.");
          } else {
            ImGui::TextWrapped(
                "Your router only supports permanent lease times.");
          }

          ImGui::Spacing();

          ImGui::TextWrapped("All ports are closed upon exit.");

          ImGui::Spacing();
          ImGui::Spacing();

          if (ImGui::BeginTable("##PortsTable", 5,
                                ImGuiTableFlags_SizingStretchProp |
                                    ImGuiTableFlags_Borders)) {
            ImGui::TableSetupColumn("Protocol");
            ImGui::TableSetupColumn("Port");
            ImGui::TableSetupColumn("Error Code");
            ImGui::TableSetupColumn("Status");
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed,
                                    150.0f);

            ImGui::TableHeadersRow();

            auto& port_results = upnp->GetPortBindingResults();
            const auto opened_ports = upnp->GetOpenedPorts();

            for (const auto& [protocol, internal_ports] : tracked_ports) {
              for (const auto& internal_port : internal_ports) {
                bool is_port_open = false;

                if (opened_ports.contains(protocol)) {
                  if (opened_ports.at(protocol).contains(internal_port)) {
                    is_port_open = true;
                  }
                }

                int32_t error_code = -1;

                if (port_results.contains(protocol)) {
                  if (port_results.at(protocol).contains(internal_port)) {
                    error_code = port_results.at(protocol).at(internal_port);
                  }
                }

                ImGui::TableNextRow();

                ImGui::TableNextColumn();
                ImGui::Text(protocol.c_str());

                ImGui::TableNextColumn();
                ImGui::Text(fmt::format("{}", internal_port).c_str());

                ImGui::TableNextColumn();
                ImGui::Text(fmt::format("{}", error_code).c_str());

                ImGui::TableNextColumn();
                std::string error_status;

                if (!is_port_open && error_code == -1) {
                  error_status = "Port Closed";
                } else {
                  if (error_code < 0) {
                    error_status =
                        UPnP::GetMiniUPnPcErrorCodeToDesc(error_code);
                  } else {
                    error_status = UPnP::GetUPnPErrorCodeToDesc(error_code);
                  }
                }

                ImGui::TextWrapped(error_status.c_str());

                ImGui::TableNextColumn();

                float width = (ImGui::GetContentRegionAvail().x -
                               ImGui::GetStyle().ItemSpacing.x) /
                              2.0f;

                std::string lbl_open_port = "Open";
                ImVec2 open_port_lbl_size =
                    ImGui::CalcTextSize(lbl_open_port.c_str());
                ImVec2 open_ports_btn_size =
                    ImVec2(width, open_port_lbl_size.y + btn_height_padding);

                std::string open_lbl = fmt::format("{}## {}({})", lbl_open_port,
                                                   internal_port, protocol);

                ImGui::BeginDisabled(is_port_open);
                if (ImGui::Button(open_lbl.c_str(), open_ports_btn_size)) {
                  upnp->AddPort(upnp->GetLocalIP(), internal_port, protocol);
                }
                ImGui::EndDisabled();

                ImGui::SameLine();

                std::string lbl_close_port = "Close";
                ImVec2 close_port_lbl_size =
                    ImGui::CalcTextSize(lbl_close_port.c_str());
                ImVec2 close_port_btn_size =
                    ImVec2(width, close_port_lbl_size.y + btn_height_padding);

                std::string lbl_close = fmt::format(
                    "{}## {}({})", lbl_close_port, internal_port, protocol);

                ImGui::BeginDisabled(!is_port_open);
                if (ImGui::Button(lbl_close.c_str(), close_port_btn_size)) {
                  upnp->RemovePort(internal_port, protocol);
                }
                ImGui::EndDisabled();
              }
            }
            ImGui::EndTable();
          }
        } else {
          centre_text("No ports have opened!");
        }
      }
    }

    ImGui::EndPopup();
  }
}

X_RESULT xeXamShowSigninUI(uint32_t user_index, uint32_t users_needed,
                           uint32_t flags) {
  // Mask values vary. Probably matching user types? Local/remote?
  // Games seem to sit and loop until we trigger sign in notification.
  if (users_needed != 1 && users_needed != 2 && users_needed != 4) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (cvars::headless) {
    return xeXamDispatchHeadlessAsync([users_needed]() {
      std::map<uint8_t, uint64_t> xuids;

      for (uint32_t i = 0; i < XUserMaxUserCount; i++) {
        UserProfile* profile = kernel_state()->xam_state()->GetUserProfile(i);
        if (profile) {
          xuids[i] = profile->xuid();
          if (xuids.size() >= users_needed) {
            break;
          }
        }
      }

      kernel_state()->xam_state()->profile_manager()->LoginMultiple(xuids);
    });
  }

  // A title asking for sign-in when somebody is already signed in gets the
  // profiles that are already there - putting the player picker in front of
  // the user again is just an extra dismissal on every boot. Opening the
  // emulator's profile modal is an explicit request to change accounts, so
  // the picker is still shown while that is up.
  const bool allows_sign_out =
      (flags & static_cast<uint32_t>(SigninUiFlags::AllowSignout)) != 0;
  const bool completes_sign_in =
      (flags & static_cast<uint32_t>(SigninUiFlags::CompleteSignIn)) != 0;
  const bool chosen_on_dashboard =
      kernel_state()->title_id() == kDashboardID && !completes_sign_in;
  if (!allows_sign_out && !chosen_on_dashboard &&
      !kernel_state()->xam_state()->profile_dialog_open()) {
    std::map<uint8_t, uint64_t> signed_in;

    for (uint32_t i = 0; i < XUserMaxUserCount; i++) {
      // A request for one specific slot is only satisfied by that slot.
      if (user_index != XUserIndexAny && user_index != i) {
        continue;
      }
      UserProfile* profile = kernel_state()->xam_state()->GetUserProfile(i);
      if (profile) {
        signed_in[static_cast<uint8_t>(i)] = profile->xuid();
      }
    }

    if (signed_in.size() >= users_needed) {
      // Titles sit and loop until the sign-in notification arrives, so raise
      // it exactly as LoginMultiple would have once the picker closed.
      int slots_mask = 0;
      for (const auto& [slot, xuid] : signed_in) {
        slots_mask |= (1 << slot);
      }
      kernel_state()->BroadcastNotification(kXNotificationSystemSignInChanged,
                                            slots_mask);
      if (kernel_state()->title_id() == kDashboardID &&
          !kernel_state()->xam_state()->IsUIActive()) {
        kernel_state()->xam_state()->is_xam_dialog_present_.store(true);
        kernel_state()->BroadcastNotification(kXNotificationSystemUI, true);
        std::thread([]() {
          xe::threading::Sleep(kUIDelayMillis * 2);
          kernel_state()->xam_state()->is_xam_dialog_present_.store(false);
          kernel_state()->BroadcastNotification(kXNotificationSystemUI, false);
        }).detach();
      }
      return X_ERROR_SUCCESS;
    }
  }

  if (kernel_state()->xam_state()->IsUIActive()) {
    return X_ERROR_ACCESS_DENIED;
  }

  kernel_state()->xam_state()->is_xam_dialog_present_.store(true);

  auto close = [](ui::SigninUI* dialog) -> void {};

  const Emulator* emulator = kernel_state()->emulator();
  xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();
  return xeXamDispatchDialogAsync<ui::SigninUI>(
      new ui::SigninUI(
          imgui_drawer, kernel_state()->xam_state()->profile_manager(),
          emulator->input_system()->GetLastUsedSlot(), users_needed, flags),
      close);
}

static X_RESULT ShowBuiltInCreateProfile();

X_RESULT xeXamShowCreateProfileUIEx(uint32_t user_index, dword_t flag,
                                    char* unkn2_ptr) {
  if (cvars::headless) {
    return X_ERROR_SUCCESS;
  }

  if (kernel_state()->xam_state()->IsUIActive()) {
    return X_ERROR_ACCESS_DENIED;
  }

  if (cvars::create_profile_xex &&
      SystemUiHost::Get().RequestCreateProfile(
          user_index, flag, unkn2_ptr ? std::string(unkn2_ptr) : std::string(),
          []() { ShowBuiltInCreateProfile(); })) {
    return X_ERROR_SUCCESS;
  }
  return ShowBuiltInCreateProfile();
}

static X_RESULT ShowBuiltInCreateProfile() {
  Emulator* emulator = kernel_state()->emulator();
  xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();

  kernel_state()->xam_state()->is_xam_dialog_present_.store(true);

  auto close = [](ui::CreateProfileUI* dialog) -> void {};

  return xeXamDispatchDialogAsync<ui::CreateProfileUI>(
      new ui::CreateProfileUI(imgui_drawer, emulator), close);
}

dword_result_t XamShowSigninUI_entry(dword_t users_needed, dword_t flags) {
  return xeXamShowSigninUI(XUserIndexAny, users_needed, flags);
}
DECLARE_XAM_EXPORT1(XamShowSigninUI, kUserProfiles, kImplemented);

dword_result_t XamShowSigninUIEx_entry(
    dword_t users_needed, dword_t flags,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  X_RESULT result = xeXamShowSigninUI(XUserIndexAny, users_needed, flags);
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr, result);
    return X_ERROR_IO_PENDING;
  } else {
    return result;
  }
}
DECLARE_XAM_EXPORT1(XamShowSigninUIEx, kUserProfiles, kSketchy);

dword_result_t XamShowNuiSigninUI_entry(dword_t tracking_id, dword_t user_index,
                                        dword_t flags) {
  auto result = kernel_state()->nui()->NuiHudCheck(tracking_id);
  if (result) {
    return result;
  }
  uint32_t users_needed = 1;
  uint32_t sent_flags = flags | static_cast<uint32_t>(SigninUiFlags::NUI);
  // xeXamNuiHudCheck(tracking_id) = success then continue else return
  return xeXamShowSigninUI(user_index, users_needed, sent_flags);
}
DECLARE_XAM_EXPORT1(XamShowNuiSigninUI, kUserProfiles, kSketchy);

dword_result_t XamShowSigninUIp_entry(dword_t user_index, dword_t users_needed,
                                      dword_t flags) {
  return xeXamShowSigninUI(user_index, users_needed, flags);
}
DECLARE_XAM_EXPORT1(XamShowSigninUIp, kUserProfiles, kImplemented);

dword_result_t XamShowCreateProfileUIEx_entry(dword_t user_index, dword_t flag,
                                              lpstring_t unkn2_ptr) {
  return xeXamShowCreateProfileUIEx(user_index, flag, unkn2_ptr);
}
DECLARE_XAM_EXPORT1(XamShowCreateProfileUIEx, kUserProfiles, kImplemented);

dword_result_t XamShowCreateProfileUI_entry(dword_t user_index, dword_t flag) {
  return xeXamShowCreateProfileUIEx(user_index, flag, 0);
}
DECLARE_XAM_EXPORT1(XamShowCreateProfileUI, kUserProfiles, kImplemented);

dword_result_t XamShowAchievementsUI_entry(dword_t user_index,
                                           dword_t title_id) {
  auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_ERROR_NO_SUCH_USER;
  }

  uint32_t proper_title_id =
      title_id ? title_id.value()
               : kernel_state()->xam_state()->spa_info()->title_id();

  const auto info =
      kernel_state()->xam_state()->user_tracker()->GetUserTitleInfo(
          user->xuid(), proper_title_id);

  if (!info) {
    return X_ERROR_NO_SUCH_USER;
  }

  xe::ui::ImGuiDrawer* imgui_drawer =
      kernel_state()->emulator()->imgui_drawer();

  auto close = [](ui::GameAchievementsUI* dialog) -> void {};
  return xeXamDispatchDialogAsync<ui::GameAchievementsUI>(
      new ui::GameAchievementsUI(imgui_drawer, ImVec2(100.f, 100.f),
                                 &info.value(), user),
      close);
}
DECLARE_XAM_EXPORT1(XamShowAchievementsUI, kUserProfiles, kStub);

dword_result_t XamShowGamerCardUI_entry(dword_t user_index) {
  auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_ERROR_ACCESS_DENIED;
  }

  xe::ui::ImGuiDrawer* imgui_drawer =
      kernel_state()->emulator()->imgui_drawer();

  auto close = [](ui::GamercardUI* dialog) -> void {};
  return xeXamDispatchDialogAsync<ui::GamercardUI>(
      new ui::GamercardUI(kernel_state()->emulator()->display_window(),
                          imgui_drawer, kernel_state(), user->xuid()),
      close);
}
DECLARE_XAM_EXPORT1(XamShowGamerCardUI, kUserProfiles, kImplemented);

dword_result_t XamShowEditProfileUI_entry(dword_t user_index) {
  auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_ERROR_ACCESS_DENIED;
  }

  xe::ui::ImGuiDrawer* imgui_drawer =
      kernel_state()->emulator()->imgui_drawer();

  auto close = [](ui::GamercardUI* dialog) -> void {};
  return xeXamDispatchDialogAsync<ui::GamercardUI>(
      new ui::GamercardUI(kernel_state()->emulator()->display_window(),
                          imgui_drawer, kernel_state(), user->xuid()),
      close);
}
DECLARE_XAM_EXPORT1(XamShowEditProfileUI, kUserProfiles, kImplemented);

static std::atomic<bool> gamercard_open = false;

dword_result_t XamShowGamerCardUIForXUID_entry(dword_t user_index,
                                               qword_t xuid_player) {
  uint64_t xuid = xuid_player;

  // Prevent 584111F7 from opening gamercard multiple times.
  if (gamercard_open) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (user_index >= XUserMaxUserCount) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (IsGuestXUID(xuid)) {
    return X_ERROR_INVALID_PARAMETER;
  }

  auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!xuid) {
    xuid = user->xuid();
  }

  if (!IsValidXUID(xuid)) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (IsOnlineXUID(xuid) &&
      !kernel_state()->xam_state()->user_tracker()->LoggedInToLive()) {
    return X_ERROR_ACCESS_DENIED;
  }

  if (xuid || xuid == user->xuid() || xuid == user->GetOnlineXUID()) {
    auto close = [](ui::GamercardFromXUIDUI* dialog) -> void {
      gamercard_open = false;
    };

    const Emulator* emulator = kernel_state()->emulator();
    xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();

    gamercard_open = true;

    return xeXamDispatchDialogAsync<ui::GamercardFromXUIDUI>(
        new ui::GamercardFromXUIDUI(imgui_drawer, xuid, user), close);
  }

  return X_ERROR_INVALID_PARAMETER;
}
DECLARE_XAM_EXPORT1(XamShowGamerCardUIForXUID, kUserProfiles, kStub);

// The dashboard hub apps' gamercard (POST /nexia/gamercard, answered in
// xam_xhttp.cc): the same checks and the same dialog as
// XamShowGamerCardUIForXUID above, callable with plain values.
uint32_t ShowHubGamerCard(uint32_t user_index, uint64_t xuid) {
  // One at a time, as the export; a second press while it is up is not an
  // error to report - the card is showing.
  if (gamercard_open) {
    return X_ERROR_SUCCESS;
  }
  if (user_index >= XUserMaxUserCount || !xuid || IsGuestXUID(xuid) ||
      !IsValidXUID(xuid)) {
    return X_ERROR_INVALID_PARAMETER;
  }
  auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_ERROR_INVALID_PARAMETER;
  }
  if (IsOnlineXUID(xuid) &&
      !kernel_state()->xam_state()->user_tracker()->LoggedInToLive()) {
    return X_ERROR_ACCESS_DENIED;
  }

  auto close = [](ui::GamercardFromXUIDUI* dialog) -> void {
    gamercard_open = false;
  };
  xe::ui::ImGuiDrawer* imgui_drawer =
      kernel_state()->emulator()->imgui_drawer();
  gamercard_open = true;
  return xeXamDispatchDialogAsync<ui::GamercardFromXUIDUI>(
      new ui::GamercardFromXUIDUI(imgui_drawer, xuid, user), close);
}

namespace {
// Keyboards the hub apps opened, by ticket. The app polls its ticket
// (GET /nexia/keyboard/<ticket>) because a request that waited for the user
// would hold the dashboard thread that sent it for as long as they type.
struct HubKeyboard {
  bool done = false;
  bool cancelled = false;
  std::string text;
};
std::mutex hub_keyboard_mutex;
std::map<uint32_t, HubKeyboard> hub_keyboards;
uint32_t hub_keyboard_next = 1;
}  // namespace

uint32_t OpenHubKeyboard(const std::string& title, const std::string& text,
                         bool password) {
  if (kernel_state()->xam_state()->IsUIActive()) {
    return 0;
  }
  uint32_t ticket;
  {
    std::lock_guard<std::mutex> lock(hub_keyboard_mutex);
    ticket = hub_keyboard_next++;
    if (!hub_keyboard_next) {
      hub_keyboard_next = 1;
    }
    hub_keyboards[ticket] = HubKeyboard{};
  }

  auto close = [ticket](xe::ui::KeyboardDialog* dialog) -> void {
    std::lock_guard<std::mutex> lock(hub_keyboard_mutex);
    auto it = hub_keyboards.find(ticket);
    if (it == hub_keyboards.end()) {
      return;
    }
    it->second.done = true;
    it->second.cancelled = dialog->was_cancelled();
    if (!it->second.cancelled) {
      it->second.text = dialog->result_text();
    }
  };

  kernel_state()->xam_state()->is_xam_dialog_present_.store(true);
  xe::ui::ImGuiDrawer* imgui_drawer =
      kernel_state()->emulator()->imgui_drawer();
  xeXamDispatchDialogAsync<xe::ui::KeyboardDialog>(
      xe::ui::KeyboardDialog::ShowKeyboard(
          imgui_drawer, title, text,
          password ? xe::ui::KeyboardDialog::InputType::kPassword
                   : xe::ui::KeyboardDialog::InputType::kText,
          nullptr),
      close);
  return ticket;
}

// Add Friend from the hub app: the same path as the Friends dialog's add
// (xeRequestFriend) - the hub decides, and an accepted request is added
// locally too. 0 added, 1 waiting for their approval, 2 failed.
// A friend added by XUID alone is stored as "Friend N" until a presence
// update brings the real name - which never comes for someone who is not
// online. The caller usually knows the name, so it is set at once.
static void NameHubFriend(uint64_t profile_xuid, uint64_t friend_xuid,
                          const std::string& gamertag) {
  if (gamertag.empty()) {
    return;
  }
  auto* friends = kernel_state()->friends_manager();
  const auto list = friends->GetFriends(profile_xuid);
  if (!list) {
    return;
  }
  for (X_ONLINE_FRIEND peer : *list) {
    if (static_cast<uint64_t>(peer.xuid) != friend_xuid) {
      continue;
    }
    std::memset(peer.Gamertag, 0, sizeof(peer.Gamertag));
    xe::string_util::copy_truncating(peer.Gamertag, gamertag.c_str(),
                                     xe::countof(peer.Gamertag));
    friends->UpdateFriend(profile_xuid, peer);
    return;
  }
}

uint32_t RequestHubFriend(uint32_t user_index, uint64_t target_xuid,
                          const std::string& gamertag) {
  auto* profile = kernel_state()->xam_state()->GetUserProfile(user_index);
  auto* xlive_api = kernel_state()->GetXboxLiveAPI();
  if (!profile || !xlive_api || !target_xuid) {
    return 2;
  }
  const auto outcome =
      xlive_api->SendFriendRequest(profile->GetOnlineXUID(), target_xuid);
  if (outcome == XLiveAPI::FriendRequestOutcome::kPending) {
    return 1;
  }
  auto* friends = kernel_state()->friends_manager();
  // Already a friend here: the hub accepted, so that is the answer. AddFriend
  // refuses a friend it already has, and that refusal was reported as
  // "couldn't be sent" - the hub only lacked the list (PublishFriendList).
  const bool added = friends->IsFriend(profile->xuid(), target_xuid) ||
                     friends->AddFriend(profile->xuid(), target_xuid);
  if (added) {
    const uint64_t profile_xuid = profile->xuid();
    NameHubFriend(profile_xuid, target_xuid, gamertag);
    std::thread([xlive_api, profile_xuid]() {
      xlive_api->PublishFriendList(profile_xuid);
    }).detach();
  }
  return added ? 0 : 2;
}

// ---- Join Game (the hub apps' Friends) -------------------------------------
// A friend is in a game this machine has (played.db) with the same title
// update (the per-title library): Join Game makes that update active,
// launches the game in place, and once the game is listening hands it the
// friend's session the way an accepted invite does (TakePendingHubJoin, from
// KernelState::RegisterNotifyListener).

namespace {
std::mutex hub_join_mutex;
uint32_t hub_join_title = 0;
uint64_t hub_join_inviter = 0;
std::string hub_join_update;
constexpr uint64_t kNoUpdateTag = 1;

// "TU-23", "TU 23", "tu23" and "23" are one update.
std::string UpdateKey(std::string label) {
  label = xe::utf8::lower_ascii(label);
  std::string key;
  for (const char c : label) {
    if (c != ' ' && c != '-' && c != '_') {
      key.push_back(c);
    }
  }
  if (key.rfind("tu", 0) == 0) {
    key = key.substr(2);
  }
  return key;
}

uint32_t ParseTitleVersion(const std::string& text) {
  uint32_t parts[4] = {};
  size_t part = 0;
  bool digits = false;
  for (const char c : text) {
    if (c >= '0' && c <= '9') {
      parts[part] = parts[part] * 10 + uint32_t(c - '0');
      digits = true;
      if (parts[part] > 0xFFFF) {
        return 0;
      }
    } else if (c == '.' && digits && part < 3) {
      ++part;
      digits = false;
    } else {
      return 0;
    }
  }
  if (part != 3 || !digits || parts[0] > 15 || parts[1] > 15 ||
      parts[3] > 255) {
    return 0;
  }
  return parts[0] << 28 | parts[1] << 24 | parts[2] << 8 | parts[3];
}

std::string FriendSessionVersion(uint64_t friend_xuid, uint32_t title_id) {
  auto* live = kernel_state()->GetXboxLiveAPI();
  if (!friend_xuid || !live) {
    return {};
  }
  const auto presence = live->GetFriendsPresence({friend_xuid});
  if (!presence) {
    return {};
  }
  for (const auto& player : presence->PlayersPresence()) {
    const uint64_t session_id = player.SessionID();
    if (player.XUID() == friend_xuid && player.TitleIDValue() == title_id &&
        session_id) {
      return live->XSessionGet(session_id, title_id).Version();
    }
  }
  return {};
}

void MatchRunningVersion(uint32_t title_id, uint32_t wanted,
                         const std::string& version, HubJoinTarget* target) {
  auto* updates = kernel_state()->emulator()->title_update_manager();
  uint32_t base = 0;
  const std::filesystem::path game = xe::to_path(target->path);
  if (xe::utf8::lower_ascii(xe::path_to_utf8(game.extension())) == ".xex") {
    base = xui::XexFileVersion(game);
  }
  if (!base && updates) {
    base = updates->GetBaseVersion(title_id);
  }

  uint32_t closest = UINT32_MAX;
  const auto consider = [&](uint32_t value, const std::string& id) {
    if (!value || value >> 8 != wanted >> 8) {
      return;
    }
    const uint32_t distance = value > wanted ? value - wanted : wanted - value;
    if (distance < closest) {
      closest = distance;
      target->update_id = id;
      target->ok = true;
    }
  };
  consider(base, util::kNoTitleUpdateId);
  if (updates) {
    updates->EnsureVersions(title_id);
    for (const auto& entry : updates->List(title_id)) {
      if (updates->IsInstalled(title_id, entry.id)) {
        consider(entry.version_value, entry.id);
      }
    }
  }
  if (!target->ok) {
    target->reason = "They are playing version " + version +
                     " of this game, and you don't have that title update.";
  }
}
}  // namespace

HubJoinTarget FindHubJoinTarget(uint32_t title_id, const std::string& update,
                                const std::string& hash, uint64_t friend_xuid) {
  HubJoinTarget target;
  auto* emulator = kernel_state()->emulator();
  if (!title_id || title_id == kDashboardID || !emulator) {
    target.reason = "There is no game to join.";
    return target;
  }

  auto* played = emulator->played_db();
  if (played && played->is_open()) {
    for (const auto& title : played->GetRecent(0)) {
      if (title.title_id == title_id && !title.is_xna) {
        target.path = xe::path_to_utf8(title.path);
        target.title_name = title.title_name;
        break;
      }
    }
  }
  if (target.path.empty()) {
    target.reason = "You don't have this game.";
    return target;
  }

  std::string running = FriendSessionVersion(friend_xuid, title_id);
  if (running.empty() && hash.empty()) {
    running = update;
  }
  if (const uint32_t version = ParseTitleVersion(running)) {
    MatchRunningVersion(title_id, version, running, &target);
    XELOGE("HubJoin: {:016X} runs {:08X} version {}, using {}", friend_xuid,
           title_id, running, target.ok ? target.update_id : target.reason);
    return target;
  }

  auto* updates = emulator->title_update_manager();
  if (update.empty() && hash.empty()) {
    // The friend runs the game with no update: so must we.
    target.update_id = util::kNoTitleUpdateId;
    target.ok = true;
    return target;
  }
  // By content hash where both sides have one: the same file hashes the same
  // everywhere. Otherwise by what presence carries, which is the .xexp's
  // version - matched against this library's versions first, since the
  // editable name differs per machine ("Title Update 4" here, "TU4" there).
  const std::string wanted_hash = xe::utf8::lower_ascii(hash);
  const std::string wanted = UpdateKey(update);
  if (updates) {
    for (const auto& entry : updates->List(title_id)) {
      if (!updates->IsInstalled(title_id, entry.id)) {
        continue;
      }
      const bool same =
          !wanted_hash.empty() && !entry.hash.empty()
              ? xe::utf8::lower_ascii(entry.hash) == wanted_hash
              : !wanted.empty() && (UpdateKey(entry.version) == wanted ||
                                    UpdateKey(entry.name) == wanted ||
                                    UpdateKey(entry.id) == wanted);
      if (same) {
        target.update_id = entry.id;
        target.ok = true;
        return target;
      }
    }
  }
  target.reason = "You don't have " +
                  (update.empty() ? "their update" : update) +
                  " for this game.";
  return target;
}

bool StartHubJoin(uint64_t inviter_xuid, uint32_t title_id,
                  const std::string& update, const std::string& hash) {
  const HubJoinTarget target =
      FindHubJoinTarget(title_id, update, hash, inviter_xuid);
  if (!target.ok) {
    auto* emulator = kernel_state()->emulator();
    emulator->display_window()->app_context().CallInUIThread(
        [emulator, reason = target.reason]() {
          new xe::ui::HostNotificationWindow(emulator->imgui_drawer(),
                                             "Join Failed!", reason, 0);
        });
    return false;
  }
  return StartHubJoin(inviter_xuid, title_id, target);
}

bool StartHubJoin(uint64_t inviter_xuid, uint32_t title_id,
                  const HubJoinTarget& target) {
  if (!target.ok || !inviter_xuid) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(hub_join_mutex);
    hub_join_title = title_id;
    hub_join_inviter = inviter_xuid;
    hub_join_update = target.update_id;
  }
  XELOGI("HubJoin: launching {:08X} ({}) with {} to join {:016X}", title_id,
         target.title_name, target.update_id, inviter_xuid);
  if (!LaunchGameLibraryItem(target.path)) {
    std::lock_guard<std::mutex> lock(hub_join_mutex);
    hub_join_title = 0;
    hub_join_inviter = 0;
    hub_join_update.clear();
    return false;
  }
  return true;
}

std::filesystem::path ApplyHubJoinUpdate(const std::filesystem::path& path) {
  uint32_t title_id = 0;
  std::string update_id;
  {
    std::lock_guard<std::mutex> lock(hub_join_mutex);
    title_id = hub_join_title;
    update_id = std::exchange(hub_join_update, {});
  }
  auto* updates = kernel_state()->emulator()->title_update_manager();
  if (update_id.empty() || !updates) {
    return path;
  }
  updates->SetActive(title_id, update_id == util::kNoTitleUpdateId
                                   ? std::string()
                                   : update_id);
  return updates->RelocateContentPath(title_id, path);
}

static uint64_t UpdateTagFromHash(const std::string& hash) {
  return hash.size() >= 16
             ? xe::string_util::from_string<uint64_t>(hash.substr(0, 16), true)
             : 0;
}

uint64_t ActiveUpdateTag(uint32_t title_id) {
  auto* updates = kernel_state()->emulator()->title_update_manager();
  if (!updates) {
    return 0;
  }
  const std::string active = updates->GetActive(title_id);
  if (active.empty() || active == util::kNoTitleUpdateId ||
      (title_id == kernel_state()->title_id() &&
       !kernel_state()->title_update_applied())) {
    return kNoUpdateTag;
  }
  updates->EnsureHashes(title_id);
  for (const auto& entry : updates->List(title_id)) {
    if (entry.id == active) {
      return UpdateTagFromHash(entry.hash);
    }
  }
  return 0;
}

std::string JoinWithUpdateTag(uint64_t inviter_xuid, uint32_t title_id,
                              uint64_t update_tag) {
  std::string update;
  std::string hash;
  if (update_tag != kNoUpdateTag) {
    const HubJoinTarget game = FindHubJoinTarget(title_id, "", "");
    if (!game.ok) {
      return game.reason;
    }
    auto* updates = kernel_state()->emulator()->title_update_manager();
    if (updates) {
      updates->EnsureHashes(title_id);
      for (const auto& entry : updates->List(title_id)) {
        if (updates->IsInstalled(title_id, entry.id) &&
            UpdateTagFromHash(entry.hash) == update_tag) {
          update = entry.version;
          hash = entry.hash;
          break;
        }
      }
    }
    if (hash.empty()) {
      return "You don't have their title update for this game.";
    }
  }

  const HubJoinTarget target =
      FindHubJoinTarget(title_id, update, hash, inviter_xuid);
  if (!target.ok) {
    return target.reason;
  }
  return StartHubJoin(inviter_xuid, title_id, target)
             ? std::string()
             : std::string("The game could not be started.");
}

bool TakePendingHubJoin(uint32_t title_id, uint64_t* out_inviter) {
  std::lock_guard<std::mutex> lock(hub_join_mutex);
  if (!hub_join_title || hub_join_title != title_id) {
    return false;
  }
  *out_inviter = hub_join_inviter;
  hub_join_title = 0;
  hub_join_inviter = 0;
  return true;
}

bool RemoveHubFriend(uint32_t user_index, uint64_t target_xuid) {
  auto* profile = kernel_state()->xam_state()->GetUserProfile(user_index);
  auto* xlive_api = kernel_state()->GetXboxLiveAPI();
  if (!profile || !target_xuid) {
    return false;
  }
  const uint64_t profile_xuid = profile->xuid();
  if (!kernel_state()->friends_manager()->RemoveFriend(profile_xuid,
                                                       target_xuid)) {
    return false;
  }
  if (xlive_api) {
    std::thread([xlive_api, profile_xuid]() {
      xlive_api->PublishFriendList(profile_xuid);
    }).detach();
  }
  return true;
}

std::vector<std::pair<uint64_t, std::string>> HubFriends(uint32_t user_index) {
  std::vector<std::pair<uint64_t, std::string>> result;
  auto* profile = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!profile) {
    return result;
  }
  const auto friends =
      kernel_state()->friends_manager()->GetFriends(profile->xuid());
  if (!friends) {
    return result;
  }
  for (const auto& peer : *friends) {
    // Not guaranteed to be NUL-terminated when the name fills the field.
    result.emplace_back(
        static_cast<uint64_t>(peer.xuid),
        std::string(peer.Gamertag,
                    strnlen(peer.Gamertag, sizeof(peer.Gamertag))));
  }
  return result;
}

std::vector<HubPlayer> HubFriendRequests(uint32_t user_index) {
  std::vector<HubPlayer> result;
  auto* profile = kernel_state()->xam_state()->GetUserProfile(user_index);
  auto* xlive_api = kernel_state()->GetXboxLiveAPI();
  if (!profile || !xlive_api) {
    return result;
  }
  const uint64_t online_xuid = profile->GetOnlineXUID();
  const uint64_t profile_xuid = profile->xuid();
  auto* friends = kernel_state()->friends_manager();
  bool added = false;
  for (const uint64_t approver : xlive_api->DrainFriendApprovals(online_xuid)) {
    added = friends->AddFriend(profile_xuid, approver) || added;
  }
  if (added) {
    std::thread([xlive_api, profile_xuid]() {
      xlive_api->PublishFriendList(profile_xuid);
    }).detach();
  }
  result = xlive_api->GetIncomingFriendRequests(online_xuid);
  std::erase_if(result, [xlive_api](const HubPlayer& request) {
    return xlive_api->IsFriendRequestDeferred(request.xuid);
  });
  return result;
}

bool RespondHubFriendRequest(uint32_t user_index, uint64_t from_xuid,
                             uint32_t answer, const std::string& gamertag) {
  auto* profile = kernel_state()->xam_state()->GetUserProfile(user_index);
  auto* xlive_api = kernel_state()->GetXboxLiveAPI();
  if (!profile || !xlive_api || !from_xuid) {
    return false;
  }
  const uint64_t online_xuid = profile->GetOnlineXUID();
  const uint64_t profile_xuid = profile->xuid();
  switch (answer) {
    case 0: {
      xlive_api->RespondToFriendRequest(online_xuid, from_xuid, true);
      auto* friends = kernel_state()->friends_manager();
      const bool added = friends->IsFriend(profile_xuid, from_xuid) ||
                         friends->AddFriend(profile_xuid, from_xuid);
      if (added) {
        NameHubFriend(profile_xuid, from_xuid, gamertag);
        std::thread([xlive_api, profile_xuid]() {
          xlive_api->PublishFriendList(profile_xuid);
        }).detach();
      }
      return added;
    }
    case 1:
      xlive_api->RespondToFriendRequest(online_xuid, from_xuid, false);
      return true;
    case 2:
      xlive_api->BlockPlayer(online_xuid, from_xuid);
      return true;
    case 3:
      xlive_api->DeferFriendRequest(from_xuid);
      return true;
    default:
      return false;
  }
}

bool BlockHubPlayer(uint32_t user_index, uint64_t target_xuid, bool block) {
  auto* profile = kernel_state()->xam_state()->GetUserProfile(user_index);
  auto* xlive_api = kernel_state()->GetXboxLiveAPI();
  if (!profile || !xlive_api || !target_xuid) {
    return false;
  }
  xlive_api->BlockPlayer(profile->GetOnlineXUID(), target_xuid, block);
  if (block && kernel_state()->friends_manager()->IsFriend(profile->xuid(),
                                                           target_xuid)) {
    RemoveHubFriend(user_index, target_xuid);
  }
  return true;
}

uint32_t RemoveAllHubFriends(uint32_t user_index) {
  auto* profile = kernel_state()->xam_state()->GetUserProfile(user_index);
  auto* xlive_api = kernel_state()->GetXboxLiveAPI();
  if (!profile) {
    return 0;
  }
  const uint64_t profile_xuid = profile->xuid();
  auto* friends = kernel_state()->friends_manager();
  const uint32_t count =
      static_cast<uint32_t>(friends->GetFriendsCount(profile_xuid));
  friends->ClearFriends(profile_xuid);
  if (xlive_api) {
    std::thread([xlive_api, profile_xuid]() {
      xlive_api->PublishFriendList(profile_xuid);
    }).detach();
  }
  return count;
}

bool PollHubKeyboard(uint32_t ticket, bool* out_cancelled,
                     std::string* out_text) {
  std::lock_guard<std::mutex> lock(hub_keyboard_mutex);
  auto it = hub_keyboards.find(ticket);
  if (it == hub_keyboards.end()) {
    // Unknown or already collected: report it as cancelled, so a poll loop
    // always ends.
    *out_cancelled = true;
    out_text->clear();
    return true;
  }
  if (!it->second.done) {
    return false;
  }
  *out_cancelled = it->second.cancelled;
  *out_text = it->second.text;
  hub_keyboards.erase(it);
  return true;
}

dword_result_t XamShowFriendsUI_entry(dword_t user_index) {
  if (user_index >= XUserMaxUserCount && user_index != XUserIndexAny) {
    return X_ERROR_FUNCTION_FAILED;
  }

  UserProfile* user = nullptr;

  if (user_index == XUserIndexAny) {
    if (kernel_state()
            ->xam_state()
            ->profile_manager()
            ->IsAnyProfileSignedIn()) {
      user =
          kernel_state()->xam_state()->GetUserProfile(static_cast<uint32_t>(0));
    }
  } else {
    user = kernel_state()->xam_state()->GetUserProfile(user_index);
  }

  if (!user) {
    return X_ERROR_FUNCTION_FAILED;
  }

  const Emulator* emulator = kernel_state()->emulator();
  xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();

  auto close = [](ui::FriendsUI* dialog) -> void {};

  return xeXamDispatchDialogAsync<ui::FriendsUI>(
      new ui::FriendsUI(imgui_drawer, user), close);
}
DECLARE_XAM_EXPORT1(XamShowFriendsUI, kUserProfiles, kImplemented);

// XamShowGameInviteUI(user_index, recipients, recipient_count, text, flags).
// On hardware this raises the Guide's invite blade; the recipients are already
// chosen by the title, so there is nothing to pick and we send straight away.
// The invite is queued on the hub and delivered to each recipient's client.
dword_result_t XamShowGameInviteUI_entry(dword_t user_index,
                                         lpqword_t recipients_ptr,
                                         dword_t recipient_count,
                                         lpu16string_t text_ptr,
                                         dword_t flags) {
  if (user_index >= XUserMaxUserCount) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const auto user = kernel_state()->xam_state()->GetUserProfile(user_index);

  if (!user || !user->IsLiveEnabled()) {
    return X_ERROR_NOT_LOGGED_ON;
  }

  const auto invite_session = user->FindValidInviteSession();

  if (!invite_session.has_value()) {
    new xe::ui::HostNotificationWindow(
        kernel_state()->emulator()->imgui_drawer(), "Invite",
        "You must be in a session to send an invite", user_index);

    return X_ERROR_FUNCTION_FAILED;
  }

  std::set<uint64_t> invitees;

  // A null recipient list means "invite the whole friends list" on hardware.
  if (!recipients_ptr || !recipient_count) {
    invitees = kernel_state()->friends_manager()->GetFriendsXUIDs(user->xuid());
  } else {
    // The list is an array of guest (big-endian) xuids; walk it directly
    // rather than through the single-value pointer shim.
    auto* recipients =
        kernel_state()->memory()->TranslateVirtual<xe::be<uint64_t>*>(
            recipients_ptr.guest_address());

    for (uint32_t i = 0; recipients && i < recipient_count; i++) {
      const uint64_t xuid = recipients[i];

      if (xuid) {
        invitees.insert(xuid);
      }
    }
  }

  if (invitees.empty()) {
    return X_ERROR_FUNCTION_FAILED;
  }

  const bool sent = kernel_state()->GetXboxLiveAPI()->InviteSend(
      user->GetOnlineXUID(), invitees, invite_session.value()->GetSessionID());

  new xe::ui::HostNotificationWindow(
      kernel_state()->emulator()->imgui_drawer(),
      sent ? "Invite Sent" : "Invite Failed",
      sent ? fmt::format("Invited {} player(s)", invitees.size())
           : "Could not reach the server",
      user_index);

  return sent ? X_ERROR_SUCCESS : X_ERROR_FUNCTION_FAILED;
}
DECLARE_XAM_EXPORT1(XamShowGameInviteUI, kUserProfiles, kImplemented);

// Messaging is not implemented. These exist so a title that calls them gets a
// clean "nothing happened" instead of an undefined-extern crash -- the message
// blade simply never opens.
dword_result_t XamShowMessageComposeUI_entry(dword_t user_index,
                                             lpqword_t recipients_ptr,
                                             dword_t recipient_count,
                                             lpu16string_t text_ptr,
                                             dword_t flags) {
  return X_ERROR_FUNCTION_FAILED;
}
DECLARE_XAM_EXPORT1(XamShowMessageComposeUI, kUserProfiles, kStub);

dword_result_t XamShowMessagesUI_entry(dword_t user_index) {
  return X_ERROR_FUNCTION_FAILED;
}
DECLARE_XAM_EXPORT1(XamShowMessagesUI, kUserProfiles, kStub);

dword_result_t XamShowMessagesUIEx_entry(dword_t user_index, dword_t flags,
                                         dword_t unk) {
  return X_ERROR_FUNCTION_FAILED;
}
DECLARE_XAM_EXPORT1(XamShowMessagesUIEx, kUserProfiles, kStub);

dword_result_t XamShowFriendRequestUI_entry(dword_t user_index,
                                            qword_t recipient_xuid) {
  return X_ERROR_FUNCTION_FAILED;
}
DECLARE_XAM_EXPORT1(XamShowFriendRequestUI, kUserProfiles, kStub);

dword_result_t XamShowCommunitySessionsUI_entry(dword_t user_index,
                                                dword_t social_sessions_flags) {
  if (user_index >= XUserMaxUserCount && user_index != XUserIndexAny) {
    return X_ERROR_FUNCTION_FAILED;
  }

  UserProfile* user = nullptr;

  if (user_index == XUserIndexAny) {
    if (kernel_state()
            ->xam_state()
            ->profile_manager()
            ->IsAnyProfileSignedIn()) {
      user =
          kernel_state()->xam_state()->GetUserProfile(static_cast<uint32_t>(0));
    }
  } else {
    user = kernel_state()->xam_state()->GetUserProfile(user_index);
  }

  if (!user) {
    return X_ERROR_FUNCTION_FAILED;
  }

  const Emulator* emulator = kernel_state()->emulator();
  xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();

  auto close = [](ui::ShowCommunitySessionsUI* dialog) -> void {};

  return xeXamDispatchDialogAsync<ui::ShowCommunitySessionsUI>(
      new ui::ShowCommunitySessionsUI(imgui_drawer, user), close);
}
DECLARE_XAM_EXPORT1(XamShowCommunitySessionsUI, kUserProfiles, kImplemented);

// UI
dword_result_t XamShowNuiTroubleshooterUI_entry(dword_t user_index,
                                                dword_t tracking_id,
                                                dword_t flags) {
  /* Notes:
     - calls XamPackageManagerGetExperienceMode(&var) with var = 1
     - If returns less than zero or (var & 1) == 0 then get error message:
       - if XamPackageManagerGetExperienceMode = 0 then call XamShowMessageBoxUI
         - if XamShowMessageBoxUI returns 0x3e5 then XamShowNuiTroubleshooterUI
     returns 0
       - else XamShowNuiTroubleshooterUI returns 0x65b and call another func
     - else:
       - call XamNuiHudSetEngagedTrackingID(tracking_id) and doesn't care aboot
     return and set var2 = 2
       - checks if (flag & 0x800000) == 0
         - if true call XamNuiGetDeviceStatus.
           - if XamNuiGetDeviceStatus != 0 set var2 = 3
       - else var2 = 4
       - XamAppRequestLoadEx(var2);
       - if return = 0 then XamShowNuiTroubleshooterUI returns 5
       - else set buffer[8] and call
     XMsgSystemProcessCall(0xfe,0x21028,buffer,0xc);
     - XamNuiNatalCameraUpdateComplete calls
     XamShowNuiTroubleshooterUI(0xff,0,0) if param = -0x7ff8fffe
  */

  if (cvars::headless) {
    return 0;
  }

  const Emulator* emulator = kernel_state()->emulator();
  xe::ui::Window* display_window = emulator->display_window();
  xe::ui::ImGuiDrawer* imgui_drawer = emulator->imgui_drawer();
  if (display_window && imgui_drawer) {
    xe::threading::Fence fence;
    if (display_window->app_context().CallInUIThreadSynchronous([&]() {
          xe::ui::ImGuiDialog::ShowMessageBox(
              imgui_drawer, "NUI Troubleshooter",
              "The game has indicated there is a problem with NUI (Kinect).")
              ->Then(&fence);
        })) {
      kernel_state()->xam_state()->is_xam_dialog_present_.store(true);
      fence.Wait();
      kernel_state()->xam_state()->is_xam_dialog_present_.store(false);
    }
  }

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamShowNuiTroubleshooterUI, kNone, kStub);

dword_result_t XamShowNuiHardwareRequiredUI_entry(unknown_t unk1) {
  if (unk1 != 0) {
    return X_ERROR_INVALID_PARAMETER;
  }

  return XamShowNuiTroubleshooterUI_entry(0xff, 0, 0x400000);
}
DECLARE_XAM_EXPORT1(XamShowNuiHardwareRequiredUI, kNone, kImplemented);

dword_result_t XamShowNuiGuideUI_entry(unknown_t tracking_id, unknown_t unk2) {
  auto result = kernel_state()->nui()->NuiHudCheck(tracking_id);
  if (result) {
    return result;
  }
  /* Notes:
   - calls xeXamNuiHudCheck, if success call XamAppRequestLoadEx(4) and if
   succeed call XMsgSystemProcessCall and some sub function that ensures correct
   h_result is returned
   - if XamAppRequestLoadEx(4) fails return X_ERROR_ACCESS_DENIED
  */

  return X_ERROR_ACCESS_DENIED;
}
DECLARE_XAM_EXPORT1(XamShowNuiGuideUI, kNone, kStub);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(UI);
