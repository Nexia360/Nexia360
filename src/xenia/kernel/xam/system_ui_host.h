/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_SYSTEM_UI_HOST_H_
#define XENIA_KERNEL_XAM_SYSTEM_UI_HOST_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <string>
#include <string_view>

namespace xe {
namespace kernel {
namespace xam {

class SystemUiHost {
 public:
  static SystemUiHost& Get();

  bool RequestCreateProfile(uint32_t user_index, uint32_t type,
                            std::string email, std::function<void()> fallback);
  void Pump();

  bool OnHostThread() const;
  uint32_t user_index() const { return user_index_; }

  void RegisterApp(uint32_t module_id, uint32_t handler);
  void RequestClose(std::function<void()> after_close = nullptr);
  uint32_t ResolveImport(std::string_view library, uint16_t ordinal) const;

 private:
  enum class State {
    kIdle,
    kRequested,
    kRunning,
  };

  bool Start();
  void Stop();
  bool LoadModules();
  bool RegisterBaseScene();
  void LoadSkin();
  uint32_t FindRoot();
  uint32_t Dash(uint16_t ordinal) const;
  uint32_t Call(uint32_t address, std::initializer_list<uint64_t> args);
  uint32_t WriteString(std::u16string_view text);

  std::atomic<State> state_ = State::kIdle;
  std::mutex mutex_;
  std::function<void()> fallback_;
  std::function<void()> after_close_;
  std::string email_;
  uint32_t user_index_ = 0;
  uint32_t type_ = 0;
  bool close_requested_ = false;
  bool scene_registered_ = false;
  bool skin_loaded_ = false;

  uint32_t module_handle_ = 0;
  uint32_t app_handler_ = 0;
  uint32_t scratch_ = 0;
  uint32_t instance_pool_ = 0;
  uint32_t canvas_ = 0;
  uint32_t previous_focus_ = 0;
  uint32_t previous_focus_user_ = 0;
};

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif
