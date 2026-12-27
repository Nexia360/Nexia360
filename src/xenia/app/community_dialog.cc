/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/app/community_dialog.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <ctime>
#include <span>
#include <utility>

#include "xenia/app/emulator_window.h"
#include "xenia/base/platform.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/ui/imgui_guide_skin.h"
#include "xenia/ui/ui_focus_manager.h"

namespace xe {
namespace app {

namespace {

namespace skin = ui::guide_skin;

constexpr char kFocusName[] = "CommunityDialog";

constexpr size_t kVisibleRows = 11;
constexpr float kDesignWidth = 840.0f;
constexpr float kDesignHeight = 625.0f;
constexpr float kHeaderHeight = 40.0f;
constexpr float kTabHeight = 45.0f;
constexpr float kTabGap = 10.0f;
constexpr float kRowHeight = 42.0f;
constexpr float kLegendHeight = 50.0f;
constexpr float kTextSize = 23.0f;
constexpr float kLegendTextSize = 19.0f;

constexpr ImU32 kBar = IM_COL32(6, 6, 8, 255);
constexpr ImU32 kPanelTop = IM_COL32(236, 237, 240, 255);
constexpr ImU32 kPanelBottom = IM_COL32(206, 208, 212, 255);
constexpr ImU32 kTab = IM_COL32(62, 72, 86, 255);
constexpr ImU32 kTabEdge = IM_COL32(44, 52, 64, 255);
constexpr ImU32 kSelected = IM_COL32(0, 84, 0, 255);
constexpr ImU32 kDisabledText = IM_COL32(150, 153, 158, 255);
constexpr ImU32 kRowLine = IM_COL32(200, 202, 206, 255);
constexpr ImU32 kStatus = IM_COL32(96, 176, 24, 255);
constexpr ImU32 kWhite = IM_COL32(245, 246, 248, 255);

std::string ClockText() {
  const std::time_t now = std::time(nullptr);
  std::tm local = {};
#if XE_PLATFORM_WIN32
  localtime_s(&local, &now);
#else
  localtime_r(&now, &local);
#endif
  char text[16] = {};
  std::strftime(text, sizeof(text), "%I:%M %p", &local);
  return text[0] == '0' ? std::string(text + 1) : std::string(text);
}

float TextWidth(ImFont* font, float size, const std::string& text) {
  return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str()).x;
}

void DrawPerson(ImDrawList* draw_list, ImVec2 center, float unit, ImU32 color) {
  draw_list->AddCircleFilled(ImVec2(center.x, center.y - unit * 7.0f),
                             unit * 4.5f, color, 16);
  draw_list->AddRectFilled(ImVec2(center.x - unit * 6.0f, center.y - unit),
                           ImVec2(center.x + unit * 6.0f, center.y + unit * 11),
                           color, unit * 3.5f);
}

void DrawController(ImDrawList* draw_list, ImVec2 center, float unit,
                    ImU32 color) {
  draw_list->AddRectFilled(
      ImVec2(center.x - unit * 9.0f, center.y - unit * 7.0f),
      ImVec2(center.x + unit * 9.0f, center.y + unit * 3.0f), color,
      unit * 4.5f);
  draw_list->AddCircleFilled(
      ImVec2(center.x - unit * 7.0f, center.y + unit * 3.0f), unit * 4.5f,
      color, 14);
  draw_list->AddCircleFilled(
      ImVec2(center.x + unit * 7.0f, center.y + unit * 3.0f), unit * 4.5f,
      color, 14);
}

void DrawEnvelope(ImDrawList* draw_list, ImVec2 center, float unit, ImU32 color,
                  ImU32 fold) {
  const ImVec2 min(center.x - unit * 13.0f, center.y - unit * 9.0f);
  const ImVec2 max(center.x + unit * 13.0f, center.y + unit * 9.0f);
  draw_list->AddRectFilled(min, max, color);
  const ImVec2 middle(center.x, center.y + unit * 2.0f);
  draw_list->AddLine(min, middle, fold, unit * 2.0f);
  draw_list->AddLine(ImVec2(max.x, min.y), middle, fold, unit * 2.0f);
}

void DrawTabIcon(ImDrawList* draw_list, CommunityTab::Icon icon, ImVec2 center,
                 float unit, ImU32 color, ImU32 background) {
  switch (icon) {
    case CommunityTab::Icon::kParty:
      DrawPerson(draw_list, ImVec2(center.x - unit * 9.0f, center.y - unit * 3),
                 unit * 0.75f, color);
      DrawPerson(draw_list, ImVec2(center.x + unit * 9.0f, center.y - unit * 3),
                 unit * 0.75f, color);
      DrawPerson(draw_list, ImVec2(center.x, center.y + unit), unit * 1.15f,
                 background);
      DrawPerson(draw_list, ImVec2(center.x, center.y + unit), unit * 0.95f,
                 color);
      break;
    case CommunityTab::Icon::kFriends:
      DrawPerson(draw_list, ImVec2(center.x, center.y), unit, color);
      break;
    case CommunityTab::Icon::kMessages:
      DrawEnvelope(draw_list, center, unit, color, background);
      break;
    case CommunityTab::Icon::kGames:
      DrawController(draw_list, center, unit * 1.2f, color);
      break;
  }
}

}  // namespace

CommunityDialog::CommunityDialog(
    ui::ImGuiDrawer* imgui_drawer, EmulatorWindow* emulator_window,
    std::vector<std::unique_ptr<CommunityTab>> tabs)
    : ui::ImGuiDialog(imgui_drawer),
      emulator_window_(emulator_window),
      tabs_(std::move(tabs)) {
  auto* kernel_state = emulator_window_->emulator()->kernel_state();
  if (kernel_state && kernel_state->xam_state()) {
    if (auto* profile = kernel_state->xam_state()->GetUserProfile(
            static_cast<uint32_t>(0))) {
      const auto icon =
          profile->GetProfileIcon(kernel::xam::XTileType::kGamerTile);
      own_picture_.assign(icon.begin(), icon.end());
    }
  }
}

CommunityDialog::~CommunityDialog() {
  for (auto& [key, picture] : pictures_) {
    imgui_drawer()->ReleaseTextureDeferred(std::move(picture));
  }
  if (closed_callback_) {
    closed_callback_();
  }
}

ui::ImmediateTexture* CommunityDialog::Picture(
    uint64_t key, const std::vector<uint8_t>* picture) {
  if (!picture || picture->empty()) {
    return nullptr;
  }
  auto it = pictures_.find(key);
  if (it == pictures_.end()) {
    it = pictures_
             .emplace(key, imgui_drawer()->LoadImGuiIcon(
                               std::span<const uint8_t>(*picture)))
             .first;
  }
  return it->second.get();
}

void CommunityDialog::SelectTab(size_t index) {
  if (index >= tabs_.size() || index == tab_) {
    return;
  }
  tab_ = index;
  row_ = 0;
  first_row_ = 0;
  page_ = {};
}

void CommunityDialog::RefreshPage() {
  const int view = page_.view;
  const std::string key =
      row_ < page_.rows.size() ? page_.rows[row_].key : std::string();
  page_ = {};
  tabs_[tab_]->Refresh(page_);
  if (page_.view != view) {
    row_ = 0;
    first_row_ = 0;
  } else if (!key.empty()) {
    for (size_t i = 0; i < page_.rows.size(); ++i) {
      if (page_.rows[i].key == key) {
        row_ = i;
        break;
      }
    }
  }
  if (!page_.rows.empty()) {
    row_ = std::min(row_, page_.rows.size() - 1);
  }
}

void CommunityDialog::Finish(std::function<void()> action) {
  if (finished_) {
    return;
  }
  finished_ = true;
  imgui_drawer()->GetFocusManager()->UIDropFocus(kFocusName);
  Close();
  if (action) {
    emulator_window_->app_context().CallInUIThreadDeferred(std::move(action));
  }
}

void CommunityDialog::DrawPlayer(ImDrawList* draw_list, ImFont* font,
                                 float unit, const CommunityRow& row,
                                 ImVec2 row_min, ImVec2 row_max,
                                 ImU32 text_color) {
  const CommunityPlayer& player = *row.player;
  const float middle = (row_min.y + row_max.y) * 0.5f;
  const float text_size = kTextSize * unit;
  const float text_y = middle - text_size * 0.5f;
  const auto at = [&](float x) { return row_min.x + x * unit; };

  if (player.chat != CommunityPlayer::Chat::kNone) {
    draw_list->AddRectFilled(ImVec2(at(9.0f), middle - unit * 4.0f),
                             ImVec2(at(14.0f), middle + unit * 4.0f),
                             text_color);
    draw_list->AddTriangleFilled(
        ImVec2(at(10.0f), middle), ImVec2(at(19.0f), middle - unit * 9.0f),
        ImVec2(at(19.0f), middle + unit * 9.0f), text_color);
  }
  if (player.chat == CommunityPlayer::Chat::kTalking) {
    for (const float radius : {5.0f, 9.5f}) {
      draw_list->PathArcTo(ImVec2(at(19.0f), middle), radius * unit, -0.85f,
                           0.85f, 10);
      draw_list->PathStroke(text_color, 0, unit * 2.0f);
    }
  } else if (player.chat == CommunityPlayer::Chat::kMuted) {
    draw_list->AddLine(ImVec2(at(8.0f), middle + unit * 10.0f),
                       ImVec2(at(28.0f), middle - unit * 10.0f), skin::kButtonB,
                       unit * 3.0f);
  }

  const ImVec2 picture_min(at(42.0f), middle - unit * 18.0f);
  const ImVec2 picture_max(at(78.0f), middle + unit * 18.0f);
  if (ui::ImmediateTexture* picture =
          Picture(player.xuid, player.picture.get())) {
    draw_list->AddImage(reinterpret_cast<ImTextureID>(picture), picture_min,
                        picture_max);
  } else {
    draw_list->AddRectFilled(picture_min, picture_max, kTab);
  }

  draw_list->PushClipRect(ImVec2(at(90.0f), row_min.y),
                          ImVec2(at(396.0f), row_max.y), true);
  draw_list->AddText(font, text_size, ImVec2(at(91.0f), text_y), text_color,
                     row.label.c_str());
  draw_list->PopClipRect();

  const ImU32 status_color = text_color == kWhite ? kWhite : kStatus;
  if (player.status == CommunityPlayer::Status::kPlayer) {
    DrawController(draw_list, ImVec2(at(414.0f), middle), unit, status_color);
  } else if (player.status == CommunityPlayer::Status::kFriend) {
    DrawPerson(draw_list, ImVec2(at(414.0f), middle), unit, status_color);
  }

  draw_list->PushClipRect(
      ImVec2(at(490.0f), row_min.y),
      ImVec2(player.owner ? at(770.0f) : row_max.x - unit * 8.0f, row_max.y),
      true);
  draw_list->AddText(font, text_size, ImVec2(at(494.0f), text_y), text_color,
                     player.detail.c_str());
  draw_list->PopClipRect();

  if (player.owner) {
    const ImVec2 center(at(795.0f), middle);
    ImVec2 points[10];
    for (int i = 0; i < 10; ++i) {
      const float radius = (i % 2 ? 4.5f : 10.5f) * unit;
      const float angle = -1.5707963f + static_cast<float>(i) * 0.62831853f;
      points[i] = ImVec2(center.x + std::cos(angle) * radius,
                         center.y + std::sin(angle) * radius);
    }
    for (int i = 0; i < 10; ++i) {
      draw_list->AddTriangleFilled(center, points[i], points[(i + 1) % 10],
                                   skin::kButtonY);
    }
  }
}

void CommunityDialog::OnDraw(ImGuiIO& io) {
  auto* focus_manager = imgui_drawer()->GetFocusManager();
  if (!opened_) {
    focus_manager->UISetFocus(kFocusName);
    opened_ = true;
  }
  if (tabs_.empty()) {
    Finish(nullptr);
    return;
  }
  RefreshPage();
  const ui::UIInput& input = focus_manager->XamInputFocus(kFocusName);

  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
  ImGui::SetNextWindowSize(io.DisplaySize);
  ImGui::Begin("##nexia_community", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                   ImGuiWindowFlags_NoBackground |
                   ImGuiWindowFlags_NoScrollWithMouse);
  ImDrawList* draw_list = ImGui::GetWindowDrawList();
  ImFont* font = imgui_drawer()->GetTitleFont();

  const float unit = std::min(io.DisplaySize.y * 0.86f / kDesignHeight,
                              io.DisplaySize.x * 0.96f / kDesignWidth);
  const float width = kDesignWidth * unit;
  const float height = kDesignHeight * unit;
  const ImVec2 origin((io.DisplaySize.x - width) * 0.5f,
                      (io.DisplaySize.y - height) * 0.5f);
  const float left = origin.x;
  const float right = origin.x + width;
  const float tabs_top = origin.y + kHeaderHeight * unit;
  const float body_top = tabs_top + kTabHeight * unit;
  const float rows_top = body_top + kTabGap * unit;
  const float body_bottom = origin.y + (kDesignHeight - kLegendHeight) * unit;
  const float bottom = origin.y + height;
  const float text_size = kTextSize * unit;

  draw_list->AddRectFilled(ImVec2(0.0f, 0.0f), io.DisplaySize, skin::kShade);
  draw_list->AddRectFilled(origin, ImVec2(right, tabs_top), kBar);
  draw_list->AddRectFilledMultiColor(ImVec2(left, body_top),
                                     ImVec2(right, body_bottom), kPanelTop,
                                     kPanelTop, kPanelBottom, kPanelBottom);
  draw_list->AddRectFilled(ImVec2(left, body_bottom), ImVec2(right, bottom),
                           kBar);

  const float header_text_y =
      origin.y + (kHeaderHeight * unit - text_size) * 0.5f;
  draw_list->AddText(font, text_size,
                     ImVec2(left + 19.0f * unit, header_text_y), kWhite,
                     "Community");
  const std::string clock = ClockText();
  draw_list->AddText(
      font, text_size,
      ImVec2(right - 12.0f * unit - TextWidth(font, text_size, clock),
             header_text_y),
      kWhite, clock.c_str());
  if (ui::ImmediateTexture* picture = Picture(0, &own_picture_)) {
    const float size = 44.0f * unit;
    const ImVec2 picture_min(left + (width - size) * 0.5f,
                             tabs_top - size - 2.0f * unit);
    draw_list->AddImage(reinterpret_cast<ImTextureID>(picture), picture_min,
                        ImVec2(picture_min.x + size, picture_min.y + size));
  }

  const float open_width = tabs_.size() > 1 ? width * 0.44f : width;
  const float other_width =
      tabs_.size() > 1
          ? (width - open_width) / static_cast<float>(tabs_.size() - 1)
          : 0.0f;
  float x = left;
  size_t clicked_tab = tab_;
  for (size_t i = 0; i < tabs_.size(); ++i) {
    const bool open = i == tab_;
    const float tab_width = open ? open_width : other_width;
    const ImVec2 tab_min(x, tabs_top);
    const ImVec2 tab_max(x + tab_width, body_top);
    const ImU32 background = open ? kPanelTop : kTab;
    const ImU32 color = open ? skin::kText : kWhite;
    draw_list->AddRectFilled(tab_min, tab_max, background);
    if (!open) {
      draw_list->AddLine(ImVec2(tab_max.x - 1.0f, tab_min.y),
                         ImVec2(tab_max.x - 1.0f, tab_max.y), kTabEdge,
                         2.0f * unit);
    }
    const std::string text = open ? tabs_[i]->title() : tabs_[i]->count();
    const float middle = (tab_min.y + tab_max.y) * 0.5f;
    float icon_x = tab_min.x + 32.0f * unit;
    if (!open) {
      icon_x =
          tab_min.x +
          (tab_width - 32.0f * unit - TextWidth(font, text_size, text)) * 0.5f +
          8.0f * unit;
    }
    DrawTabIcon(draw_list, tabs_[i]->icon(), ImVec2(icon_x, middle), unit,
                color, background);
    draw_list->AddText(font, text_size,
                       ImVec2(icon_x + (open ? 34.0f : 22.0f) * unit,
                              middle - text_size * 0.5f),
                       color, text.c_str());
    ImGui::SetCursorScreenPos(tab_min);
    ImGui::PushID(static_cast<int>(i));
    if (ImGui::InvisibleButton("##tab",
                               ImVec2(tab_width, tab_max.y - tab_min.y))) {
      clicked_tab = i;
    }
    ImGui::PopID();
    x += tab_width;
  }

  if (row_ < first_row_) {
    first_row_ = row_;
  } else if (row_ >= first_row_ + kVisibleRows) {
    first_row_ = row_ - (kVisibleRows - 1);
  }
  bool picked = false;
  const float row_height = kRowHeight * unit;
  for (size_t i = 0; i < kVisibleRows; ++i) {
    const size_t index = first_row_ + i;
    if (index >= page_.rows.size()) {
      break;
    }
    const CommunityRow& row = page_.rows[index];
    const float top = rows_top + row_height * static_cast<float>(i);
    const ImVec2 row_min(left, top);
    const ImVec2 row_max(right, top + row_height);
    const bool selected = index == row_;
    if (selected) {
      draw_list->AddRectFilled(row_min, row_max, kSelected);
    }
    draw_list->AddLine(ImVec2(left, row_max.y), ImVec2(right, row_max.y),
                       kRowLine, std::max(1.0f, unit));
    const ImU32 color = !row.enabled ? kDisabledText
                        : selected   ? kWhite
                                     : skin::kText;
    const float text_y = top + (row_height - text_size) * 0.5f;
    if (row.player) {
      DrawPlayer(draw_list, font, unit, row, row_min, row_max, color);
    } else {
      draw_list->AddText(font, text_size, ImVec2(left + 19.0f * unit, text_y),
                         color, row.label.c_str());
    }
    if (!row.value.empty()) {
      draw_list->AddText(
          font, text_size,
          ImVec2(right - 19.0f * unit - TextWidth(font, text_size, row.value),
                 text_y),
          color, row.value.c_str());
    }
    ImGui::SetCursorScreenPos(row_min);
    ImGui::PushID(static_cast<int>(1000 + index));
    if (ImGui::InvisibleButton("##row", ImVec2(width, row_height))) {
      row_ = index;
      picked = true;
    }
    if (ImGui::IsItemHovered() &&
        (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f)) {
      row_ = index;
    }
    ImGui::PopID();
  }

  struct LegendEntry {
    ImU32 color;
    const char* letter;
    std::string label;
  };
  std::vector<LegendEntry> legend = {{skin::kButtonA, "A", "Select"},
                                     {skin::kButtonB, "B", "Back"}};
  if (page_.x_button.action) {
    legend.push_back({skin::kButtonX, "X", page_.x_button.label});
  }
  if (page_.y_button.action) {
    legend.push_back({skin::kButtonY, "Y", page_.y_button.label});
  }
  const float legend_size = kLegendTextSize * unit;
  const float legend_middle = (body_bottom + bottom) * 0.5f;
  float legend_x = left + 34.0f * unit;
  char legend_pressed = 0;
  for (const LegendEntry& entry : legend) {
    draw_list->AddCircleFilled(ImVec2(legend_x, legend_middle), 11.0f * unit,
                               entry.color, 24);
    const float letter_width = TextWidth(font, legend_size, entry.letter);
    draw_list->AddText(font, legend_size,
                       ImVec2(legend_x - letter_width * 0.5f,
                              legend_middle - legend_size * 0.5f),
                       kWhite, entry.letter);
    const float label_width = TextWidth(font, legend_size, entry.label);
    draw_list->AddText(
        font, legend_size,
        ImVec2(legend_x + 20.0f * unit, legend_middle - legend_size * 0.5f),
        kWhite, entry.label.c_str());
    const float entry_width = label_width + 31.0f * unit;
    ImGui::SetCursorScreenPos(
        ImVec2(legend_x - 11.0f * unit, legend_middle - 14.0f * unit));
    ImGui::PushID(entry.letter);
    if (ImGui::InvisibleButton("##legend", ImVec2(entry_width, 28.0f * unit))) {
      legend_pressed = entry.letter[0];
    }
    ImGui::PopID();
    legend_x += entry_width + 27.0f * unit;
  }
  if (!page_.message.empty()) {
    draw_list->AddText(
        font, legend_size,
        ImVec2(
            left + (width - TextWidth(font, legend_size, page_.message)) * 0.5f,
            bottom + 6.0f * unit),
        kWhite, page_.message.c_str());
  }

  const bool clicked_outside =
      ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
      !ImGui::IsAnyItemHovered() &&
      !ImGui::IsMouseHoveringRect(origin, ImVec2(right, bottom));

  ImGui::End();

  const size_t row_count = page_.rows.size();
  if (row_count && (input.NavUp() || ImGui::IsKeyPressed(ImGuiKey_UpArrow))) {
    row_ = row_ == 0 ? row_count - 1 : row_ - 1;
  }
  if (row_count &&
      (input.NavDown() || ImGui::IsKeyPressed(ImGuiKey_DownArrow))) {
    row_ = (row_ + 1) % row_count;
  }
  if (clicked_tab != tab_) {
    SelectTab(clicked_tab);
    return;
  }
  if (input.NavLeft() || input.lb_pressed ||
      ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
    if (tab_ > 0) {
      SelectTab(tab_ - 1);
    }
    return;
  }
  if (input.NavRight() || input.rb_pressed ||
      ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
    SelectTab(tab_ + 1);
    return;
  }

  const bool activate = picked || input.Activated() || legend_pressed == 'A' ||
                        ImGui::IsKeyPressed(ImGuiKey_Enter) ||
                        ImGui::IsKeyPressed(ImGuiKey_KeypadEnter);
  if (activate && row_ < row_count) {
    const CommunityRow row = page_.rows[row_];
    if (!row.enabled || !row.action) {
      return;
    }
    if (row.closes) {
      Finish(row.action);
    } else {
      row.action();
    }
    return;
  }
  if (page_.x_button.action && (input.x_released || legend_pressed == 'X')) {
    page_.x_button.action();
    return;
  }
  if (page_.y_button.action && (input.y_released || legend_pressed == 'Y')) {
    page_.y_button.action();
    return;
  }
  if (input.ShouldClose() || legend_pressed == 'B' ||
      ImGui::IsKeyPressed(ImGuiKey_Escape)) {
    if (page_.back) {
      page_.back();
    } else {
      Finish(nullptr);
    }
    return;
  }
  if (clicked_outside) {
    Finish(nullptr);
  }
}

}  // namespace app
}  // namespace xe
