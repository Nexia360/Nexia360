/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_XAM_UI_H_
#define XENIA_KERNEL_XAM_XAM_UI_H_

#include "xenia/kernel/json/session_object_json.h"
#include "xenia/kernel/upnp.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/ui/netplay_manager_util.h"
#include "xenia/kernel/xnet.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"

namespace xe {
namespace kernel {
namespace xam {

class XamDialog : public xe::ui::ImGuiDialog {
 public:
  void set_close_callback(std::function<void()> close_callback) {
    close_callback_ = close_callback;
  }

 protected:
  XamDialog(xe::ui::ImGuiDrawer* imgui_drawer)
      : xe::ui::ImGuiDialog(imgui_drawer) {}

  virtual ~XamDialog() {};

  void OnClose() override {
    if (close_callback_) {
      close_callback_();
    }
  }

 private:
  std::function<void()> close_callback_ = nullptr;
};

class MessageBoxDialog : public XamDialog {
 public:
  MessageBoxDialog(xe::ui::ImGuiDrawer* imgui_drawer, std::string& title,
                   std::string& description, std::vector<std::string> buttons,
                   uint32_t default_button)
      : XamDialog(imgui_drawer),
        title_(title),
        description_(description),
        buttons_(std::move(buttons)),
        default_button_(default_button),
        chosen_button_(default_button) {
    if (!title_.size()) {
      title_ = "Message Box";
    }
  }

  uint32_t chosen_button() const { return chosen_button_; }
  void set_cancel_button(uint32_t button) { cancel_button_ = button; }

  void OnDraw(ImGuiIO& io) override;
  virtual ~MessageBoxDialog() {}

 private:
  bool has_opened_ = false;
  bool pending_close_ = false;
  std::string title_;
  std::string description_;
  std::vector<std::string> buttons_;
  uint32_t default_button_ = 0;
  uint32_t chosen_button_ = 0;
  uint32_t cancel_button_ = 0;
};

class KeyboardInputDialog : public XamDialog {
 public:
  KeyboardInputDialog(xe::ui::ImGuiDrawer* imgui_drawer, std::string& title,
                      std::string& description, std::string& default_text,
                      size_t max_length)
      : XamDialog(imgui_drawer),
        title_(title),
        description_(description),
        default_text_(default_text),
        max_length_(max_length),
        text_buffer_() {
    if (!title_.size()) {
      if (!description_.size()) {
        title_ = "Keyboard Input";
      } else {
        title_ = description_;
        description_ = "";
      }
    }
    text_ = default_text;
    text_buffer_.resize(max_length);
    xe::string_util::copy_truncating(text_buffer_.data(), default_text_,
                                     text_buffer_.size());
  }
  virtual ~KeyboardInputDialog() {}

  const std::string& text() const { return text_; }
  bool cancelled() const { return cancelled_; }

  void OnDraw(ImGuiIO& io) override;

 private:
  bool has_opened_ = false;
  bool pending_close_ = false;
  std::string title_;
  std::string description_;
  std::string default_text_;
  size_t max_length_ = 0;
  std::vector<char> text_buffer_;
  std::string text_ = "";
  bool cancelled_ = true;
};

bool xeDrawProfileContent(xe::ui::ImGuiDrawer* imgui_drawer,
                          const uint64_t xuid, const uint8_t user_index,
                          const X_XAMACCOUNTINFO* account,
                          const xe::ui::ImmediateTexture* profile_icon,
                          std::function<bool()> context_menu,
                          std::function<void()> on_profile_change,
                          uint64_t* selected_xuid);

// Asks the hub to add someone, and reports back what happened. Returns true
// only when the friendship was made now; a request held for approval returns
// false and tells the player it is waiting.
bool xeRequestFriend(xe::ui::ImGuiDrawer* imgui_drawer, UserProfile* profile,
                     uint64_t target_xuid, const std::string& description);

namespace ui {
struct FriendsUIArgs;

// Draws the child dialogs of the friends popup. Defined in friends_ui.cc, in
// this namespace, and called from INSIDE the friends popup so ImGui nests them
// one level deeper.
void xeDrawFriendsChildren(xe::ui::ImGuiDrawer* imgui_drawer,
                           UserProfile* profile,
                           FriendsUIArgs& friends_ui_args);
}  // namespace ui

// Takes the whole args rather than just content_args, because the child
// dialogs have to be drawn inside the popup this opens.
bool xeDrawFriendsContent(
    xe::ui::ImGuiDrawer* imgui_drawer, UserProfile* profile,
    ui::FriendsUIArgs& args, std::vector<X_ONLINE_FRIEND>& presences,
    std::map<uint64_t, std::shared_ptr<xe::ui::ImmediateTexture>>&
        immediate_gamerpics);

bool xeDrawFriendContent(xe::ui::ImGuiDrawer* imgui_drawer,
                         UserProfile* profile,
                         std::shared_ptr<xe::ui::ImmediateTexture> icon_texture,
                         const X_ONLINE_FRIEND& presence,
                         uint64_t* selected_xuid_, uint64_t* removed_xuid_);

bool xeDrawAddFriend(xe::ui::ImGuiDrawer* imgui_drawer, UserProfile* profile,
                     ui::AddFriendArgs& args);

bool xeDrawSessionsContent(
    xe::ui::ImGuiDrawer* imgui_drawer, UserProfile* profile,
    ui::SessionsContentArgs& sessions_args,
    std::vector<std::unique_ptr<SessionObjectJSON>>* sessions);

bool xeDrawSessionContent(xe::ui::ImGuiDrawer* imgui_drawer,
                          UserProfile* profile,
                          std::unique_ptr<SessionObjectJSON>& session);

bool xeDrawMyDeletedProfiles(xe::ui::ImGuiDrawer* imgui_drawer,
                             ui::MyDeletedProfilesArgs& args,
                             std::map<uint64_t, std::string>* deleted_profiles);

void xeDrawUPnPAndPorts(xe::ui::ImGuiDrawer* imgui_drawer,
                        ui::UPnPAndPortsArgs& args, UPnP* upnp);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif
