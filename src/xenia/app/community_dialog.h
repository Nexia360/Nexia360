/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_APP_COMMUNITY_DIALOG_H_
#define XENIA_APP_COMMUNITY_DIALOG_H_

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "third_party/imgui/imgui.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/immediate_drawer.h"

namespace xe {
namespace app {

class EmulatorWindow;

struct CommunityPlayer {
  enum class Chat { kNone, kQuiet, kTalking, kMuted };
  enum class Status { kNone, kPlayer, kFriend };

  uint64_t xuid = 0;
  std::shared_ptr<const std::vector<uint8_t>> picture;
  std::string detail;
  Chat chat = Chat::kNone;
  Status status = Status::kNone;
  bool owner = false;
};

struct CommunityRow {
  std::string key;
  std::string label;
  std::function<void()> action;
  std::string value;
  bool enabled = true;
  bool closes = false;
  std::optional<CommunityPlayer> player;
};

struct CommunityButton {
  std::string label;
  std::function<void()> action;
};

struct CommunityPage {
  std::vector<CommunityRow> rows;
  std::string message;
  int view = 0;
  std::function<void()> back;
  CommunityButton x_button;
  CommunityButton y_button;
};

class CommunityTab {
 public:
  enum class Icon { kParty, kFriends, kMessages, kGames };

  virtual ~CommunityTab() = default;
  virtual Icon icon() const = 0;
  virtual std::string title() = 0;
  virtual std::string count() = 0;
  virtual void Refresh(CommunityPage& page) = 0;
};

class CommunityDialog final : public ui::ImGuiDialog {
 public:
  CommunityDialog(ui::ImGuiDrawer* imgui_drawer,
                  EmulatorWindow* emulator_window,
                  std::vector<std::unique_ptr<CommunityTab>> tabs);
  ~CommunityDialog() override;

  void Dismiss() { Finish(nullptr); }

  void set_closed_callback(std::function<void()> callback) {
    closed_callback_ = std::move(callback);
  }

 protected:
  void OnDraw(ImGuiIO& io) override;

 private:
  void Finish(std::function<void()> action);
  void SelectTab(size_t index);
  void RefreshPage();
  ui::ImmediateTexture* Picture(uint64_t key,
                                const std::vector<uint8_t>* picture);
  void DrawPlayer(ImDrawList* draw_list, ImFont* font, float unit,
                  const CommunityRow& row, ImVec2 row_min, ImVec2 row_max,
                  ImU32 text_color);

  EmulatorWindow* emulator_window_;
  std::vector<std::unique_ptr<CommunityTab>> tabs_;
  CommunityPage page_;
  size_t tab_ = 0;
  size_t row_ = 0;
  size_t first_row_ = 0;
  bool opened_ = false;
  bool finished_ = false;
  std::vector<uint8_t> own_picture_;
  std::map<uint64_t, std::unique_ptr<ui::ImmediateTexture>> pictures_;
  std::function<void()> closed_callback_;
};

}  // namespace app
}  // namespace xe

#endif  // XENIA_APP_COMMUNITY_DIALOG_H_
