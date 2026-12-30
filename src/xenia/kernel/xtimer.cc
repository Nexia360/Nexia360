/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xtimer.h"

#include "xenia/base/logging.h"
#include "xenia/cpu/thread_state.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xthread.h"

namespace xe {
namespace kernel {

XTimer::XTimer(KernelState* kernel_state)
    : XObject(kernel_state, kObjectType) {}

XTimer::~XTimer() = default;

void XTimer::Initialize(uint32_t timer_type) {
  assert_false(timer_);
  switch (timer_type) {
    case 0:  // NotificationTimer
      timer_ = xe::threading::Timer::CreateManualResetTimer();
      break;
    case 1:  // SynchronizationTimer
      timer_ = xe::threading::Timer::CreateSynchronizationTimer();
      break;
    default:
      assert_always();
      break;
  }
  assert_not_null(timer_);
}

void XTimer::InitializeNative(void* native_ptr,
                              const X_DISPATCH_HEADER* header) {
  Initialize(header->type == X_OBJECT_TYPES::TimerSynchronizationObject ? 1
                                                                        : 0);
  SetNativePointer(memory()->HostToGuestVirtual(native_ptr), true);
}

static xe::chrono::WinSystemClock::time_point HostDueTime(int64_t due_time) {
  using xe::chrono::WinSystemClock;
  using xe::chrono::XSystemClock;
  if (due_time < 0) {
    // Any timer implementation uses absolute times eventually, convert as early
    // as possible for increased accuracy
    auto after = xe::chrono::hundrednanoseconds(-due_time);
    return date::clock_cast<WinSystemClock>(XSystemClock::now() + after);
  }
  auto due = XSystemClock::from_file_time(due_time);
  return date::clock_cast<WinSystemClock>(std::max(due, XSystemClock::now()));
}

static xe::chrono::WinSystemClock::time_point ClockTickDueTime(
    int64_t due_time, bool from_last_expiry, uint64_t* last_expiry) {
  using xe::chrono::WinSystemClock;
  using xe::chrono::XSystemClock;
  constexpr uint64_t kTick = 10000;
  constexpr uint64_t kMaxCatchUp = 100 * kTick;
  const uint64_t now = XSystemClock::to_file_time(XSystemClock::now());
  uint64_t last_tick = now - now % kTick;
  if (from_last_expiry && *last_expiry < last_tick &&
      last_tick - *last_expiry <= kMaxCatchUp) {
    last_tick = *last_expiry;
  }
  const uint64_t due = due_time < 0
                           ? last_tick + (0 - static_cast<uint64_t>(due_time))
                           : static_cast<uint64_t>(due_time);
  const uint64_t expiry = due > last_tick ? xe::round_up(due, kTick) : now;
  *last_expiry = expiry - expiry % kTick;
  return std::max(
      date::clock_cast<WinSystemClock>(XSystemClock::from_file_time(expiry)),
      WinSystemClock::now());
}

X_STATUS XTimer::SetTimer(int64_t due_time, uint32_t period_ms,
                          std::function<void()> expired,
                          bool from_last_expiry) {
  std::lock_guard<std::mutex> lock(timer_lock_);
  period_ms = Clock::ScaleGuestDurationMillis(period_ms);
  const auto due_tp =
      ClockTickDueTime(due_time, from_last_expiry, &last_expiry_);
  const bool result =
      period_ms
          ? timer_->SetRepeatingAt(due_tp, std::chrono::milliseconds(period_ms),
                                   std::move(expired))
          : timer_->SetOnceAt(due_tp, std::move(expired));
  return result ? X_STATUS_SUCCESS : X_STATUS_UNSUCCESSFUL;
}

X_STATUS XTimer::SetTimer(int64_t due_time, uint32_t period_ms,
                          uint32_t routine, uint32_t routine_arg, bool resume) {
  std::lock_guard<std::mutex> lock(timer_lock_);

  period_ms = Clock::ScaleGuestDurationMillis(period_ms);
  const auto due_tp = HostDueTime(due_time);

  // Stash routine for callback.
  callback_thread_ = XThread::GetCurrentThread();
  callback_routine_ = routine;
  callback_routine_arg_ = routine_arg;

  // This callback will only be issued when the timer is fired.
  // Capture values by value to avoid racing with a future SetTimer() call.
  std::function<void()> callback = nullptr;
  if (callback_routine_ && callback_thread_) {
    auto cb_thread = retain_object(callback_thread_);
    auto cb_routine = callback_routine_;
    auto cb_routine_arg = callback_routine_arg_;
    auto cb_kernel_state = kernel_state();

    callback = [cb_kernel_state, cb_thread, cb_routine, cb_routine_arg]() {
      // Queue APC to call back routine with (arg, low, high).
      // It'll be executed on the thread that requested the timer.
      uint64_t time = xe::Clock::QueryGuestSystemTime();
      uint32_t time_low = static_cast<uint32_t>(time);
      uint32_t time_high = static_cast<uint32_t>(time >> 32);
      XELOGI(
          "XTimer enqueuing timer callback to {:08X}({:08X}, {:08X}, {:08X})",
          cb_routine, cb_routine_arg, time_low, time_high);

      auto enqueue = [cb_thread, cb_routine, cb_routine_arg, time_low,
                      time_high]() {
        if (!cb_thread->is_running() ||
            cb_thread->guest_object<X_KTHREAD>()->terminated) {
          return;
        }

        cb_thread->EnqueueApc(cb_routine, cb_routine_arg, time_low, time_high);
      };

      if (cpu::ThreadState::Get()) {
        enqueue();
      } else {
        cb_kernel_state->QueueDispatch(std::move(enqueue));
      }
    };
  }

  bool result;
  if (!period_ms) {
    result = timer_->SetOnceAt(due_tp, std::move(callback));
  } else {
    result = timer_->SetRepeatingAt(
        due_tp, std::chrono::milliseconds(period_ms), std::move(callback));
  }

  if (resume) {
    XThread::SetLastError(X_ERROR_NOT_SUPPORTED);
    return X_STATUS_TIMER_RESUME_IGNORED;
  }

  return result ? X_STATUS_SUCCESS : X_STATUS_UNSUCCESSFUL;
}

X_STATUS XTimer::Cancel() {
  std::lock_guard<std::mutex> lock(timer_lock_);
  return timer_->Cancel() ? X_STATUS_SUCCESS : X_STATUS_UNSUCCESSFUL;
}

void XTimer::CancelForTeardown() {
  std::unique_lock<std::mutex> lock(timer_lock_, std::try_to_lock);
  if (lock.owns_lock() && timer_) {
    timer_->Cancel();
  }
}

}  // namespace kernel
}  // namespace xe
