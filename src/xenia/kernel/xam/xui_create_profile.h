/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_XUI_CREATE_PROFILE_H_
#define XENIA_KERNEL_XAM_XUI_CREATE_PROFILE_H_

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "xenia/kernel/xam/xui_overlay.h"

namespace xe {
namespace kernel {
namespace xam {
namespace xui {

class CreateProfileScreen : public Screen {
 public:
  enum class Choice {
    kPending,
    kJoinLive,
    kCustomize,
    kDone,
    kBack,
  };

  explicit CreateProfileScreen(std::string gamertag);

  static bool IsInstalled();

  bool Prepare(AssetStore& assets) override;
  void Draw(class Draw& draw, const Element& root) override;

  void SetGamerPicture(std::vector<uint8_t> png);
  void MoveFocus(int step);
  void Activate();
  void Cancel();

  Choice choice() const { return choice_; }

 private:
  bool Paint(class Draw& draw, const Element& element, const Rect& rect);
  void DrawParagraphs(class Draw& draw, const std::string& text,
                      const Rect& rect, float pixels, uint32_t color);
  void DrawLegend(class Draw& draw);
  std::string SceneText(const Element& root, const std::string& id) const;

  std::string gamertag_;
  std::vector<uint8_t> picture_;
  Package* package_ = nullptr;
  Package* shared_ = nullptr;
  const Skin* skin_ = nullptr;
  Font* font_ = nullptr;
  std::map<uint32_t, FigurePath> figures_;
  std::map<uint32_t, FigurePath> skin_figures_;
  size_t focus_ = 0;
  Choice choice_ = Choice::kPending;
};

}  // namespace xui
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif
