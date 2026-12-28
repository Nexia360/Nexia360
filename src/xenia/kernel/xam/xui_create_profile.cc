/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/xui_create_profile.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include "xenia/kernel/xam/xui_scene_draw.h"

namespace xe {
namespace kernel {
namespace xam {
namespace xui {

namespace {

constexpr const char* kPackageName = "cp";
constexpr const char* kSceneName = "Congratulations.xur";
constexpr const char* kPictureKey = "createprofile:picture";
constexpr const char* kDefaultPicture = "ico_64x_Gamertiles.png";

constexpr uint32_t kDim = 0xA0000000;
constexpr uint32_t kPanel = 0xFFEBEBEB;
constexpr uint32_t kFocus = 0xFF00B97C;
constexpr uint32_t kDark = 0xFF46423E;
constexpr uint32_t kLight = 0xFFF4F4F4;
constexpr uint32_t kRule = 0xFFC8C8C8;
constexpr uint32_t kUntinted = 0xFFFFFFFF;

constexpr float kBody = 14.0f;
constexpr float kHeading = 18.0f;

struct Button {
  const char* id;
  const char* details;
  CreateProfileScreen::Choice choice;
};

constexpr Button kButtons[] = {
    {"getLiveButton", "getLiveMetaPanel",
     CreateProfileScreen::Choice::kJoinLive},
    {"editProfileButton", "editProfileMetaPanel",
     CreateProfileScreen::Choice::kCustomize},
    {"doneButton", "doneMetaPanel", CreateProfileScreen::Choice::kDone},
};

const Element* FindElement(const Element& element, const std::string& id) {
  if (element.id == id) {
    return &element;
  }
  for (const Element& child : element.children) {
    if (const Element* found = FindElement(child, id)) {
      return found;
    }
  }
  return nullptr;
}

std::string Trimmed(std::string text) {
  const size_t end = text.find_last_not_of(" \r\n\t");
  text.resize(end == std::string::npos ? 0 : end + 1);
  return text;
}

}  // namespace

CreateProfileScreen::CreateProfileScreen(std::string gamertag)
    : gamertag_(std::move(gamertag)) {}

bool CreateProfileScreen::IsInstalled() {
  Overlay* overlay = SharedOverlay();
  if (!overlay || !overlay->ready()) {
    return false;
  }
  Package* package = overlay->assets().GetPackage(kPackageName);
  return package && package->Find(kSceneName);
}

bool CreateProfileScreen::Prepare(AssetStore& assets) {
  package_ = assets.GetPackage(kPackageName);
  Scene* scene = package_ ? package_->Open(kSceneName) : nullptr;
  if (!scene) {
    return false;
  }
  shared_ = assets.GetPackage("sharedres");
  skin_ = assets.skin();
  font_ = assets.font();
  if (const Scene::Section* custom = scene->FindSection("CUST")) {
    ParseFigurePaths(custom->data, custom->size, &figures_);
  }
  if (skin_ && skin_->loaded()) {
    if (const Scene::Section* custom = skin_->scene().FindSection("CUST")) {
      ParseFigurePaths(custom->data, custom->size, &skin_figures_);
    }
  }
  root_ = Layout(skin_).BuildFitted(scene->root());
  return FindElement(root_, kButtons[0].id) != nullptr;
}

void CreateProfileScreen::SetGamerPicture(std::vector<uint8_t> png) {
  picture_ = std::move(png);
}

void CreateProfileScreen::MoveFocus(int step) {
  const int last = static_cast<int>(std::size(kButtons)) - 1;
  focus_ =
      static_cast<size_t>(std::clamp(static_cast<int>(focus_) + step, 0, last));
}

void CreateProfileScreen::Activate() {
  choice_ = kButtons[focus_].choice;
  closed_ = true;
}

void CreateProfileScreen::Cancel() {
  choice_ = Choice::kBack;
  closed_ = true;
}

std::string CreateProfileScreen::SceneText(const Element& root,
                                           const std::string& id) const {
  const Element* element = FindElement(root, id);
  return element && element->source
             ? Trimmed(StringProperty(*element->source, "Text"))
             : std::string();
}

void CreateProfileScreen::DrawParagraphs(class Draw& draw,
                                         const std::string& text,
                                         const Rect& rect, float pixels,
                                         uint32_t color) {
  Rect line = rect;
  line.height = pixels * 1.3f;
  std::u32string pending;
  const auto flush = [&]() {
    draw.DrawTextIn(pending, line, pixels, color, TextAlign::kLeft);
    line.y += line.height;
    pending.clear();
  };

  std::u32string word;
  const auto place = [&]() {
    if (word.empty()) {
      return;
    }
    const std::u32string joined =
        pending.empty() ? word : pending + U" " + word;
    if (!pending.empty() && draw.MeasureText(joined, pixels) > rect.width) {
      flush();
      pending = word;
    } else {
      pending = joined;
    }
    word.clear();
  };

  for (const char32_t character : ToU32(text)) {
    if (character == U'\r') {
      continue;
    }
    if (character == U'\n') {
      place();
      flush();
    } else if (character == U' ') {
      place();
    } else {
      word.push_back(character);
    }
  }
  place();
  flush();
}

bool CreateProfileScreen::Paint(class Draw& draw, const Element& element,
                                const Rect& rect) {
  if (!element.source || element.id.empty()) {
    return false;
  }

  for (size_t i = 0; i < std::size(kButtons); ++i) {
    if (element.id != kButtons[i].id) {
      continue;
    }
    const bool focused = i == focus_;
    draw.FillRect(rect, focused ? kFocus : kPanel);
    draw.FillRect({rect.x, rect.y + rect.height - 1.0f, rect.width, 1.0f},
                  kRule);
    Rect text = rect;
    text.x += 18.0f;
    text.width -= 18.0f;
    draw.DrawTextIn(ToU32(StringProperty(*element.source, "Text")), text, 16.0f,
                    focused ? kLight : kDark, TextAlign::kLeft);
    return true;
  }

  if (element.id == "gamerTileImage") {
    const uint8_t* data = picture_.data();
    size_t size = picture_.size();
    const char* key = kPictureKey;
    if (picture_.empty()) {
      const PackageEntry* art =
          shared_ ? shared_->Find(kDefaultPicture) : nullptr;
      if (!art) {
        return true;
      }
      data = art->data;
      size = art->size;
      key = kDefaultPicture;
    }
    if (xe::ui::ImmediateTexture* texture =
            draw.ImageTexture(key, data, size, nullptr, nullptr)) {
      draw.DrawImage(texture, rect, kUntinted);
    }
    return true;
  }

  if (element.class_name != "XuiLabel" && element.class_name != "XuiText") {
    return element.id == "Back_Functionality";
  }
  if (element.id == "graphic_metapane") {
    return false;
  }
  if (element.id == "getLiveMetaPanel") {
    return true;
  }
  if (element.id == "gamerTagText") {
    draw.DrawTextIn(ToU32(gamertag_), rect, kBody, kLight, TextAlign::kLeft);
    return true;
  }
  if (element.id == "GSTextnumber" || element.id == "titlesPlayednumber" ||
      element.id == "achievementsnumber") {
    draw.DrawTextIn(U"0", rect, kBody, kLight, TextAlign::kRight);
    return true;
  }

  const std::string text = Trimmed(StringProperty(*element.source, "Text"));
  if (element.id == "GamerscoreIcon") {
    const std::u32string icon = ToU32(text);
    if (icon.empty() || !font_ || !font_->GlyphIndex(icon[0])) {
      return true;
    }
  }
  if (element.id == "txt_message") {
    DrawParagraphs(draw, text, rect, kBody, kDark);
  } else if (element.id == "labelHeading") {
    draw.DrawTextIn(ToU32(text), rect, kHeading, kLight, TextAlign::kLeft);
  } else {
    draw.DrawTextIn(
        ToU32(text), rect, kBody, kLight,
        element.id == "GamerscoreIcon" ? TextAlign::kCenter : TextAlign::kLeft);
  }
  return true;
}

void CreateProfileScreen::Draw(class Draw& draw, const Element& root) {
  draw.FillRect({0.0f, 0.0f, kDesignWidth, kDesignHeight}, kDim);

  const Element* list = FindElement(root, "doneButton");
  const Element* pane = FindElement(root, "graphic_metapane");
  if (list && pane) {
    draw.FillRect(
        {list->rect.x, pane->rect.y, list->rect.width, pane->rect.height},
        kPanel);
  }

  SceneDrawer drawer(&draw, package_, skin_);
  drawer.AddFallbackPackage(shared_);
  drawer.SetFigures(&figures_);
  drawer.SetSkinFigures(&skin_figures_);
  drawer.SetPainter([this, &draw](const Element& element, const Rect& rect) {
    return Paint(draw, element, rect);
  });
  drawer.Draw(root);

  if (const Element* details = FindElement(root, "getLiveMetaPanel")) {
    DrawParagraphs(draw, SceneText(root, kButtons[focus_].details),
                   details->rect, kBody, kLight);
  }
  DrawLegend(draw);
}

void CreateProfileScreen::DrawLegend(class Draw& draw) {
  float pen = 156.0f;
  const auto entry = [&](const char* image, const char* letter,
                         const char* caption) {
    const PackageEntry* art = shared_ ? shared_->Find(image) : nullptr;
    const Rect icon = {pen, 418.0f, 20.0f, 20.0f};
    if (xe::ui::ImmediateTexture* texture =
            art ? draw.ImageTexture(image, art->data, art->size, nullptr,
                                    nullptr)
                : nullptr) {
      draw.DrawImage(texture, icon, kUntinted);
    }
    draw.DrawTextIn(ToU32(letter), icon, 13.0f, kLight, TextAlign::kCenter);
    const std::u32string text = ToU32(caption);
    const float width = draw.MeasureText(text, kBody);
    draw.DrawTextIn(text, {pen + 26.0f, icon.y, width, icon.height}, kBody,
                    kLight, TextAlign::kLeft);
    pen += width + 48.0f;
  };
  entry("A-Button.png", "A", "Select");
  entry("B-Button.png", "B", "Back");
}

}  // namespace xui
}  // namespace xam
}  // namespace kernel
}  // namespace xe
