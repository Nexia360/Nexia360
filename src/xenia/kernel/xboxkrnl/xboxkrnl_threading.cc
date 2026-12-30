/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xboxkrnl/xboxkrnl_threading.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <unordered_set>

#include "xenia/base/atomic.h"
#include "xenia/base/clock.h"
#include "xenia/base/platform.h"
#include "xenia/cpu/processor.h"
#include "xenia/cpu/thread_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/system_ui_host.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_private.h"
#include "xenia/kernel/xsemaphore.h"
#include "xenia/kernel/xtimer.h"
#include "xenia/memory.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace xboxkrnl {

// r13 + 0x100: pointer to thread local state
// Thread local state:
//   0x058: kernel time
//   0x14C: thread id
//   0x150: if >0 then error states don't get set
//   0x160: last error

// GetCurrentThreadId:
// lwz       r11, 0x100(r13)
// lwz       r3, 0x14C(r11)

// RtlGetLastError:
// lwz r11, 0x150(r13)
// if (r11 == 0) {
//   lwz r11, 0x100(r13)
//   stw r3, 0x160(r11)
// }

// RtlSetLastError:
// lwz r11, 0x150(r13)
// if (r11 == 0) {
//   lwz r11, 0x100(r13)
//   stw r3, 0x160(r11)
// }

// RtlSetLastNTError:
// r3 = RtlNtStatusToDosError(r3)
// lwz r11, 0x150(r13)
// if (r11 == 0) {
//   lwz r11, 0x100(r13)
//   stw r3, 0x160(r11)
// }

template <typename T>
object_ref<T> LookupNamedObject(KernelState* kernel_state,
                                uint32_t obj_attributes_ptr) {
  // If the name exists and its type matches, we can return that (ref+1)
  // with a success of NAME_EXISTS.
  // If the name exists and its type doesn't match, we do NAME_COLLISION.
  // Otherwise, we add like normal.
  if (!obj_attributes_ptr) {
    return nullptr;
  }
  auto obj_attributes =
      kernel_state->memory()->TranslateVirtual<X_OBJECT_ATTRIBUTES*>(
          obj_attributes_ptr);
  assert_true(obj_attributes->name_ptr != 0);
  auto name = util::TranslateAnsiStringAddress(kernel_state->memory(),
                                               obj_attributes->name_ptr);
  if (!name.empty()) {
    X_HANDLE handle = X_INVALID_HANDLE_VALUE;
    X_RESULT result =
        kernel_state->object_table()->GetObjectByName(name, &handle);
    if (XSUCCEEDED(result)) {
      // Found something! It's been retained, so return.
      auto obj = kernel_state->object_table()->LookupObject<T>(handle);
      if (obj) {
        // The caller will do as it likes.
        obj->ReleaseHandle();
        return obj;
      }
    }
  }
  return nullptr;
}

inline const std::map<uint32_t, std::string> ex_thread_flag_map = {
    {ThreadInitiallySuspended, "Thread Initially Suspended"},
    {SystemThread, "Guest Created System Thread"},
    {TLSStatic, "TLS Static"},
    {PriorityClass1, "Thread Priority Class 1"},
    {PriorityClass2, "Thread Priority Class 2"},
    {ReturnKThreadPtr, "Return Kthread Ptr"},
    {TitleExecutionThread, "Title Execution Thread"},
    {Hidden, "Hide From Debug List"},
    {AffinityCpu0, "Thread Starts At Cpu 1"},
    {AffinityCpu1, "Thread Starts At Cpu 2"},
    {AffinityCpu2, "Thread Starts At Cpu 3"},
    {AffinityCpu3, "Thread Starts At Cpu 4"},
    {AffinityCpu4, "Thread Starts At Cpu 5"},
    {AffinityCpu5, "Thread Starts At Cpu 6"}};

uint32_t ExCreateThread(xe::be<uint32_t>* handle_ptr, uint32_t stack_size,
                        xe::be<uint32_t>* thread_id_ptr,
                        uint32_t xapi_thread_startup, uint32_t start_address,
                        uint32_t start_context, uint32_t creation_flags) {
  // Invalid Link
  // http://jafile.com/uploads/scoop/main.cpp.txt
  // DWORD
  // LPHANDLE Handle,
  // DWORD    StackSize,
  // LPDWORD  ThreadId,
  // LPVOID   XapiThreadStartup, ?? often 0
  // LPVOID   StartAddress,
  // LPVOID   StartContext,
  // DWORD    CreationFlags // 0x80?

  std::string summary = "ExCreateThread Active:";
  uint32_t unused_flag = creation_flags;

  for (const auto& entry : ex_thread_flag_map) {
    if (creation_flags & entry.first) {
      summary += fmt::format(" {},", entry.second);
      unused_flag &= ~entry.first;
    }
  }
  if (unused_flag) {
    summary += fmt::format(" Unk flag: {:08X}", unused_flag);
  }
  XELOGD("{}", summary);

  uint32_t thread_process = (creation_flags & SystemThread)
                                ? kernel_state()->GetSystemProcess()
                                : kernel_state()->GetTitleProcess();
  X_KPROCESS* target_process =
      kernel_state()->memory()->TranslateVirtual<X_KPROCESS*>(thread_process);
  // Inherit default stack size
  uint32_t actual_stack_size = stack_size;

  if (actual_stack_size == 0) {
    actual_stack_size = target_process->kernel_stack_size;
  }

  // Stack must be aligned to 16kb pages
  actual_stack_size =
      std::max((uint32_t)0x4000, ((actual_stack_size + 0xFFF) & 0xFFFFF000));

  auto thread = object_ref<XThread>(new XThread(
      kernel_state(), actual_stack_size, xapi_thread_startup, start_address,
      start_context, creation_flags, true, false, thread_process));

  X_STATUS result = thread->Create();
  if (XFAILED(result)) {
    // Failed!
    XELOGE("Thread creation failed: {:08X}", result);
    return result;
  }

  if (XSUCCEEDED(result)) {
    if (handle_ptr) {
      if (creation_flags & ReturnKThreadPtr) {
        *handle_ptr = thread->guest_object();
      } else {
        *handle_ptr = thread->handle();
      }
    }
    if (thread_id_ptr) {
      *thread_id_ptr = thread->thread_id();
    }
  }
  return result;
}

dword_result_t ExCreateThread_entry(lpdword_t handle_ptr, dword_t stack_size,
                                    lpdword_t thread_id_ptr,
                                    dword_t xapi_thread_startup,
                                    lpvoid_t start_address,
                                    lpvoid_t start_context,
                                    dword_t creation_flags) {
  return ExCreateThread(handle_ptr, stack_size, thread_id_ptr,
                        xapi_thread_startup, start_address, start_context,
                        creation_flags);
}
DECLARE_XBOXKRNL_EXPORT1(ExCreateThread, kThreading, kImplemented);

uint32_t ExTerminateThread(uint32_t exit_code) {
  XThread* thread = XThread::GetCurrentThread();

  // NOTE: this kills us right now. We won't return from it.
  return thread->Exit(exit_code);
}

dword_result_t ExTerminateThread_entry(dword_t exit_code) {
  return ExTerminateThread(exit_code);
}
DECLARE_XBOXKRNL_EXPORT1(ExTerminateThread, kThreading, kImplemented);

uint32_t NtResumeThread(uint32_t handle, uint32_t* suspend_count_ptr) {
  X_RESULT result = X_STATUS_INVALID_HANDLE;
  uint32_t suspend_count = 0;

  auto thread = kernel_state()->object_table()->LookupObject<XThread>(handle);

  if (thread) {
    if (thread->type() == XObject::Type::Thread) {
      result = thread->Resume(&suspend_count);
    } else {
      return X_STATUS_OBJECT_TYPE_MISMATCH;
    }
  } else {
    return X_STATUS_INVALID_HANDLE;
  }
  if (suspend_count_ptr) {
    *suspend_count_ptr = suspend_count;
  }

  return result;
}

dword_result_t NtResumeThread_entry(dword_t handle,
                                    lpdword_t suspend_count_ptr) {
  uint32_t suspend_count =
      suspend_count_ptr ? static_cast<uint32_t>(*suspend_count_ptr) : 0u;

  const X_RESULT result =
      NtResumeThread(handle, suspend_count_ptr ? &suspend_count : nullptr);

  if (suspend_count_ptr) {
    *suspend_count_ptr = suspend_count;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT1(NtResumeThread, kThreading, kImplemented);

dword_result_t KeResumeThread_entry(pointer_t<X_KTHREAD> thread_ptr) {
  uint32_t previous_suspend_count = 0;
  auto thread = XObject::GetNativeObject<XThread>(kernel_state(), thread_ptr,
                                                  ThreadObject);
  if (thread) {
    thread->Resume(&previous_suspend_count);
  }

  return previous_suspend_count;
}
DECLARE_XBOXKRNL_EXPORT1(KeResumeThread, kThreading, kImplemented);

dword_result_t NtSuspendThread_entry(dword_t handle,
                                     lpdword_t suspend_count_ptr,
                                     const ppc_context_t& context) {
  X_RESULT result = X_STATUS_SUCCESS;
  uint32_t suspend_count = 0;

  auto thread = kernel_state()->object_table()->LookupObject<XThread>(handle);
  if (thread) {
    if (thread->type() == XObject::Type::Thread) {
      auto current_pcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);

#if XE_PLATFORM_WIN32
      if (current_pcr->prcb_data.current_thread == thread->guest_object() ||
          !thread->guest_object<X_KTHREAD>()->terminated) {
        result = thread->Suspend(&suspend_count);
      } else {
        return X_STATUS_THREAD_IS_TERMINATING;
      }
#else
      // Handle self-suspension specially to avoid deadlock.
      if (!thread->guest_object<X_KTHREAD>()->terminated) {
        bool is_self_suspend =
            (current_pcr->prcb_data.current_thread == thread->guest_object());

        if (is_self_suspend) {
          XELOGD("Thread {:X} self-suspending", thread->handle());
          suspend_count = thread->SelfSuspend();
          result = X_STATUS_SUCCESS;
          XELOGD("Thread {:X} resumed", thread->handle());
        } else {
          result = thread->Suspend(&suspend_count);
        }
      } else {
        return X_STATUS_THREAD_IS_TERMINATING;
      }
#endif
    } else {
      return X_STATUS_OBJECT_TYPE_MISMATCH;
    }
  } else {
    return X_STATUS_INVALID_HANDLE;
  }

  if (suspend_count_ptr && XSUCCEEDED(result)) {
    *suspend_count_ptr = suspend_count;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT1(NtSuspendThread, kThreading, kImplemented);

dword_result_t KeSuspendThread_entry(pointer_t<X_KTHREAD> kthread,
                                     const ppc_context_t& context) {
  auto thread = XObject::GetNativeObject<XThread>(context->kernel_state,
                                                  kthread, ThreadObject);
  uint32_t suspend_count_out = 0;

  if (thread) {
    suspend_count_out = thread->suspend_count();

    uint32_t discarded_new_suspend_count = 0;
    thread->Suspend(&discarded_new_suspend_count);
  }

  return suspend_count_out;
}
DECLARE_XBOXKRNL_EXPORT1(KeSuspendThread, kThreading, kImplemented);

void KeSetCurrentStackPointers_entry(lpvoid_t stack_ptr,
                                     pointer_t<X_KTHREAD> thread,
                                     lpvoid_t stack_alloc_base,
                                     lpvoid_t stack_base, lpvoid_t stack_limit,
                                     const ppc_context_t& context) {
  auto current_thread = XThread::GetCurrentThread();

  auto pcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);
  // also supposed to load msr mask, and the current msr with that, and store
  thread->stack_alloc_base = stack_alloc_base.value();
  thread->stack_base = stack_base.value();
  thread->stack_limit = stack_limit.value();
  pcr->stack_base_ptr = stack_base.guest_address();
  pcr->stack_end_ptr = stack_limit.guest_address();
  context->r[1] = stack_ptr.guest_address();

  // If a fiber is set, and the thread matches, reenter to avoid issues with
  // host stack overflowing.
  if (thread->fiber_ptr &&
      current_thread->guest_object() == thread.guest_address()) {
    context->processor->backend()->PrepareForReentry(context.value());
    current_thread->Reenter(static_cast<uint32_t>(context->lr));
  }
}
DECLARE_XBOXKRNL_EXPORT2(KeSetCurrentStackPointers, kThreading, kImplemented,
                         kHighFrequency);

// A guest pointer we are about to read a dispatch header out of.
// GetNativeObject dereferences it immediately, so a bad one faults inside the
// kernel instead of coming back as an error the title can handle.
static bool IsValidGuestDispatchPointer(uint32_t guest_address) {
  if (!guest_address || (guest_address & 3)) {
    return false;
  }
  auto* memory = kernel_state()->memory();
  auto* heap = memory ? memory->LookupHeap(guest_address) : nullptr;
  if (!heap) {
    return false;
  }
  HeapAllocationInfo info = {};
  if (!heap->QueryRegionInfo(guest_address, &info)) {
    return false;
  }
  return (info.state & kMemoryAllocationCommit) != 0;
}

dword_result_t KeSetAffinityThread_entry(pointer_t<X_KTHREAD> thread_ptr,
                                         dword_t affinity,
                                         lpdword_t previous_affinity_ptr) {
  // The Xbox 360, according to disassembly of KeSetAffinityThread, unlike
  // Windows NT, stores the previous affinity via the pointer provided as an
  // argument, not in the return value - the return value is used for the
  // result.
  if (!affinity) {
    return X_STATUS_INVALID_PARAMETER;
  }
  // GetNativeObject reads the dispatch header straight off this pointer, so a
  // guest that hands us a bad one faults inside the kernel rather than getting
  // an error back.
  if (!IsValidGuestDispatchPointer(thread_ptr.guest_address())) {
    XELOGE("KeSetAffinityThread: guest thread pointer {:08X} is not usable",
           thread_ptr.guest_address());
    return X_STATUS_INVALID_HANDLE;
  }
  auto thread = XObject::GetNativeObject<XThread>(kernel_state(), thread_ptr,
                                                  ThreadObject);
  if (!thread) {
    XELOGW(
        "KeSetAffinityThread: guest thread pointer {:08X} did not resolve to "
        "an XThread; returning STATUS_INVALID_HANDLE",
        thread_ptr.guest_address());
    return X_STATUS_INVALID_HANDLE;
  }
  if (previous_affinity_ptr) {
    // The OUT pointer is guest-supplied too, and writing through a bad one
    // faults in the kernel exactly like a bad thread pointer does.
    if (!IsValidGuestDispatchPointer(previous_affinity_ptr.guest_address())) {
      XELOGE(
          "KeSetAffinityThread: previous-affinity pointer {:08X} is not "
          "writable",
          previous_affinity_ptr.guest_address());
      return X_STATUS_INVALID_PARAMETER;
    }
    *previous_affinity_ptr = uint32_t(1) << thread->active_cpu();
  }
  thread->SetAffinity(affinity);
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(KeSetAffinityThread, kThreading, kImplemented);

dword_result_t KeQueryBasePriorityThread_entry(
    pointer_t<X_KTHREAD> thread_ptr) {
  int32_t priority = 0;

  if (!IsValidGuestDispatchPointer(thread_ptr.guest_address())) {
    XELOGE(
        "KeQueryBasePriorityThread: guest thread pointer {:08X} is not "
        "usable",
        thread_ptr.guest_address());
    return 0;
  }
  auto thread = XObject::GetNativeObject<XThread>(kernel_state(), thread_ptr,
                                                  ThreadObject);
  if (thread) {
    priority = thread->QueryPriority();
  }

  return priority;
}
DECLARE_XBOXKRNL_EXPORT1(KeQueryBasePriorityThread, kThreading, kImplemented);

dword_result_t KeSetBasePriorityThread_entry(pointer_t<X_KTHREAD> thread_ptr,
                                             dword_t increment) {
  int32_t prev_priority = 0;
  auto thread = XObject::GetNativeObject<XThread>(kernel_state(), thread_ptr,
                                                  ThreadObject);

  if (thread) {
    prev_priority = thread->QueryPriority();
    thread->SetPriority(increment);
  }

  return prev_priority;
}
DECLARE_XBOXKRNL_EXPORT1(KeSetBasePriorityThread, kThreading, kImplemented);

dword_result_t KeSetDisableBoostThread_entry(pointer_t<X_KTHREAD> thread_ptr,
                                             dword_t disabled) {
  // supposed to acquire dispatcher lock + a prcb lock, all just to exchange
  // this char there is no other special behavior going on in this function,
  // just acquiring locks to do this exchange
  auto old_boost_disabled =
      reinterpret_cast<std::atomic_uint8_t*>(&thread_ptr->boost_disabled)
          ->exchange(static_cast<uint8_t>(disabled));

  return old_boost_disabled;
}
DECLARE_XBOXKRNL_EXPORT1(KeSetDisableBoostThread, kThreading, kImplemented);

uint32_t xeKeGetCurrentProcessType(cpu::ppc::PPCContext* context) {
  auto pcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);

  if (!pcr->prcb_data.dpc_active) {
    return context->TranslateVirtual(pcr->prcb_data.current_thread)
        ->process_type;
  }
  return pcr->processtype_value_in_dpc;
}
void xeKeSetCurrentProcessType(uint32_t type, cpu::ppc::PPCContext* context) {
  auto pcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);
  if (pcr->prcb_data.dpc_active) {
    pcr->processtype_value_in_dpc = type;
  }
}

dword_result_t KeGetCurrentProcessType_entry(const ppc_context_t& context) {
  if (xam::SystemUiHost::Get().OnHostThread()) {
    return X_PROCTYPE_SYSTEM;
  }
  return xeKeGetCurrentProcessType(context);
}
DECLARE_XBOXKRNL_EXPORT2(KeGetCurrentProcessType, kThreading, kImplemented,
                         kHighFrequency);

void KeSetCurrentProcessType_entry(dword_t type, const ppc_context_t& context) {
  xeKeSetCurrentProcessType(type, context);
}
DECLARE_XBOXKRNL_EXPORT1(KeSetCurrentProcessType, kThreading, kImplemented);

dword_result_t KeQueryPerformanceFrequency_entry() {
  uint64_t result = Clock::guest_tick_frequency();
  return static_cast<uint32_t>(result);
}
DECLARE_XBOXKRNL_EXPORT2(KeQueryPerformanceFrequency, kThreading, kImplemented,
                         kHighFrequency);

uint32_t KeDelayExecutionThread(uint32_t processor_mode, uint32_t alertable,
                                uint64_t* interval_ptr,
                                cpu::ppc::PPCContext* ctx) {
  XThread* thread = XThread::GetCurrentThread();

  if (alertable) {
    X_STATUS stat = xeProcessUserApcs(ctx);
    if (stat == X_STATUS_USER_APC) {
      return stat;
    }
  }
  X_STATUS result = thread->Delay(processor_mode, alertable, *interval_ptr);

  if (result == X_STATUS_USER_APC) {
    xeProcessUserApcs(ctx);
  }

  return result;
}

dword_result_t KeDelayExecutionThread_entry(dword_t processor_mode,
                                            dword_t alertable,
                                            lpqword_t interval_ptr,
                                            const ppc_context_t& context) {
  // TODO(Ecredes): Verify whether a null interval should be treated as zero.
  uint64_t interval = interval_ptr ? static_cast<uint64_t>(*interval_ptr) : 0u;
  return KeDelayExecutionThread(processor_mode, alertable, &interval, context);
}
DECLARE_XBOXKRNL_EXPORT3(KeDelayExecutionThread, kThreading, kImplemented,
                         kBlocking, kHighFrequency);

dword_result_t NtYieldExecution_entry() {
  // A guest busy-wait calls no export except this one, and this export is
  // kHighFrequency so it never prints - which is precisely how a spinning guest
  // thread looks identical to a dead one in the log. Count yields per thread
  // and speak up periodically with the caller's return address: during healthy
  // running this is rare, and during a spin it repeats with a constant address
  // that names the loop (feed it to XEXMagic).
  static thread_local uint64_t yield_count = 0;
  if (++yield_count >= 0x40000) {
    yield_count = 0;
    auto* state = cpu::ThreadState::Get();
    const uint32_t caller =
        state ? static_cast<uint32_t>(state->context()->lr) : 0;
    XELOGW(
        "NtYieldExecution: 0x40000 yields from caller {:08X} - this thread "
        "is busy-waiting",
        caller);
  }
  xe::threading::MaybeYield();
  return 0;
}
DECLARE_XBOXKRNL_EXPORT2(NtYieldExecution, kThreading, kImplemented,
                         kHighFrequency);

void KeQuerySystemTime_entry(lpqword_t time_ptr, const ppc_context_t& ctx) {
  if (time_ptr) {
    // update the timestamp bundle to the time we queried.
    // this is a race, but i don't of any sw that requires it, it just seems
    // like we ought to keep it consistent with ketimestampbundle in case
    // something uses this function, but also reads it directly
    uint32_t ts_bundle = ctx->kernel_state->GetKeTimestampBundle();
    uint64_t time = Clock::QueryGuestSystemTime();
    // todo: cmpxchg?
    xe::store_and_swap<uint64_t>(
        &ctx->TranslateVirtual<X_TIME_STAMP_BUNDLE*>(ts_bundle)->system_time,
        time);
    *time_ptr = time;
  }
}
DECLARE_XBOXKRNL_EXPORT1(KeQuerySystemTime, kThreading, kImplemented);

// https://msdn.microsoft.com/en-us/library/ms686801
dword_result_t KeTlsAlloc_entry(const ppc_context_t& context) {
  uint32_t slot = kernel_state()->AllocateTLS(context);
  XThread::GetCurrentThread()->SetTLSValue(slot, 0);

  return slot;
}
DECLARE_XBOXKRNL_EXPORT1(KeTlsAlloc, kThreading, kImplemented);

// https://msdn.microsoft.com/en-us/library/ms686804
dword_result_t KeTlsFree_entry(dword_t tls_index,
                               const ppc_context_t& context) {
  if (tls_index == X_TLS_OUT_OF_INDEXES) {
    return 0;
  }

  kernel_state()->FreeTLS(context, tls_index);
  return 1;
}
DECLARE_XBOXKRNL_EXPORT1(KeTlsFree, kThreading, kImplemented);

// https://msdn.microsoft.com/en-us/library/ms686812
dword_result_t KeTlsGetValue_entry(dword_t tls_index) {
  // xboxkrnl doesn't actually have an error branch - it always succeeds, even
  // if it overflows the TLS.
  uint32_t value = 0;
  if (XThread::GetCurrentThread()->GetTLSValue(tls_index, &value)) {
    return value;
  }

  return 0;
}
DECLARE_XBOXKRNL_EXPORT2(KeTlsGetValue, kThreading, kImplemented,
                         kHighFrequency);

// https://msdn.microsoft.com/en-us/library/ms686818
dword_result_t KeTlsSetValue_entry(dword_t tls_index, dword_t tls_value) {
  // xboxkrnl doesn't actually have an error branch - it always succeeds, even
  // if it overflows the TLS.
  if (XThread::GetCurrentThread()->SetTLSValue(tls_index, tls_value)) {
    return 1;
  }

  return 0;
}
DECLARE_XBOXKRNL_EXPORT1(KeTlsSetValue, kThreading, kImplemented);

static void ReleaseReinitializedObject(X_DISPATCH_HEADER* header,
                                       uint32_t guest_address) {
  XObject::ReleaseReinitializedNative(kernel_state(), header, guest_address);
}

void KeInitializeEvent_entry(pointer_t<X_KEVENT> event_ptr, dword_t event_type,
                             dword_t initial_state) {
  ReleaseReinitializedObject(&event_ptr->header, event_ptr.guest_address());
  event_ptr.Zero();
  event_ptr->header.type = static_cast<X_OBJECT_TYPES>(event_type.value());
  event_ptr->header.signal_state = initial_state.value();
  auto ev = XObject::GetNativeObject<XEvent>(kernel_state(), event_ptr,
                                             event_ptr->header.type);
  if (!ev) {
    assert_always();
    return;
  }
}
DECLARE_XBOXKRNL_EXPORT1(KeInitializeEvent, kThreading, kImplemented);

uint32_t xeKeSetEvent(X_KEVENT* event_ptr, uint32_t increment, uint32_t wait) {
  auto ev = XObject::GetNativeObject<XEvent>(kernel_state(), event_ptr,
                                             event_ptr->header.type);
  if (!ev) {
    assert_always();
    return 0;
  }

  return ev->Set(increment, !!wait);
}

dword_result_t KeSetEvent_entry(pointer_t<X_KEVENT> event_ptr,
                                dword_t increment, dword_t wait) {
  return xeKeSetEvent(event_ptr, increment, wait);
}
DECLARE_XBOXKRNL_EXPORT2(KeSetEvent, kThreading, kImplemented, kHighFrequency);

dword_result_t KePulseEvent_entry(pointer_t<X_KEVENT> event_ptr,
                                  dword_t increment, dword_t wait) {
  auto ev = XObject::GetNativeObject<XEvent>(kernel_state(), event_ptr,
                                             event_ptr->header.type);
  if (!ev) {
    assert_always();
    return 0;
  }

  return ev->Pulse(increment, !!wait);
}
DECLARE_XBOXKRNL_EXPORT2(KePulseEvent, kThreading, kImplemented,
                         kHighFrequency);

dword_result_t KeResetEvent_entry(pointer_t<X_KEVENT> event_ptr) {
  auto ev = XObject::GetNativeObject<XEvent>(kernel_state(), event_ptr,
                                             event_ptr->header.type);
  if (!ev) {
    assert_always();
    return 0;
  }

  return ev->Reset();
}
DECLARE_XBOXKRNL_EXPORT1(KeResetEvent, kThreading, kImplemented);

dword_result_t NtCreateEvent_entry(
    lpdword_t handle_ptr, pointer_t<X_OBJECT_ATTRIBUTES> obj_attributes_ptr,
    dword_t event_type, dword_t initial_state) {
  // Check for an existing timer with the same name.
  auto existing_object =
      LookupNamedObject<XEvent>(kernel_state(), obj_attributes_ptr);
  if (existing_object) {
    if (existing_object->type() == XObject::Type::Event) {
      if (handle_ptr) {
        existing_object->RetainHandle();
        *handle_ptr = existing_object->handle();
      }
      return X_STATUS_OBJECT_NAME_EXISTS;
    } else {
      return X_STATUS_INVALID_HANDLE;
    }
  }

  auto ev = object_ref<XEvent>(new XEvent(kernel_state()));
  ev->Initialize(!event_type, !!initial_state);

  // obj_attributes may have a name inside of it, if != NULL.
  if (obj_attributes_ptr) {
    ev->SetAttributes(obj_attributes_ptr);
  }

  if (handle_ptr) {
    *handle_ptr = ev->handle();
  }
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtCreateEvent, kThreading, kImplemented);

uint32_t xeNtSetEvent(uint32_t handle, xe::be<uint32_t>* previous_state_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto ev = kernel_state()->object_table()->LookupObject<XEvent>(handle);
  if (ev) {
    // d3 ros does this
    if (ev->type() != XObject::Type::Event) {
      return X_STATUS_OBJECT_TYPE_MISMATCH;
    }
    int32_t was_signalled = ev->Set(0, false);
    if (previous_state_ptr) {
      *previous_state_ptr = static_cast<uint32_t>(was_signalled);
    }
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}

dword_result_t NtSetEvent_entry(dword_t handle, lpdword_t previous_state_ptr) {
  return xeNtSetEvent(handle, previous_state_ptr);
}
DECLARE_XBOXKRNL_EXPORT2(NtSetEvent, kThreading, kImplemented, kHighFrequency);

dword_result_t NtPulseEvent_entry(dword_t handle,
                                  lpdword_t previous_state_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto ev = kernel_state()->object_table()->LookupObject<XEvent>(handle);
  if (ev) {
    int32_t was_signalled = ev->Pulse(0, false);
    if (previous_state_ptr) {
      *previous_state_ptr = static_cast<uint32_t>(was_signalled);
    }
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT2(NtPulseEvent, kThreading, kImplemented,
                         kHighFrequency);
dword_result_t NtQueryEvent_entry(dword_t handle, lpdword_t out_struc) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto ev = kernel_state()->object_table()->LookupObject<XEvent>(handle);
  if (ev) {
    uint32_t type_tmp, state_tmp;

    ev->Query(&type_tmp, &state_tmp);

    out_struc[0] = type_tmp;
    out_struc[1] = state_tmp;
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT2(NtQueryEvent, kThreading, kImplemented,
                         kHighFrequency);
uint32_t xeNtClearEvent(uint32_t handle) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto ev = kernel_state()->object_table()->LookupObject<XEvent>(handle);
  if (ev) {
    ev->Reset();
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}

dword_result_t NtClearEvent_entry(dword_t handle) {
  return xeNtClearEvent(handle);
}
DECLARE_XBOXKRNL_EXPORT2(NtClearEvent, kThreading, kImplemented,
                         kHighFrequency);

// https://msdn.microsoft.com/en-us/library/windows/hardware/ff552150(v=vs.85).aspx
void KeInitializeSemaphore_entry(pointer_t<X_KSEMAPHORE> semaphore_ptr,
                                 dword_t count, dword_t limit) {
  ReleaseReinitializedObject(&semaphore_ptr->header,
                             semaphore_ptr.guest_address());
  semaphore_ptr.Zero();
  semaphore_ptr->header.type = SemaphoreObject;
  semaphore_ptr->header.signal_state = (uint32_t)count;
  semaphore_ptr->limit = (uint32_t)limit;

  auto sem = XObject::GetNativeObject<XSemaphore>(kernel_state(), semaphore_ptr,
                                                  SemaphoreObject);
  if (!sem) {
    assert_always();
    return;
  }
}
DECLARE_XBOXKRNL_EXPORT1(KeInitializeSemaphore, kThreading, kImplemented);

uint32_t xeKeReleaseSemaphore(X_KSEMAPHORE* semaphore_ptr, uint32_t increment,
                              uint32_t adjustment, uint32_t wait) {
  auto sem = XObject::GetNativeObject<XSemaphore>(kernel_state(), semaphore_ptr,
                                                  SemaphoreObject);
  if (!sem) {
    assert_always();
    return 0;
  }

  sem->set_priority_increment(increment);

  int32_t previous_count = 0;
  [[maybe_unused]] bool success =
      sem->ReleaseSemaphore(adjustment, &previous_count);
  return static_cast<uint32_t>(previous_count);
}

dword_result_t KeReleaseSemaphore_entry(pointer_t<X_KSEMAPHORE> semaphore_ptr,
                                        dword_t increment, dword_t adjustment,
                                        dword_t wait) {
  return xeKeReleaseSemaphore(semaphore_ptr, increment, adjustment, wait);
}
DECLARE_XBOXKRNL_EXPORT1(KeReleaseSemaphore, kThreading, kImplemented);

dword_result_t NtCreateSemaphore_entry(
    lpdword_t handle_ptr, pointer_t<X_OBJECT_ATTRIBUTES> obj_attributes_ptr,
    dword_t count, dword_t limit) {
  // Check for an existing semaphore with the same name.
  auto existing_object =
      LookupNamedObject<XSemaphore>(kernel_state(), obj_attributes_ptr);
  if (existing_object) {
    if (existing_object->type() == XObject::Type::Semaphore) {
      if (handle_ptr) {
        existing_object->RetainHandle();
        *handle_ptr = existing_object->handle();
      }
      return X_STATUS_OBJECT_NAME_EXISTS;
    } else {
      return X_STATUS_INVALID_HANDLE;
    }
  }

  auto sem = object_ref<XSemaphore>(new XSemaphore(kernel_state()));
  if (!sem->Initialize((int32_t)count, (int32_t)limit)) {
    if (handle_ptr) {
      *handle_ptr = 0;
    }
    sem->ReleaseHandle();
    return X_STATUS_INVALID_PARAMETER;
  }

  // obj_attributes may have a name inside of it, if != NULL.
  if (obj_attributes_ptr) {
    sem->SetAttributes(obj_attributes_ptr);
  }

  if (handle_ptr) {
    *handle_ptr = sem->handle();
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtCreateSemaphore, kThreading, kImplemented);

dword_result_t NtReleaseSemaphore_entry(dword_t sem_handle,
                                        dword_t release_count,
                                        lpdword_t previous_count_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;
  int32_t previous_count = 0;

  auto sem =
      kernel_state()->object_table()->LookupObject<XSemaphore>(sem_handle);
  if (sem) {
    bool success =
        sem->ReleaseSemaphore((int32_t)release_count, &previous_count);
    if (!success) {
      XELOGW(
          "NtReleaseSemaphore: release_count={} would exceed maximum (current "
          "count={})",
          uint32_t(release_count), previous_count);
      result = X_STATUS_SEMAPHORE_LIMIT_EXCEEDED;
    }
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }
  if (previous_count_ptr && XSUCCEEDED(result)) {
    *previous_count_ptr = (uint32_t)previous_count;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT2(NtReleaseSemaphore, kThreading, kImplemented,
                         kHighFrequency);

dword_result_t NtCreateMutant_entry(
    lpdword_t handle_out, pointer_t<X_OBJECT_ATTRIBUTES> obj_attributes,
    dword_t initial_owner) {
  // Check for an existing timer with the same name.
  auto existing_object = LookupNamedObject<XMutant>(
      kernel_state(), obj_attributes.guest_address());
  if (existing_object) {
    if (existing_object->type() == XObject::Type::Mutant) {
      if (handle_out) {
        existing_object->RetainHandle();
        *handle_out = existing_object->handle();
      }
      return X_STATUS_OBJECT_NAME_EXISTS;
    } else {
      return X_STATUS_INVALID_HANDLE;
    }
  }

  auto mutant = object_ref<XMutant>(new XMutant(kernel_state()));
  mutant->Initialize(initial_owner ? true : false);

  // obj_attributes may have a name inside of it, if != NULL.
  if (obj_attributes) {
    mutant->SetAttributes(obj_attributes);
  }

  if (handle_out) {
    *handle_out = mutant->handle();
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtCreateMutant, kThreading, kImplemented);

dword_result_t NtReleaseMutant_entry(dword_t mutant_handle,
                                     lpdword_t previous_count) {
  // This doesn't seem to be supported.
  // int32_t previous_count_ptr = SHIM_GET_ARG_32(2);

  // Whatever arg 1 is all games seem to set it to 0, so whether it's
  // abandon or wait we just say false. Which is good, cause they are
  // both ignored.
  uint32_t priority_increment = 0;
  bool abandon = false;
  bool wait = false;

  X_STATUS result = X_STATUS_SUCCESS;

  auto mutant =
      kernel_state()->object_table()->LookupObject<XMutant>(mutant_handle);
  if (mutant) {
    result = mutant->ReleaseMutant(priority_increment, abandon, wait);
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT1(NtReleaseMutant, kThreading, kImplemented);

dword_result_t NtCreateTimer_entry(
    lpdword_t handle_ptr, pointer_t<X_OBJECT_ATTRIBUTES> obj_attributes_ptr,
    dword_t timer_type) {
  // timer_type = NotificationTimer (0) or SynchronizationTimer (1)
  if (timer_type > 1) {
    return X_STATUS_INVALID_PARAMETER;
  }

  // Check for an existing timer with the same name.
  auto existing_object =
      LookupNamedObject<XTimer>(kernel_state(), obj_attributes_ptr);
  if (existing_object) {
    if (existing_object->type() == XObject::Type::Timer) {
      if (handle_ptr) {
        existing_object->RetainHandle();
        *handle_ptr = existing_object->handle();
      }
      return X_STATUS_OBJECT_NAME_EXISTS;
    } else {
      return X_STATUS_INVALID_HANDLE;
    }
  }

  auto timer = object_ref<XTimer>(new XTimer(kernel_state()));
  timer->Initialize(timer_type);

  // obj_attributes may have a name inside of it, if != NULL.
  if (obj_attributes_ptr) {
    timer->SetAttributes(obj_attributes_ptr);
  }

  if (handle_ptr) {
    *handle_ptr = timer->handle();
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtCreateTimer, kThreading, kImplemented);

dword_result_t NtSetTimerEx_entry(dword_t timer_handle, lpqword_t due_time_ptr,
                                  lpvoid_t routine_ptr /*PTIMERAPCROUTINE*/,
                                  dword_t mode, lpvoid_t routine_arg,
                                  dword_t resume, dword_t period_ms,
                                  lpdword_t unk_zero) {
  assert_true(mode == 1);
  assert_true(!unk_zero);

  if (unk_zero) {
    XELOGI("NtSetTimerEx: unk_zero is set!");
  }

  uint64_t due_time = *due_time_ptr;

  X_STATUS result = X_STATUS_SUCCESS;

  auto timer =
      kernel_state()->object_table()->LookupObject<XTimer>(timer_handle);
  if (timer) {
    result =
        timer->SetTimer(due_time, period_ms, routine_ptr.guest_address(),
                        routine_arg.guest_address(), resume ? true : false);
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT1(NtSetTimerEx, kThreading, kImplemented);

dword_result_t NtCancelTimer_entry(dword_t timer_handle,
                                   lpdword_t current_state_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto timer =
      kernel_state()->object_table()->LookupObject<XTimer>(timer_handle);
  if (timer) {
    result = timer->Cancel();
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }
  if (current_state_ptr) {
    *current_state_ptr = 0;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT1(NtCancelTimer, kThreading, kImplemented);

uint32_t xeKeWaitForSingleObject(void* object_ptr, uint32_t wait_reason,
                                 uint32_t processor_mode, uint32_t alertable,
                                 uint64_t* timeout_ptr) {
  auto object = XObject::GetNativeObject<XObject>(kernel_state(), object_ptr);

  if (!object) {
    // The only kind-of failure code (though this should never happen)
    assert_always();
    return X_STATUS_ABANDONED_WAIT_0;
  }

  X_STATUS result =
      object->Wait(wait_reason, processor_mode, alertable, timeout_ptr);
  if (alertable) {
    if (result == X_STATUS_USER_APC) {
      xeProcessUserApcs(nullptr);
    }
  }
  return result;
}

dword_result_t KeWaitForSingleObject_entry(lpvoid_t object_ptr,
                                           dword_t wait_reason,
                                           dword_t processor_mode,
                                           dword_t alertable,
                                           lpqword_t timeout_ptr) {
  uint64_t timeout = timeout_ptr ? static_cast<uint64_t>(*timeout_ptr) : 0u;
  return xeKeWaitForSingleObject(object_ptr, wait_reason, processor_mode,
                                 alertable, timeout_ptr ? &timeout : nullptr);
}
DECLARE_XBOXKRNL_EXPORT3(KeWaitForSingleObject, kThreading, kImplemented,
                         kBlocking, kHighFrequency);

uint32_t NtWaitForSingleObjectEx(uint32_t object_handle, uint32_t wait_mode,
                                 uint32_t alertable, uint64_t* timeout_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto object =
      kernel_state()->object_table()->LookupObject<XObject>(object_handle);
  if (object) {
    uint64_t timeout = timeout_ptr ? static_cast<uint64_t>(*timeout_ptr) : 0u;
    result =
        object->Wait(3, wait_mode, alertable, timeout_ptr ? &timeout : nullptr);
    if (alertable) {
      if (result == X_STATUS_USER_APC) {
        xeProcessUserApcs(nullptr);
      }
    }
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}

dword_result_t NtWaitForSingleObjectEx_entry(dword_t object_handle,
                                             dword_t wait_mode,
                                             dword_t alertable,
                                             lpqword_t timeout_ptr) {
  uint64_t timeout = timeout_ptr ? static_cast<uint64_t>(*timeout_ptr) : 0u;
  return NtWaitForSingleObjectEx(object_handle, wait_mode, alertable,
                                 timeout_ptr ? &timeout : nullptr);
}
DECLARE_XBOXKRNL_EXPORT3(NtWaitForSingleObjectEx, kThreading, kImplemented,
                         kBlocking, kHighFrequency);

dword_result_t KeWaitForMultipleObjects_entry(
    dword_t count, lpdword_t objects_ptr, dword_t wait_type,
    dword_t wait_reason, dword_t processor_mode, dword_t alertable,
    lpqword_t timeout_ptr, pointer_t<X_KWAIT_BLOCK> wait_block_array_ptr) {
  assert_true(wait_type <= X_KWAIT_REASON::WaitAny);

  assert_true(count <= 64);
  object_ref<XObject> objects[64];
  {
    auto crit = global_critical_region::AcquireDirect();
    for (uint32_t n = 0; n < count; n++) {
      auto object_ptr = kernel_memory()->TranslateVirtual(objects_ptr[n]);
      auto object_ref = XObject::GetNativeObject<XObject>(
          kernel_state(), object_ptr, UndefinedObject, true);
      if (!object_ref) {
        return X_STATUS_INVALID_PARAMETER;
      }

      objects[n] = std::move(object_ref);
    }
  }
  // A guest thread parked here forever is exactly what the Avatar Editor's
  // lock-up looks like in a debugger, and a wait that never returns logs
  // nothing on its own. Name the objects and the caller BEFORE blocking, or a
  // thread that never comes back leaves no evidence at all. Feed the caller to
  // XEXMagic (AvatarEditor.xex loads at 0x92000000).
  if (!timeout_ptr) {
    auto* state = cpu::ThreadState::Get();
    std::string list;
    for (uint32_t n = 0; n < count; n++) {
      list +=
          fmt::format("{}{:08X}:t{}", n ? " " : "", uint32_t(objects_ptr[n]),
                      static_cast<uint32_t>(objects[n]->type()));
    }
    /*XELOGW(
        "KeWaitForMultipleObjects: INFINITE wait-{} on {} object(s) [{}] from "
        "caller {:08X}",
        wait_type == 1 ? "any" : "all", uint32_t(count), list,
        state ? static_cast<uint32_t>(state->context()->lr) : 0);*/
  }
  uint64_t timeout = timeout_ptr ? static_cast<uint64_t>(*timeout_ptr) : 0u;
  X_STATUS result = XObject::WaitMultiple(
      uint32_t(count), reinterpret_cast<XObject**>(&objects[0]), wait_type,
      wait_reason, processor_mode, alertable, timeout_ptr ? &timeout : nullptr);
  if (alertable) {
    if (result == X_STATUS_USER_APC) {
      xeProcessUserApcs(nullptr);
    }
  }
  return result;
}
DECLARE_XBOXKRNL_EXPORT3(KeWaitForMultipleObjects, kThreading, kImplemented,
                         kBlocking, kHighFrequency);

uint32_t xeNtWaitForMultipleObjectsEx(uint32_t count, xe::be<uint32_t>* handles,
                                      uint32_t wait_type, uint32_t wait_mode,
                                      uint32_t alertable,
                                      uint64_t* timeout_ptr) {
  assert_true(wait_type <= X_KWAIT_REASON::WaitAny);

  assert_true(count <= 64);
  object_ref<XObject> objects[64];

  /*
        Reserving to squash the constant reallocations, in a benchmark of one
     particular game over a period of five minutes roughly 11% of CPU time was
     spent inside a helper function to Windows' heap allocation function. 7% of
     that time was traced back to here

         edit: actually switched to fixed size array, as there can never be more
     than 64 events specified
  */
  {
    auto crit = global_critical_region::AcquireDirect();
    for (uint32_t n = 0; n < count; n++) {
      uint32_t object_handle = handles[n];
      auto object = kernel_state()->object_table()->LookupObject<XObject>(
          object_handle, true);
      if (!object) {
        return X_STATUS_INVALID_PARAMETER;
      }
      objects[n] = std::move(object);
    }
  }

  auto result =
      XObject::WaitMultiple(count, reinterpret_cast<XObject**>(&objects[0]),
                            wait_type, 6, wait_mode, alertable, timeout_ptr);
  if (alertable) {
    if (result == X_STATUS_USER_APC) {
      xeProcessUserApcs(nullptr);
    }
  }
  return result;
}

dword_result_t NtWaitForMultipleObjectsEx_entry(
    dword_t count, lpdword_t handles, dword_t wait_type, dword_t wait_mode,
    dword_t alertable, lpqword_t timeout_ptr) {
  uint64_t timeout = timeout_ptr ? static_cast<uint64_t>(*timeout_ptr) : 0u;
  if (!count || count > 64 ||
      (wait_type != X_KWAIT_REASON::WaitAny && wait_type)) {
    return X_STATUS_INVALID_PARAMETER;
  }
  return xeNtWaitForMultipleObjectsEx(count, handles, wait_type, wait_mode,
                                      alertable,
                                      timeout_ptr ? &timeout : nullptr);
}
DECLARE_XBOXKRNL_EXPORT3(NtWaitForMultipleObjectsEx, kThreading, kImplemented,
                         kBlocking, kHighFrequency);

dword_result_t NtSignalAndWaitForSingleObjectEx_entry(dword_t signal_handle,
                                                      dword_t wait_handle,
                                                      dword_t wait_mode,
                                                      dword_t alertable,
                                                      lpqword_t timeout_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;
  // pre-lock for these two handle lookups
  global_critical_region::mutex().lock();

  auto signal_object = kernel_state()->object_table()->LookupObject<XObject>(
      signal_handle, true);
  auto wait_object =
      kernel_state()->object_table()->LookupObject<XObject>(wait_handle, true);
  global_critical_region::mutex().unlock();
  if (signal_object && wait_object) {
    uint64_t timeout = timeout_ptr ? static_cast<uint64_t>(*timeout_ptr) : 0u;
    result = XObject::SignalAndWait(signal_object.get(), wait_object.get(), 3,
                                    wait_mode, alertable,
                                    timeout_ptr ? &timeout : nullptr);
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  if (alertable) {
    if (result == X_STATUS_USER_APC) {
      xeProcessUserApcs(nullptr);
    }
  }
  return result;
}
DECLARE_XBOXKRNL_EXPORT3(NtSignalAndWaitForSingleObjectEx, kThreading,
                         kImplemented, kBlocking, kHighFrequency);

static void PrefetchForCAS(const void* value) { swcache::PrefetchW(value); }

uint32_t xeKeKfAcquireSpinLock(PPCContext* ctx, X_KSPINLOCK* lock,
                               bool change_irql) {
  auto old_irql = change_irql ? xeKfRaiseIrql(ctx, 2) : 0;

  PrefetchForCAS(lock);
  assert_true(lock->prcb_of_owner != static_cast<uint32_t>(ctx->r[13]));

  uint32_t our_pcr = static_cast<uint32_t>(ctx->r[13]);
  uint8_t our_cpu =
      ctx->TranslateVirtualGPR<X_KPCR*>(our_pcr)->prcb_data.current_cpu;

  // Lock.
  while (
      !xe::atomic_cas(0, xe::byte_swap(our_pcr), &lock->prcb_of_owner.value)) {
    // On real hardware, threads sharing a Xenon HW thread are serialized by
    // the kernel scheduler — the spinner would be preempted within one
    // timeslice (~1ms) so the holder can make progress.  In the naive
    // host-thread model both threads run truly in parallel, so the spinner
    // can burn its entire host quantum without giving the holder a chance.
    //
    // Check whether the lock holder is assigned to the same guest CPU as us.
    // If so, yield the host thread aggressively (Sleep(0)) to force a host
    // context switch and give the holder a chance to run and release.
    // The relationship is stable — affinity doesn't change while a thread
    // holds a spinlock — so one check per contention episode is sufficient.
    uint32_t owner_pcr_be = lock->prcb_of_owner.value;
    if (owner_pcr_be) {
      uint32_t owner_pcr = xe::byte_swap(owner_pcr_be);
      auto* owner_kpcr = ctx->TranslateVirtual<X_KPCR*>(owner_pcr);
      if (owner_kpcr->prcb_data.current_cpu == our_cpu) {
        xe::threading::Sleep(std::chrono::milliseconds(0));
        continue;
      }
    }
    xe::threading::MaybeYield();
  }

  return old_irql;
}

dword_result_t KfAcquireSpinLock_entry(pointer_t<X_KSPINLOCK> lock_ptr,
                                       const ppc_context_t& context) {
  EnterTitleDispatch(context);
  return xeKeKfAcquireSpinLock(context, lock_ptr, true);
}
DECLARE_XBOXKRNL_EXPORT3(KfAcquireSpinLock, kThreading, kImplemented, kBlocking,
                         kHighFrequency);

void xeKeKfReleaseSpinLock(PPCContext* ctx, X_KSPINLOCK* lock,
                           uint32_t old_irql, bool change_irql) {
  assert_true(lock->prcb_of_owner == static_cast<uint32_t>(ctx->r[13]));
  // Unlock with release semantics to ensure all prior writes are visible.
  xe::atomic_store_release(0u, &lock->prcb_of_owner.value);

  if (change_irql) {
    // Unlock.
    if (old_irql >= 2) {
      return;
    }

    // Restore IRQL.
    xeKfLowerIrql(ctx, old_irql);
  }
}

void KfReleaseSpinLock_entry(pointer_t<X_KSPINLOCK> lock_ptr, dword_t old_irql,
                             const ppc_context_t& ppc_ctx) {
  xeKeKfReleaseSpinLock(ppc_ctx, lock_ptr, old_irql, true);
  if (old_irql < 2) {
    LeaveTitleDispatch(ppc_ctx);
    RunDeferredDpcs(ppc_ctx);
  }
}

DECLARE_XBOXKRNL_EXPORT2(KfReleaseSpinLock, kThreading, kImplemented,
                         kHighFrequency);
// todo: this is not accurate
void KeAcquireSpinLockAtRaisedIrql_entry(pointer_t<X_KSPINLOCK> lock_ptr,
                                         const ppc_context_t& ppc_ctx) {
  xeKeKfAcquireSpinLock(ppc_ctx, lock_ptr, false);
}
DECLARE_XBOXKRNL_EXPORT3(KeAcquireSpinLockAtRaisedIrql, kThreading,
                         kImplemented, kBlocking, kHighFrequency);

dword_result_t KeTryToAcquireSpinLockAtRaisedIrql_entry(
    pointer_t<X_KSPINLOCK> lock_ptr, const ppc_context_t& ppc_ctx) {
  auto lock = reinterpret_cast<uint32_t*>(lock_ptr.host_address());
  PrefetchForCAS(lock);
  if (!ppc_ctx->processor->GuestAtomicCAS32(
          ppc_ctx, 0, static_cast<uint32_t>(ppc_ctx->r[13]),
          lock_ptr.guest_address())) {
    return 0;
  }
  return 1;
}
DECLARE_XBOXKRNL_EXPORT4(KeTryToAcquireSpinLockAtRaisedIrql, kThreading,
                         kImplemented, kBlocking, kHighFrequency, kSketchy);

void KeReleaseSpinLockFromRaisedIrql_entry(pointer_t<X_KSPINLOCK> lock_ptr,
                                           const ppc_context_t& ppc_ctx) {
  xeKeKfReleaseSpinLock(ppc_ctx, lock_ptr, 0, false);
}

DECLARE_XBOXKRNL_EXPORT2(KeReleaseSpinLockFromRaisedIrql, kThreading,
                         kImplemented, kHighFrequency);

void KeEnterCriticalRegion_entry() {
  XThread::GetCurrentThread()->EnterCriticalRegion();
}
DECLARE_XBOXKRNL_EXPORT2(KeEnterCriticalRegion, kThreading, kImplemented,
                         kHighFrequency);

void KeLeaveCriticalRegion_entry() {
  XThread::GetCurrentThread()->LeaveCriticalRegion();
}
DECLARE_XBOXKRNL_EXPORT2(KeLeaveCriticalRegion, kThreading, kImplemented,
                         kHighFrequency);

dword_result_t KeRaiseIrqlToDpcLevel_entry(const ppc_context_t& ctx) {
  EnterTitleDispatch(ctx);
  auto pcr = ctx.GetPCR();
  uint32_t old_irql = pcr->current_irql;

  if (old_irql > 2) {
    XELOGE("KeRaiseIrqlToDpcLevel - old_irql > 2");
  }

  pcr->current_irql = 2;

  return old_irql;
}
DECLARE_XBOXKRNL_EXPORT2(KeRaiseIrqlToDpcLevel, kThreading, kImplemented,
                         kHighFrequency);
void xeKfLowerIrql(PPCContext* ctx, unsigned char new_irql) {
  X_KPCR* kpcr = ctx->TranslateVirtualGPR<X_KPCR*>(ctx->r[13]);

  if (new_irql > kpcr->current_irql) {
    XELOGE("KfLowerIrql : new_irql > kpcr->current_irql!");
  }
  kpcr->current_irql = new_irql;
  if (new_irql < 2) {
    // the called function does a ton of other stuff including changing the
    // irql and interrupt_related
  }
}
// irql is supposed to be per thread afaik...
void KfLowerIrql_entry(dword_t new_irql, const ppc_context_t& ctx) {
  xeKfLowerIrql(ctx, static_cast<unsigned char>(new_irql));
  if (new_irql < 2) {
    LeaveTitleDispatch(ctx);
    RunDeferredDpcs(ctx);
  }
}
DECLARE_XBOXKRNL_EXPORT2(KfLowerIrql, kThreading, kImplemented, kHighFrequency);

unsigned char xeKfRaiseIrql(PPCContext* ctx, unsigned char new_irql) {
  X_KPCR* v1 = ctx->TranslateVirtualGPR<X_KPCR*>(ctx->r[13]);

  uint32_t old_irql = v1->current_irql;
  v1->current_irql = new_irql;

  if (old_irql > (unsigned int)new_irql) {
    XELOGE("KfRaiseIrql - old_irql > new_irql!");
  }
  return old_irql;
}
// used by aurora's nova plugin
// like the other irql related functions, writes to an unknown mmio range (
// 0x7FFF ). The range is indexed by the low 16 bits of the KPCR's pointer (so
// r13)
dword_result_t KfRaiseIrql_entry(dword_t new_irql, const ppc_context_t& ctx) {
  if (new_irql >= 2) {
    EnterTitleDispatch(ctx);
  }
  return xeKfRaiseIrql(ctx, new_irql);
}

DECLARE_XBOXKRNL_EXPORT2(KfRaiseIrql, kThreading, kImplemented, kHighFrequency);

uint32_t xeNtQueueApcThread(uint32_t thread_handle, uint32_t apc_routine,
                            uint32_t apc_routine_context, uint32_t arg1,
                            uint32_t arg2, cpu::ppc::PPCContext* context) {
  auto kernelstate = context->kernel_state;
  auto memory = kernelstate->memory();
  auto thread =
      kernelstate->object_table()->LookupObject<XThread>(thread_handle);

  if (!thread) {
    XELOGE("NtQueueApcThread: Incorrect thread handle! Might cause crash");
    return X_STATUS_INVALID_HANDLE;
  }

  uint32_t apc_ptr = memory->SystemHeapAlloc(XAPC::kSize);
  if (!apc_ptr) {
    return X_STATUS_NO_MEMORY;
  }
  XAPC* apc = context->TranslateVirtual<XAPC*>(apc_ptr);
  xeKeInitializeApc(apc, thread->guest_object(), XAPC::kDummyKernelRoutine, 0,
                    apc_routine, 1 /*user apc mode*/, apc_routine_context);

  if (!xeKeInsertQueueApc(apc, arg1, arg2, 0, context)) {
    memory->SystemHeapFree(apc_ptr);
    return X_STATUS_UNSUCCESSFUL;
  }
  // no-op, just meant to awaken a sleeping alertable thread to process real
  // apcs
  thread->thread()->QueueUserCallback([]() {});
  return X_STATUS_SUCCESS;
}
dword_result_t NtQueueApcThread_entry(dword_t thread_handle,
                                      lpvoid_t apc_routine,
                                      lpvoid_t apc_routine_context,
                                      lpvoid_t arg1, lpvoid_t arg2,
                                      const ppc_context_t& context) {
  return xeNtQueueApcThread(thread_handle, apc_routine, apc_routine_context,
                            arg1, arg2, context);
}

// The APC queue lives in guest memory, so its links are only as trustworthy as
// whatever last wrote them. Unlinking through a bad link writes to an arbitrary
// address, so the pointers are checked against the heap first - LookupHeap and
// QueryProtect answer without dereferencing anything.
static bool IsGuestWritableDword(uint32_t address, PPCContext* ctx) {
  if (!address || (address & 3)) {
    return false;
  }
  auto* heap = ctx->kernel_state->memory()->LookupHeap(address);
  if (!heap) {
    return false;
  }
  uint32_t protect = 0;
  if (!heap->QueryProtect(address, &protect)) {
    return false;
  }
  return (protect & kMemoryProtectWrite) != 0;
}

// An entry is two dwords and may straddle a page boundary, so both halves have
// to be checked.
static bool IsGuestWritableListEntry(uint32_t address, PPCContext* ctx) {
  return IsGuestWritableDword(address, ctx) &&
         IsGuestWritableDword(address + 4, ctx);
}

// A list entry is only safe to unlink when both neighbours point back at it.
static bool IsListEntryUnlinkable(X_LIST_ENTRY* entry, PPCContext* ctx) {
  const uint32_t self = ctx->HostToGuestVirtual(entry);
  const uint32_t front = entry->flink_ptr;
  const uint32_t back = entry->blink_ptr;
  if (!IsGuestWritableListEntry(front, ctx) ||
      !IsGuestWritableListEntry(back, ctx)) {
    return false;
  }
  return util::XeHostList(front, ctx)->blink_ptr == self &&
         util::XeHostList(back, ctx)->flink_ptr == self;
}

X_STATUS xeProcessUserApcs(PPCContext* ctx) {
  if (!ctx) {
    ctx = cpu::ThreadState::Get()->context();
  }
  X_STATUS alert_status = X_STATUS_SUCCESS;
  auto kpcr = ctx->TranslateVirtualGPR<X_KPCR*>(ctx->r[13]);

  auto current_thread = ctx->TranslateVirtual(kpcr->prcb_data.current_thread);

  uint32_t unlocked_irql =
      xeKeKfAcquireSpinLock(ctx, &current_thread->apc_lock);

  auto& user_apc_queue = current_thread->apc_lists[1];

  // use guest stack for temporaries
  uint32_t old_stack_pointer = static_cast<uint32_t>(ctx->r[1]);

  constexpr uint32_t kCallerLeftoverSize = 0x200;
  uint32_t scratch_address = old_stack_pointer - kCallerLeftoverSize - 16;
  ctx->r[1] = scratch_address - 16;

  bool delivered = false;
  while (!user_apc_queue.empty(ctx)) {
    delivered = true;
    uint32_t apc_ptr = user_apc_queue.flink_ptr;

    if (!IsGuestWritableListEntry(apc_ptr, ctx)) {
      XELOGE(
          "xeProcessUserApcs: APC queue head {:08X} is not usable guest "
          "memory; abandoning the queue",
          apc_ptr);
      auto* xthread = XThread::GetCurrentThread();
      const uint32_t kthread_ptr = kpcr->prcb_data.current_thread.m_ptr;
      XELOGE(
          "xeProcessUserApcs: r13 {:08X} -> current_thread {:08X} (type {} "
          "thread_id {:X} apc0 {:08X}/{:08X} apc1 {:08X}/{:08X}); XThread "
          "{:08X} "
          "id {:X} guest_object {:08X} pcr {:08X}",
          static_cast<uint32_t>(ctx->r[13]), kthread_ptr,
          static_cast<uint32_t>(current_thread->header.type),
          static_cast<uint32_t>(current_thread->thread_id),
          current_thread->apc_lists[0].flink_ptr.get(),
          current_thread->apc_lists[0].blink_ptr.get(),
          current_thread->apc_lists[1].flink_ptr.get(),
          current_thread->apc_lists[1].blink_ptr.get(),
          xthread ? xthread->handle() : 0, xthread ? xthread->thread_id() : 0,
          xthread ? xthread->guest_object() : 0,
          xthread ? xthread->pcr_ptr() : 0);
      break;
    }

    XAPC* apc = user_apc_queue.ListEntryObject(
        ctx->TranslateVirtual<X_LIST_ENTRY*>(apc_ptr));

    if (!IsListEntryUnlinkable(&apc->list_entry, ctx)) {
      XELOGE(
          "xeProcessUserApcs: APC {:08X} has inconsistent list links "
          "(flink {:08X}, blink {:08X}); abandoning the queue",
          apc_ptr, apc->list_entry.flink_ptr.get(),
          apc->list_entry.blink_ptr.get());
      break;
    }

    uint8_t* scratch_ptr = ctx->TranslateVirtual(scratch_address);
    xe::store_and_swap<uint32_t>(scratch_ptr + 0, apc->normal_routine);
    xe::store_and_swap<uint32_t>(scratch_ptr + 4, apc->normal_context);
    xe::store_and_swap<uint32_t>(scratch_ptr + 8, apc->arg1);
    xe::store_and_swap<uint32_t>(scratch_ptr + 12, apc->arg2);
    util::XeRemoveEntryList(&apc->list_entry, ctx);
    apc->enqueued = 0;

    xeKeKfReleaseSpinLock(ctx, &current_thread->apc_lock, unlocked_irql);
    alert_status = X_STATUS_USER_APC;
    if (apc->kernel_routine != XAPC::kDummyKernelRoutine) {
      uint64_t kernel_args[] = {
          apc_ptr,
          scratch_address + 0,
          scratch_address + 4,
          scratch_address + 8,
          scratch_address + 12,
      };
      ctx->processor->Execute(ctx->thread_state, apc->kernel_routine,
                              kernel_args, xe::countof(kernel_args));
    } else {
      ctx->kernel_state->memory()->SystemHeapFree(apc_ptr);
    }

    uint32_t normal_routine = xe::load_and_swap<uint32_t>(scratch_ptr + 0);
    uint32_t normal_context = xe::load_and_swap<uint32_t>(scratch_ptr + 4);
    uint32_t arg1 = xe::load_and_swap<uint32_t>(scratch_ptr + 8);
    uint32_t arg2 = xe::load_and_swap<uint32_t>(scratch_ptr + 12);

    if (normal_routine) {
      uint64_t normal_args[] = {normal_context, arg1, arg2};
      ctx->processor->Execute(ctx->thread_state, normal_routine, normal_args,
                              xe::countof(normal_args));
    }

    unlocked_irql = xeKeKfAcquireSpinLock(ctx, &current_thread->apc_lock);
  }

  ctx->r[1] = old_stack_pointer;

  xeKeKfReleaseSpinLock(ctx, &current_thread->apc_lock, unlocked_irql);
  if (delivered) {
    xe::threading::AlertableSleep(std::chrono::milliseconds(0));
  }
  return alert_status;
}

static void YankApcList(PPCContext* ctx, X_KTHREAD* current_thread,
                        unsigned apc_mode, bool rundown) {
  uint32_t unlocked_irql =
      xeKeKfAcquireSpinLock(ctx, &current_thread->apc_lock);

  XAPC* result = nullptr;
  auto& user_apc_queue = current_thread->apc_lists[apc_mode];

  if (user_apc_queue.empty(ctx)) {
    result = nullptr;
  } else {
    result = user_apc_queue.HeadObject(ctx);
    for (auto&& entry : user_apc_queue.IterateForward(ctx)) {
      entry.enqueued = 0;
    }
    util::XeRemoveEntryList(&user_apc_queue, ctx);
  }

  xeKeKfReleaseSpinLock(ctx, &current_thread->apc_lock, unlocked_irql);

  if (rundown && result) {
    XAPC* current_entry = result;
    while (true) {
      XAPC* this_entry = current_entry;
      uint32_t next_entry = this_entry->list_entry.flink_ptr;

      if (this_entry->rundown_routine) {
        uint64_t args[] = {ctx->HostToGuestVirtual(this_entry)};
        kernel_state()->processor()->Execute(ctx->thread_state,
                                             this_entry->rundown_routine, args,
                                             xe::countof(args));
      } else {
        ctx->kernel_state->memory()->SystemHeapFree(
            ctx->HostToGuestVirtual(this_entry));
      }

      if (next_entry == 0) {
        break;
      }
      current_entry = user_apc_queue.ListEntryObject(
          ctx->TranslateVirtual<X_LIST_ENTRY*>(next_entry));
      if (current_entry == result) {
        break;
      }
    }
  }
}

void xeRundownApcs(cpu::ppc::PPCContext* ctx) {
  auto kpcr = ctx->TranslateVirtualGPR<X_KPCR*>(ctx->r[13]);

  auto current_thread = ctx->TranslateVirtual(kpcr->prcb_data.current_thread);
  YankApcList(ctx, current_thread, 1, true);
  YankApcList(ctx, current_thread, 0, false);
}
DECLARE_XBOXKRNL_EXPORT1(NtQueueApcThread, kThreading, kImplemented);
void xeKeInitializeApc(XAPC* apc, uint32_t thread_ptr, uint32_t kernel_routine,
                       uint32_t rundown_routine, uint32_t normal_routine,
                       uint32_t apc_mode, uint32_t normal_context) {
  apc->thread_ptr = thread_ptr;
  apc->kernel_routine = kernel_routine;
  apc->rundown_routine = rundown_routine;
  apc->normal_routine = normal_routine;
  apc->type = 18;
  if (normal_routine) {
    apc->apc_mode = apc_mode;
    apc->normal_context = normal_context;
  } else {
    apc->apc_mode = 0;
    apc->normal_context = 0;
  }
  apc->enqueued = 0;
}
void KeInitializeApc_entry(pointer_t<XAPC> apc, pointer_t<X_KTHREAD> thread_ptr,
                           lpvoid_t kernel_routine, lpvoid_t rundown_routine,
                           lpvoid_t normal_routine, dword_t processor_mode,
                           lpvoid_t normal_context) {
  xeKeInitializeApc(apc, thread_ptr, kernel_routine, rundown_routine,
                    normal_routine, processor_mode, normal_context);
}
DECLARE_XBOXKRNL_EXPORT1(KeInitializeApc, kThreading, kImplemented);

uint32_t xeKeInsertQueueApc(XAPC* apc, uint32_t arg1, uint32_t arg2,
                            uint32_t priority_increment,
                            cpu::ppc::PPCContext* context) {
  uint32_t thread_guest_pointer = apc->thread_ptr;
  if (!thread_guest_pointer) {
    return 0;
  }
  auto target_thread = context->TranslateVirtual<X_KTHREAD*>(apc->thread_ptr);
  auto old_irql = xeKeKfAcquireSpinLock(context, &target_thread->apc_lock);
  uint32_t result;
  if (!target_thread->may_queue_apcs || apc->enqueued) {
    result = 0;
  } else {
    apc->arg1 = arg1;
    apc->arg2 = arg2;

    auto& which_list = target_thread->apc_lists[apc->apc_mode];

    if (apc->normal_routine) {
      which_list.InsertTail(apc, context);
    } else {
      XAPC* insertion_pos = nullptr;
      for (auto&& sub_apc : which_list.IterateForward(context)) {
        insertion_pos = &sub_apc;
        if (sub_apc.normal_routine) {
          break;
        }
      }
      if (!insertion_pos) {
        which_list.InsertHead(apc, context);
      } else {
        util::XeInsertHeadList(insertion_pos->list_entry.blink_ptr,
                               &apc->list_entry, context);
      }
    }

    apc->enqueued = 1;

    /*
        todo: this is incomplete, a ton of other logic happens here, i believe
       for waking the target thread if its alertable
    */
    result = 1;
  }
  xeKeKfReleaseSpinLock(context, &target_thread->apc_lock, old_irql);
  return result;
}

dword_result_t KeInsertQueueApc_entry(pointer_t<XAPC> apc, lpvoid_t arg1,
                                      lpvoid_t arg2, dword_t priority_increment,
                                      const ppc_context_t& context) {
  return xeKeInsertQueueApc(apc, arg1, arg2, priority_increment, context);
}
DECLARE_XBOXKRNL_EXPORT1(KeInsertQueueApc, kThreading, kImplemented);

dword_result_t KeRemoveQueueApc_entry(pointer_t<XAPC> apc,
                                      const ppc_context_t& context) {
  bool result = false;

  uint32_t thread_guest_pointer = apc->thread_ptr;
  if (!thread_guest_pointer) {
    return 0;
  }
  auto target_thread = context->TranslateVirtual<X_KTHREAD*>(apc->thread_ptr);
  auto old_irql = xeKeKfAcquireSpinLock(context, &target_thread->apc_lock);

  if (apc->enqueued) {
    result = true;
    apc->enqueued = 0;
    util::XeRemoveEntryList(&apc->list_entry, context);
    // todo: this is incomplete, there is more logic here in actual kernel
  }
  xeKeKfReleaseSpinLock(context, &target_thread->apc_lock, old_irql);

  return result ? 1 : 0;
}
DECLARE_XBOXKRNL_EXPORT1(KeRemoveQueueApc, kThreading, kImplemented);

dword_result_t KiApcNormalRoutineNop_entry(dword_t unk0 /* output? */,
                                           dword_t unk1 /* 0x13 */) {
  return 0;
}
DECLARE_XBOXKRNL_EXPORT1(KiApcNormalRoutineNop, kThreading, kStub);

void KeInitializeDpc_entry(pointer_t<XDPC> dpc, lpvoid_t routine,
                           lpvoid_t context) {
  dpc->Initialize(routine, context);
}
DECLARE_XBOXKRNL_EXPORT2(KeInitializeDpc, kThreading, kImplemented, kSketchy);

namespace {

constexpr uint32_t kTitleCpuCount = 6;
constexpr uint32_t kNoTitleCpu = UINT32_MAX;

struct alignas(64) TitleCpuLock {
  std::atomic<uint32_t> owner{0};
};

struct QueuedTitleDpc {
  uint32_t address = 0;
  uint32_t cpu = 0;
  std::function<void(PPCContext*)> work;
};

struct TitleDispatchState {
  uint32_t held_cpu = kNoTitleCpu;
  bool in_dpc = false;
  uint32_t dpc_address = 0;
  std::deque<QueuedTitleDpc> deferred;
};

std::array<TitleCpuLock, kTitleCpuCount> title_cpu_locks;
std::atomic<bool> title_dpcs_enabled{false};
std::atomic<bool> title_dpc_worker_stop{false};
std::atomic<bool> title_dpc_worker_busy{false};
std::condition_variable_any title_dpc_ready;
std::deque<QueuedTitleDpc> title_dpc_queue;
std::unordered_set<uint32_t> title_dpcs_inserted;
XHostThread* title_dpc_worker = nullptr;
thread_local TitleDispatchState title_dispatch;

bool AcquireTitleCpu(uint32_t cpu, uint32_t max_tries = UINT32_MAX) {
  constexpr uint32_t kYieldAfter = 64;
  constexpr uint32_t kSleepAfter = 4096;
  const uint32_t self = xe::threading::current_thread_system_id();
  auto& owner = title_cpu_locks[cpu].owner;
  for (uint32_t tries = 0;; ++tries) {
    uint32_t expected = 0;
    if (owner.compare_exchange_weak(expected, self,
                                    std::memory_order_acquire)) {
      title_dispatch.held_cpu = cpu;
      return true;
    }
    if (tries >= max_tries ||
        !title_dpcs_enabled.load(std::memory_order_relaxed)) {
      return false;
    }
    if (tries > kSleepAfter) {
      xe::threading::Sleep(std::chrono::milliseconds(1));
    } else if (tries > kYieldAfter) {
      xe::threading::MaybeYield();
    }
  }
}

void ReleaseTitleCpu() {
  const uint32_t cpu = title_dispatch.held_cpu;
  title_dispatch.held_cpu = kNoTitleCpu;
  uint32_t self = xe::threading::current_thread_system_id();
  title_cpu_locks[cpu].owner.compare_exchange_strong(self, 0,
                                                     std::memory_order_release);
}

uint32_t TitleDpcCpu(const XDPC* dpc, uint32_t current_cpu) {
  return dpc->desired_cpu_number
             ? (dpc->desired_cpu_number - 1) % kTitleCpuCount
             : current_cpu % kTitleCpuCount;
}

void RunTitleDpc(PPCContext* context, const QueuedTitleDpc& queued) {
  if (!AcquireTitleCpu(queued.cpu)) {
    return;
  }
  uint32_t routine = 0;
  uint64_t args[4] = {};
  if (!queued.work) {
    auto* dpc = kernel_memory()->TranslateVirtual<XDPC*>(queued.address);
    auto global_lock = xe::global_critical_region::AcquireDirect();
    if (title_dpcs_inserted.erase(queued.address)) {
      routine = dpc->routine;
      args[0] = queued.address;
      args[1] = dpc->context;
      args[2] = dpc->arg1;
      args[3] = dpc->arg2;
    }
  }
  if (routine || queued.work) {
    auto* kpcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);
    const uint8_t previous_cpu = kpcr->prcb_data.current_cpu;
    kpcr->prcb_data.current_cpu = static_cast<uint8_t>(queued.cpu);
    DPCImpersonationScope dpc_scope{};
    kernel_state()->BeginDPCImpersonation(context, dpc_scope);
    title_dispatch.in_dpc = true;
    title_dispatch.dpc_address = queued.work ? 0 : queued.address;
    xeKeSetCurrentProcessType(X_PROCTYPE_TITLE, context);
    CaptureInterruptedUserCode();
    if (queued.work) {
      queued.work(context);
    } else {
      kernel_state()->processor()->Execute(
          XThread::GetCurrentThread()->thread_state(), routine, args,
          xe::countof(args));
    }
    DeliverInterruptedUserCode();
    xeKeSetCurrentProcessType(X_PROCTYPE_IDLE, context);
    title_dispatch.in_dpc = false;
    title_dispatch.dpc_address = 0;
    kernel_state()->EndDPCImpersonation(context, dpc_scope);
    kpcr->prcb_data.current_cpu = previous_cpu;
  }
  ReleaseTitleCpu();
}

void RunDeferredTitleDpcs(PPCContext* context) {
  auto& deferred = title_dispatch.deferred;
  while (!deferred.empty()) {
    const QueuedTitleDpc queued = deferred.front();
    deferred.pop_front();
    RunTitleDpc(context, queued);
  }
}

std::atomic<uint32_t> title_dpc_worker_generation{0};

void TitleDpcWorker(uint32_t generation) {
  auto global_lock = xe::global_critical_region::AcquireDirect();
  while (!title_dpc_worker_stop && generation == title_dpc_worker_generation) {
    if (title_dpc_queue.empty()) {
      title_dpc_ready.wait(global_lock);
      continue;
    }
    const QueuedTitleDpc queued = title_dpc_queue.front();
    title_dpc_queue.pop_front();
    title_dpc_worker_busy = true;
    global_lock.unlock();
    if (title_dpcs_enabled) {
      auto* context = XThread::GetCurrentThread()->thread_state()->context();
      RunTitleDpc(context, queued);
      RunDeferredTitleDpcs(context);
      xam::CheckXboxOriginalCrash();
    }
    if (generation != title_dpc_worker_generation) {
      return;
    }
    title_dpc_worker_busy = false;
    global_lock.lock();
  }
}

void PostTitleDpc(uint32_t address, uint32_t cpu) {
  title_dpc_queue.push_back({address, cpu, {}});
  title_dpc_ready.notify_one();
}

uint32_t InsertDpc(PPCContext* context, uint32_t address, uint32_t arg1,
                   uint32_t arg2);
std::atomic<uint32_t> dpc_generation{0};

void TitleTimerExpired(uint32_t timer_address, uint32_t address, bool repeats) {
  auto global_lock = xe::global_critical_region::AcquireDirect();
  auto* timer = kernel_memory()->TranslateVirtual<X_KTIMER*>(timer_address);
  timer->header.signal_state = 1;
  if (!repeats) {
    timer->header.inserted = 0;
  }
  if (!address) {
    return;
  }
  const uint64_t time = Clock::QueryGuestSystemTime();
  if (!title_dpcs_enabled) {
    kernel_state()->QueueDispatch([address, time,
                                   generation = dpc_generation.load()]() {
      if (generation != dpc_generation.load()) {
        return;
      }
      InsertDpc(XThread::GetCurrentThread()->thread_state()->context(), address,
                static_cast<uint32_t>(time), static_cast<uint32_t>(time >> 32));
    });
    return;
  }
  if (!title_dpcs_inserted.insert(address).second) {
    return;
  }
  auto* dpc = kernel_memory()->TranslateVirtual<XDPC*>(address);
  dpc->arg1 = static_cast<uint32_t>(time);
  dpc->arg2 = static_cast<uint32_t>(time >> 32);
  PostTitleDpc(address, TitleDpcCpu(dpc, 0));
}

uint32_t InsertTitleDpc(PPCContext* context, uint32_t address, uint32_t arg1,
                        uint32_t arg2) {
  auto* kpcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);
  auto* dpc = kernel_memory()->TranslateVirtual<XDPC*>(address);
  const uint32_t cpu = TitleDpcCpu(dpc, kpcr->prcb_data.current_cpu);
  const bool raised = title_dispatch.held_cpu != kNoTitleCpu;
  {
    auto global_lock = xe::global_critical_region::AcquireDirect();
    if (!title_dpcs_inserted.insert(address).second) {
      return 0;
    }
    dpc->arg1 = arg1;
    dpc->arg2 = arg2;
    if (raised && title_dispatch.held_cpu == cpu) {
      title_dispatch.deferred.push_back({address, cpu});
      return 1;
    }
    if (raised || kpcr->current_irql >= 2) {
      PostTitleDpc(address, cpu);
      return 1;
    }
  }
  RunTitleDpc(context, {address, cpu});
  RunDeferredTitleDpcs(context);
  return 1;
}

struct QueuedDpc {
  uint32_t address = 0;
  uint32_t cpu = 0;
  uint32_t generation = 0;
};

struct DpcDispatchState {
  bool in_dpc = false;
  std::deque<QueuedDpc> deferred;
};

std::array<TitleCpuLock, kTitleCpuCount> dpc_cpu_locks;
std::mutex dpc_queued_mutex;
std::unordered_set<uint32_t> dpcs_queued;
thread_local DpcDispatchState dpc_dispatch;

bool AcquireDpcCpu(const QueuedDpc& queued) {
  constexpr uint32_t kYieldAfter = 64;
  constexpr uint32_t kSleepAfter = 4096;
  const uint32_t self = xe::threading::current_thread_system_id();
  auto& owner = dpc_cpu_locks[queued.cpu].owner;
  for (uint32_t tries = 0;; ++tries) {
    uint32_t expected = 0;
    if (owner.compare_exchange_weak(expected, self,
                                    std::memory_order_acquire)) {
      return true;
    }
    if (dpc_generation.load(std::memory_order_relaxed) != queued.generation) {
      return false;
    }
    if (tries > kSleepAfter) {
      xe::threading::Sleep(std::chrono::milliseconds(1));
    } else if (tries > kYieldAfter) {
      xe::threading::MaybeYield();
    }
  }
}

void ReleaseDpcCpu(uint32_t cpu) {
  uint32_t self = xe::threading::current_thread_system_id();
  dpc_cpu_locks[cpu].owner.compare_exchange_strong(self, 0,
                                                   std::memory_order_release);
}

void RunDpc(PPCContext* context, const QueuedDpc& queued) {
  if (!AcquireDpcCpu(queued)) {
    return;
  }
  uint32_t routine = 0;
  uint64_t args[4] = {};
  {
    std::lock_guard<std::mutex> lock(dpc_queued_mutex);
    if (dpc_generation.load() == queued.generation &&
        dpcs_queued.erase(queued.address)) {
      auto* dpc = kernel_memory()->TranslateVirtual<XDPC*>(queued.address);
      routine = dpc->routine;
      args[0] = queued.address;
      args[1] = dpc->context;
      args[2] = dpc->arg1;
      args[3] = dpc->arg2;
    }
  }
  if (routine) {
    auto* kpcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);
    const uint8_t previous_cpu = kpcr->prcb_data.current_cpu;
    kpcr->prcb_data.current_cpu = static_cast<uint8_t>(queued.cpu);
    DPCImpersonationScope dpc_scope{};
    kernel_state()->BeginDPCImpersonation(context, dpc_scope);
    dpc_dispatch.in_dpc = true;
    kernel_state()->processor()->Execute(
        XThread::GetCurrentThread()->thread_state(), routine, args,
        xe::countof(args));
    dpc_dispatch.in_dpc = false;
    kernel_state()->EndDPCImpersonation(context, dpc_scope);
    kpcr->prcb_data.current_cpu = previous_cpu;
  }
  ReleaseDpcCpu(queued.cpu);
}

uint32_t InsertDpc(PPCContext* context, uint32_t address, uint32_t arg1,
                   uint32_t arg2) {
  auto* kpcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);
  auto* dpc = kernel_memory()->TranslateVirtual<XDPC*>(address);
  const uint32_t cpu = TitleDpcCpu(dpc, kpcr->prcb_data.current_cpu);
  const uint32_t generation = dpc_generation.load();
  {
    std::lock_guard<std::mutex> lock(dpc_queued_mutex);
    if (!dpcs_queued.insert(address).second) {
      return 0;
    }
    dpc->arg1 = arg1;
    dpc->arg2 = arg2;
  }
  dpc_dispatch.deferred.push_back({address, cpu, generation});
  RunDeferredDpcs(context);
  return 1;
}

}  // namespace

void RunDeferredDpcs(PPCContext* context) {
  auto& deferred = dpc_dispatch.deferred;
  if (deferred.empty() || dpc_dispatch.in_dpc) {
    return;
  }
  auto* kpcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);
  while (!deferred.empty() && kpcr->current_irql < 2) {
    const QueuedDpc queued = deferred.front();
    deferred.pop_front();
    RunDpc(context, queued);
  }
}

void ResetDpcs() {
  std::lock_guard<std::mutex> lock(dpc_queued_mutex);
  ++dpc_generation;
  dpcs_queued.clear();
  for (auto& cpu_lock : dpc_cpu_locks) {
    cpu_lock.owner = 0;
  }
}

bool TitleDpcsRunning() {
  return title_dpcs_enabled.load(std::memory_order_relaxed);
}

void PostTitleWork(std::function<void(PPCContext*)> work) {
  auto global_lock = xe::global_critical_region::AcquireDirect();
  if (!title_dpcs_enabled) {
    return;
  }
  title_dpc_queue.push_back({0, 0, std::move(work)});
  title_dpc_ready.notify_one();
}

void EnterTitleDispatch(PPCContext* context) {
  if (!TitleDpcsRunning() || title_dispatch.held_cpu != kNoTitleCpu) {
    return;
  }
  auto* kpcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);
  AcquireTitleCpu(kpcr->prcb_data.current_cpu % kTitleCpuCount);
}

void LeaveTitleDispatch(PPCContext* context) {
  if (title_dispatch.held_cpu == kNoTitleCpu || title_dispatch.in_dpc) {
    return;
  }
  DeliverInterruptedUserCode();
  ReleaseTitleCpu();
  RunDeferredTitleDpcs(context);
}

TitleCpuScope::TitleCpuScope(uint32_t cpu) {
  entered_ = TitleDpcsRunning() && title_dispatch.held_cpu == kNoTitleCpu &&
             AcquireTitleCpu(cpu % kTitleCpuCount);
}

TitleCpuScope::~TitleCpuScope() {
  if (entered_) {
    ReleaseTitleCpu();
  }
}

TitleInterruptScope::TitleInterruptScope(PPCContext* context, uint32_t cpu)
    : context_(context) {
  constexpr uint32_t kGpuInterruptTries = 4096;
  if (!TitleDpcsRunning() || title_dispatch.held_cpu != kNoTitleCpu ||
      !AcquireTitleCpu(cpu % kTitleCpuCount, kGpuInterruptTries)) {
    return;
  }
  entered_ = true;
  title_dispatch.in_dpc = true;
  CaptureInterruptedUserCode();
}

TitleInterruptScope::~TitleInterruptScope() {
  if (!entered_) {
    return;
  }
  title_dispatch.in_dpc = false;
  LeaveTitleDispatch(context_);
}

void StartTitleDpcs(KernelState* kernel_state) {
  xam::ResetXboxOriginalCrashCheck();
  {
    auto global_lock = xe::global_critical_region::AcquireDirect();
    title_dpc_queue.clear();
    title_dpcs_inserted.clear();
  }
  for (auto& lock : title_cpu_locks) {
    lock.owner = 0;
  }
  ResetInterruptedUserCode();
  if (title_dpc_worker && title_dpc_worker_busy) {
    auto global_lock = xe::global_critical_region::AcquireDirect();
    ++title_dpc_worker_generation;
    title_dpc_ready.notify_all();
    title_dpc_worker->Release();
    title_dpc_worker = nullptr;
    title_dpc_worker_busy = false;
  }
  if (!title_dpc_worker) {
    title_dpc_worker_stop = false;
    title_dpc_worker = new XHostThread(
        kernel_state, 128 * 1024, 0,
        [generation = title_dpc_worker_generation.load()]() {
          TitleDpcWorker(generation);
          return 0;
        },
        kernel_state->GetSystemProcess());
    title_dpc_worker->set_name("Title DPCs");
    title_dpc_worker->Create();
  }
  title_dpcs_enabled = true;
}

void StopTitleDpcs() {
  constexpr uint64_t kStopTimeoutMs = 250;
  if (!title_dpcs_enabled.exchange(false)) {
    return;
  }
  const uint64_t deadline = Clock::QueryHostUptimeMillis() + kStopTimeoutMs;
  while (title_dpc_worker_busy) {
    if (Clock::QueryHostUptimeMillis() >= deadline) {
      XELOGE("Title DPCs: one is still running as the title ends");
      break;
    }
    xe::threading::Sleep(std::chrono::milliseconds(1));
  }
}

void ShutdownTitleDpcs() {
  StopTitleDpcs();
  if (!title_dpc_worker) {
    return;
  }
  {
    auto global_lock = xe::global_critical_region::AcquireDirect();
    title_dpc_worker_stop = true;
    title_dpc_ready.notify_all();
  }
  title_dpc_worker->Wait(0, 0, 0, nullptr);
  title_dpc_worker->Release();
  title_dpc_worker = nullptr;
}

dword_result_t KeInsertQueueDpc_entry(pointer_t<XDPC> dpc, dword_t arg1,
                                      dword_t arg2) {
  if (TitleDpcsRunning()) {
    return InsertTitleDpc(
        XThread::GetCurrentThread()->thread_state()->context(),
        dpc.guest_address(), arg1, arg2);
  }
  return InsertDpc(XThread::GetCurrentThread()->thread_state()->context(),
                   dpc.guest_address(), arg1, arg2);
}
DECLARE_XBOXKRNL_EXPORT2(KeInsertQueueDpc, kThreading, kImplemented, kSketchy);

dword_result_t KeRemoveQueueDpc_entry(pointer_t<XDPC> dpc) {
  if (TitleDpcsRunning()) {
    auto global_lock = xe::global_critical_region::AcquireDirect();
    return title_dpcs_inserted.erase(dpc.guest_address()) ? 1 : 0;
  }
  std::lock_guard<std::mutex> lock(dpc_queued_mutex);
  return dpcs_queued.erase(dpc.guest_address()) ? 1 : 0;
}
DECLARE_XBOXKRNL_EXPORT1(KeRemoveQueueDpc, kThreading, kImplemented);

// https://github.com/Cxbx-Reloaded/Cxbx-Reloaded/blob/51e4dfcaacfdbd1a9692272931a436371492f72d/import/OpenXDK/include/xboxkrnl/xboxkrnl.h#L1372
struct X_ERWLOCK {
  be<int32_t> lock_count;              // 0x0
  be<uint32_t> writers_waiting_count;  // 0x4
  be<uint32_t> readers_waiting_count;  // 0x8
  be<uint32_t> readers_entry_count;    // 0xC
  X_KEVENT writer_event;               // 0x10
  X_KSEMAPHORE reader_semaphore;       // 0x20
  X_KSPINLOCK spin_lock;               // 0x34
};
static_assert_size(X_ERWLOCK, 0x38);

void ExInitializeReadWriteLock_entry(pointer_t<X_ERWLOCK> lock_ptr) {
  lock_ptr->lock_count = -1;
  lock_ptr->writers_waiting_count = 0;
  lock_ptr->readers_waiting_count = 0;
  lock_ptr->readers_entry_count = 0;
  KeInitializeEvent_entry(&lock_ptr->writer_event, 1, 0);
  KeInitializeSemaphore_entry(&lock_ptr->reader_semaphore, 0, 0x7FFFFFFF);
  lock_ptr->spin_lock.prcb_of_owner = 0;
}
DECLARE_XBOXKRNL_EXPORT1(ExInitializeReadWriteLock, kThreading, kImplemented);

void ExAcquireReadWriteLockExclusive_entry(pointer_t<X_ERWLOCK> lock_ptr,
                                           const ppc_context_t& ppc_context) {
  auto old_irql = xeKeKfAcquireSpinLock(ppc_context, &lock_ptr->spin_lock);

  int32_t lock_count = ++lock_ptr->lock_count;
  if (!lock_count) {
    xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
    return;
  }

  lock_ptr->writers_waiting_count++;

  xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
  xeKeWaitForSingleObject(&lock_ptr->writer_event, 7, 0, 0, nullptr);
}
DECLARE_XBOXKRNL_EXPORT2(ExAcquireReadWriteLockExclusive, kThreading,
                         kImplemented, kBlocking);

dword_result_t ExTryToAcquireReadWriteLockExclusive_entry(
    pointer_t<X_ERWLOCK> lock_ptr, const ppc_context_t& ppc_context) {
  auto old_irql = xeKeKfAcquireSpinLock(ppc_context, &lock_ptr->spin_lock);

  uint32_t result;
  if (lock_ptr->lock_count < 0) {
    lock_ptr->lock_count = 0;
    result = 1;
  } else {
    result = 0;
  }

  xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
  return result;
}
DECLARE_XBOXKRNL_EXPORT1(ExTryToAcquireReadWriteLockExclusive, kThreading,
                         kImplemented);

void ExAcquireReadWriteLockShared_entry(pointer_t<X_ERWLOCK> lock_ptr,
                                        const ppc_context_t& ppc_context) {
  auto old_irql = xeKeKfAcquireSpinLock(ppc_context, &lock_ptr->spin_lock);

  int32_t lock_count = ++lock_ptr->lock_count;
  if (!lock_count ||
      (lock_ptr->readers_entry_count && !lock_ptr->writers_waiting_count)) {
    lock_ptr->readers_entry_count++;
    xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
    return;
  }

  lock_ptr->readers_waiting_count++;

  xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
  xeKeWaitForSingleObject(&lock_ptr->reader_semaphore, 7, 0, 0, nullptr);
}
DECLARE_XBOXKRNL_EXPORT2(ExAcquireReadWriteLockShared, kThreading, kImplemented,
                         kBlocking);

dword_result_t ExTryToAcquireReadWriteLockShared_entry(
    pointer_t<X_ERWLOCK> lock_ptr, const ppc_context_t& ppc_context) {
  auto old_irql = xeKeKfAcquireSpinLock(ppc_context, &lock_ptr->spin_lock);

  uint32_t result;
  if (lock_ptr->lock_count < 0 ||
      (lock_ptr->readers_entry_count && !lock_ptr->writers_waiting_count)) {
    lock_ptr->lock_count++;
    lock_ptr->readers_entry_count++;
    result = 1;
  } else {
    result = 0;
  }

  xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
  return result;
}
DECLARE_XBOXKRNL_EXPORT1(ExTryToAcquireReadWriteLockShared, kThreading,
                         kImplemented);

void ExReleaseReadWriteLock_entry(pointer_t<X_ERWLOCK> lock_ptr,
                                  const ppc_context_t& ppc_context) {
  auto old_irql = xeKeKfAcquireSpinLock(ppc_context, &lock_ptr->spin_lock);

  int32_t lock_count = --lock_ptr->lock_count;

  if (lock_count < 0) {
    lock_ptr->readers_entry_count = 0;
    xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
    return;
  }

  if (!lock_ptr->readers_entry_count) {
    auto readers_waiting_count = lock_ptr->readers_waiting_count;
    if (readers_waiting_count) {
      lock_ptr->readers_waiting_count = 0;
      lock_ptr->readers_entry_count = readers_waiting_count;
      xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
      xeKeReleaseSemaphore(&lock_ptr->reader_semaphore, 1,
                           readers_waiting_count, 0);
      return;
    }
  } else if (--lock_ptr->readers_entry_count) {
    xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
    return;
  }

  lock_ptr->writers_waiting_count--;
  xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
  xeKeSetEvent(&lock_ptr->writer_event, 1, 0);
}
DECLARE_XBOXKRNL_EXPORT1(ExReleaseReadWriteLock, kThreading, kImplemented);

// NOTE: This function is very commonly inlined, and probably won't be called!
pointer_result_t InterlockedPushEntrySList_entry(
    pointer_t<X_SLIST_HEADER> plist_ptr, pointer_t<X_SINGLE_LIST_ENTRY> entry) {
  assert_not_null(plist_ptr);
  assert_not_null(entry);

  alignas(8) X_SLIST_HEADER old_hdr = *plist_ptr;
  alignas(8) X_SLIST_HEADER new_hdr = {{0}, 0, 0};
  uint32_t old_head = 0;
  do {
    old_hdr = *plist_ptr;
    new_hdr.depth = old_hdr.depth + 1;
    new_hdr.sequence = old_hdr.sequence + 1;

    old_head = old_hdr.next.next;
    entry->next = old_hdr.next.next;
    new_hdr.next.next = entry.guest_address();
  } while (
      !xe::atomic_cas(*(uint64_t*)(&old_hdr), *(uint64_t*)(&new_hdr),
                      reinterpret_cast<uint64_t*>(plist_ptr.host_address())));

  return old_head;
}
DECLARE_XBOXKRNL_EXPORT2(InterlockedPushEntrySList, kThreading, kImplemented,
                         kHighFrequency);

pointer_result_t InterlockedPopEntrySList_entry(
    pointer_t<X_SLIST_HEADER> plist_ptr) {
  assert_not_null(plist_ptr);

  uint32_t popped = 0;
  alignas(8) X_SLIST_HEADER old_hdr = {{0}, 0, 0};
  alignas(8) X_SLIST_HEADER new_hdr = {{0}, 0, 0};
  do {
    old_hdr = *plist_ptr;
    auto next = kernel_memory()->TranslateVirtual<X_SINGLE_LIST_ENTRY*>(
        old_hdr.next.next);
    if (!old_hdr.next.next) {
      return 0;
    }
    popped = old_hdr.next.next;

    new_hdr.depth = old_hdr.depth - 1;
    new_hdr.next.next = next->next;
    new_hdr.sequence = old_hdr.sequence;
  } while (
      !xe::atomic_cas(*(uint64_t*)(&old_hdr), *(uint64_t*)(&new_hdr),
                      reinterpret_cast<uint64_t*>(plist_ptr.host_address())));

  return popped;
}
DECLARE_XBOXKRNL_EXPORT2(InterlockedPopEntrySList, kThreading, kImplemented,
                         kHighFrequency);

pointer_result_t InterlockedFlushSList_entry(
    pointer_t<X_SLIST_HEADER> plist_ptr) {
  assert_not_null(plist_ptr);

  alignas(8) X_SLIST_HEADER old_hdr = *plist_ptr;
  alignas(8) X_SLIST_HEADER new_hdr = {{0}, 0, 0};
  uint32_t first = 0;
  do {
    old_hdr = *plist_ptr;
    first = old_hdr.next.next;
    new_hdr.next.next = 0;
    new_hdr.depth = 0;
    new_hdr.sequence = 0;
  } while (
      !xe::atomic_cas(*(uint64_t*)(&old_hdr), *(uint64_t*)(&new_hdr),
                      reinterpret_cast<uint64_t*>(plist_ptr.host_address())));

  return first;
}
DECLARE_XBOXKRNL_EXPORT1(InterlockedFlushSList, kThreading, kImplemented);

dword_result_t KeSetPriorityThread_entry(pointer_t<X_KTHREAD> thread_ptr,
                                         dword_t new_priority,
                                         const ppc_context_t& context) {
  if (!thread_ptr) {
    XELOGE("{}: Invalid thread_ptr.", __func__);
    return 0;
  }

  if (thread_ptr->header.type != ThreadObject) {
    XELOGW("{}: Invalid object type: {}", __func__,
           static_cast<uint8_t>(thread_ptr->header.type));
  }

  X_KPRCB* prcb = context->TranslateVirtual(thread_ptr->a_prcb_ptr);
  const uint32_t old_irql = xeKeKfAcquireSpinLock(context, &prcb->spin_lock);
  const uint8_t old_priority = thread_ptr->priority;

  auto thread_ref = XObject::GetNativeObject<XThread>(kernel_state(),
                                                      thread_ptr, ThreadObject);

  if (!thread_ref) {
    XELOGW("{}: Missing native thread: {}", __func__,
           static_cast<uint8_t>(thread_ptr->header.type));
  } else {
    thread_ref->SetPriority(new_priority);
  }

  xeKeKfReleaseSpinLock(context, &prcb->spin_lock, old_irql);
  return old_priority;
}
DECLARE_XBOXKRNL_EXPORT1(KeSetPriorityThread, kThreading, kImplemented);

void xeKeInitializeTimerEx(X_KTIMER* timer, uint32_t type, uint32_t proctype,
                           PPCContext* context) {
  xenia_assert(proctype < 3);
  xenia_assert(type == 0 || type == 1);
  // other fields are unmodified, they must carry through multiple calls of
  // initialize
  timer->header.process_type = proctype;
  timer->header.inserted = 0;
  timer->header.type =
      type ? TimerSynchronizationObject : TimerNotificationObject;
  timer->header.signal_state = 0;
  if (timer->header.wait_list.flink_ptr == kXObjSignature) {
    if (auto native =
            XObject::GetNativeObject<XTimer>(context->kernel_state, timer)) {
      native->Cancel();
    }
  } else {
    util::XeInitializeListHead(&timer->header.wait_list, context);
  }
  timer->due_time = 0;
  timer->period = 0;
}

void KeInitializeTimerEx_entry(pointer_t<X_KTIMER> timer, dword_t type,
                               dword_t proctype, const ppc_context_t& context) {
  xeKeInitializeTimerEx(timer, type, proctype & 0xFF, context);
}
DECLARE_XBOXKRNL_EXPORT1(KeInitializeTimerEx, kThreading, kImplemented);

dword_result_t KeSetTimerEx_entry(pointer_t<X_KTIMER> timer, qword_t due_time,
                                  dword_t period_ms, pointer_t<XDPC> dpc) {
  auto native = XObject::GetNativeObject<XTimer>(kernel_state(), timer);
  if (!native) {
    return 0;
  }
  native->Cancel();
  const uint32_t was_set = timer->header.inserted;
  const bool rearmed_by_own_dpc =
      dpc && title_dispatch.dpc_address == dpc.guest_address() &&
      timer->dpc == dpc.guest_address() && timer->header.signal_state;
  timer->header.inserted = 1;
  timer->header.signal_state = 0;
  timer->due_time = static_cast<uint64_t>(due_time);
  timer->period = static_cast<uint32_t>(period_ms);
  timer->dpc = dpc.guest_address();
  native->SetTimer(
      static_cast<int64_t>(static_cast<uint64_t>(due_time)), period_ms,
      [timer_address = timer.guest_address(), address = dpc.guest_address(),
       repeats = period_ms != 0]() {
        TitleTimerExpired(timer_address, address, repeats);
      },
      rearmed_by_own_dpc);
  return was_set;
}
DECLARE_XBOXKRNL_EXPORT1(KeSetTimerEx, kThreading, kImplemented);

dword_result_t KeSetTimer_entry(pointer_t<X_KTIMER> timer, qword_t due_time,
                                pointer_t<XDPC> dpc) {
  return KeSetTimerEx_entry(timer, due_time, 0, dpc);
}
DECLARE_XBOXKRNL_EXPORT1(KeSetTimer, kThreading, kImplemented);

dword_result_t KeCancelTimer_entry(pointer_t<X_KTIMER> timer) {
  const uint32_t was_set = timer->header.inserted;
  if (was_set) {
    if (auto native = XObject::GetNativeObject<XTimer>(kernel_state(), timer)) {
      native->Cancel();
    }
  }
  timer->header.inserted = 0;
  return was_set;
}
DECLARE_XBOXKRNL_EXPORT1(KeCancelTimer, kThreading, kImplemented);

}  // namespace xboxkrnl
}  // namespace kernel
}  // namespace xe

DECLARE_XBOXKRNL_EMPTY_REGISTER_EXPORTS(Threading);
