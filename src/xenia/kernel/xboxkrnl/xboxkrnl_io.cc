/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <atomic>

#include "xenia/base/logging.h"
#include "xenia/base/stall_meter.h"
#include "xenia/cpu/processor.h"
#include "xenia/kernel/info/file.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_private.h"
#include "xenia/kernel/xevent.h"
#include "xenia/kernel/xfile.h"
#include "xenia/kernel/xiocompletion.h"
#include "xenia/kernel/xsymboliclink.h"
#include "xenia/kernel/xthread.h"
#include "xenia/vfs/device.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace xboxkrnl {

struct CreateOptions {
  // https://processhacker.sourceforge.io/doc/ntioapi_8h.html
  static constexpr uint32_t FILE_DIRECTORY_FILE = 0x00000001;
  // Optimization - files access will be sequential, not random.
  static constexpr uint32_t FILE_SEQUENTIAL_ONLY = 0x00000004;
  static constexpr uint32_t FILE_NO_INTERMEDIATE_BUFFERING = 0x00000008;
  static constexpr uint32_t FILE_SYNCHRONOUS_IO_ALERT = 0x00000010;
  static constexpr uint32_t FILE_SYNCHRONOUS_IO_NONALERT = 0x00000020;
  static constexpr uint32_t FILE_NON_DIRECTORY_FILE = 0x00000040;
  // Optimization - file access will be random, not sequential.
  static constexpr uint32_t FILE_RANDOM_ACCESS = 0x00000800;
};

dword_result_t NtCreateFile_entry(lpdword_t handle_out, dword_t desired_access,
                                  pointer_t<X_OBJECT_ATTRIBUTES> object_attrs,
                                  pointer_t<X_IO_STATUS_BLOCK> io_status_block,
                                  lpqword_t allocation_size_ptr,
                                  dword_t file_attributes, dword_t share_access,
                                  dword_t creation_disposition,
                                  dword_t create_options) {
  uint64_t allocation_size = 0;  // is this correct???
  if (allocation_size_ptr) {
    allocation_size = *allocation_size_ptr;
  }

  if (!object_attrs) {
    // ..? Some games do this. This parameter is not optional.
    return X_STATUS_INVALID_PARAMETER;
  }
  assert_not_null(handle_out);

  auto object_name =
      kernel_memory()->TranslateVirtual<X_ANSI_STRING*>(object_attrs->name_ptr);

  vfs::Entry* root_entry = nullptr;

  // Compute path, possibly attrs relative.
  auto target_path = std::string(StripDosDevicesPrefix(
      util::TranslateAnsiPath(kernel_memory(), object_name)));

  // Enforce that the path is ASCII.
  if (!IsValidPath(target_path, false)) {
    return X_STATUS_OBJECT_NAME_INVALID;
  }

  if (object_attrs->root_directory != 0xFFFFFFFD &&  // ObDosDevices
      object_attrs->root_directory != 0) {
    auto root_file = kernel_state()->object_table()->LookupObject<XFile>(
        object_attrs->root_directory);
    assert_not_null(root_file);
    assert_true(root_file->type() == XObject::Type::File);

    root_entry = root_file->entry();
  }

  // The dashboard's My Games tiles draw a package's title image; open the
  // title's box art in its place when there is one.
  if (!root_entry &&
      creation_disposition == uint32_t(vfs::FileDisposition::kOpen)) {
    const std::string box_art = xam::DashboardTitleImageRedirect(target_path);
    if (!box_art.empty()) {
      target_path = box_art;
    }
    // Our online channel packages (the Social channel's Nexia.Social.xzp),
    // served from the hub.
    const std::string channel = xam::DashChannelPackageRedirect(target_path);
    if (!channel.empty()) {
      target_path = channel;
    }
  } else if (root_entry &&
             xe::utf8::lower_ascii(target_path).ends_with(".png")) {
    XELOGW("[boxart] '{}' opened under a directory handle - not redirected",
           target_path);
  }

  // Attempt open (or create).
  vfs::File* vfs_file;
  vfs::FileAction file_action;
  X_STATUS result = kernel_state()->file_system()->OpenFile(
      root_entry, target_path,
      vfs::FileDisposition((uint32_t)creation_disposition), desired_access,
      (create_options & CreateOptions::FILE_DIRECTORY_FILE) != 0,
      (create_options & CreateOptions::FILE_NON_DIRECTORY_FILE) != 0, &vfs_file,
      &file_action);
  object_ref<XFile> file = nullptr;

  X_HANDLE handle = X_INVALID_HANDLE_VALUE;
  if (XSUCCEEDED(result)) {
    // If true, desired_access SYNCHRONIZE flag must be set.
    bool synchronous =
        (create_options & CreateOptions::FILE_SYNCHRONOUS_IO_ALERT) ||
        (create_options & CreateOptions::FILE_SYNCHRONOUS_IO_NONALERT);
    bool allow_buffering =
        !(create_options & CreateOptions::FILE_NO_INTERMEDIATE_BUFFERING);
    file = object_ref<XFile>(
        new XFile(kernel_state(), vfs_file, synchronous, allow_buffering));

    // Handle ref is incremented, so return that.
    handle = file->handle();
  }

  if (io_status_block) {
    io_status_block->status = result;
    io_status_block->information = (uint32_t)file_action;
  }

  *handle_out = handle;

  return result;
}
DECLARE_XBOXKRNL_EXPORT1(NtCreateFile, kFileSystem, kImplemented);

dword_result_t IoCreateFile_entry(lpdword_t handle_out, dword_t desired_access,
                                  pointer_t<X_OBJECT_ATTRIBUTES> object_attrs,
                                  pointer_t<X_IO_STATUS_BLOCK> io_status_block,
                                  lpqword_t allocation_size_ptr,
                                  dword_t file_attributes, dword_t share_access,
                                  dword_t creation_disposition,
                                  dword_t create_options, dword_t options) {
  constexpr uint32_t kOpenTargetDirectory = 0x4;
  constexpr uint32_t kObDosDevices = 0xFFFFFFFD;
  if (!(options & kOpenTargetDirectory)) {
    return NtCreateFile_entry(handle_out, desired_access, object_attrs,
                              io_status_block, allocation_size_ptr,
                              file_attributes, share_access,
                              creation_disposition, create_options);
  }
  if (!object_attrs || !handle_out) {
    return X_STATUS_INVALID_PARAMETER;
  }
  *handle_out = 0;

  auto object_name =
      kernel_memory()->TranslateVirtual<X_ANSI_STRING*>(object_attrs->name_ptr);
  const auto target_path = std::string(StripDosDevicesPrefix(
      util::TranslateAnsiPath(kernel_memory(), object_name)));
  if (!IsValidPath(target_path, false)) {
    return X_STATUS_OBJECT_NAME_INVALID;
  }

  vfs::Entry* root_entry = nullptr;
  if (object_attrs->root_directory &&
      object_attrs->root_directory != kObDosDevices) {
    auto root_file = kernel_state()->object_table()->LookupObject<XFile>(
        object_attrs->root_directory);
    if (!root_file) {
      return X_STATUS_INVALID_HANDLE;
    }
    root_entry = root_file->entry();
  }

  vfs::File* folder = nullptr;
  vfs::FileAction action = vfs::FileAction::kDoesNotExist;
  X_STATUS result = kernel_state()->file_system()->OpenFile(
      root_entry, xe::utf8::find_base_guest_path(target_path),
      vfs::FileDisposition::kOpen, desired_access, true, false, &folder,
      &action);
  if (result == X_STATUS_OBJECT_NAME_NOT_FOUND ||
      result == X_STATUS_NO_SUCH_FILE) {
    result = X_STATUS_OBJECT_PATH_NOT_FOUND;
  }
  if (XSUCCEEDED(result)) {
    action = folder->entry()->GetChild(
                 xe::utf8::find_name_from_guest_path(target_path))
                 ? vfs::FileAction::kExists
                 : vfs::FileAction::kDoesNotExist;
    const bool synchronous =
        (create_options & (CreateOptions::FILE_SYNCHRONOUS_IO_ALERT |
                           CreateOptions::FILE_SYNCHRONOUS_IO_NONALERT)) != 0;
    const bool allow_buffering =
        !(create_options & CreateOptions::FILE_NO_INTERMEDIATE_BUFFERING);
    auto file = object_ref<XFile>(
        new XFile(kernel_state(), folder, synchronous, allow_buffering));
    *handle_out = file->handle();
  }
  if (io_status_block) {
    io_status_block->status = result;
    io_status_block->information =
        XSUCCEEDED(result) ? static_cast<uint32_t>(action) : 0;
  }
  return result;
}
DECLARE_XBOXKRNL_EXPORT1(IoCreateFile, kFileSystem, kImplemented);

static bool NeedsByteOffset(const XFile& file, bool has_byte_offset) {
  return !has_byte_offset && !file.is_synchronous() &&
         kernel_state()->title_id() == kXefuID;
}

dword_result_t NtOpenFile_entry(
    lpdword_t handle_out, dword_t desired_access,
    pointer_t<X_OBJECT_ATTRIBUTES> object_attributes,
    pointer_t<X_IO_STATUS_BLOCK> io_status_block, dword_t share_access,
    dword_t open_options) {
  return NtCreateFile_entry(
      handle_out, desired_access, object_attributes, io_status_block, nullptr,
      0, share_access, static_cast<uint32_t>(xe::vfs::FileDisposition::kOpen),
      open_options);
}
DECLARE_XBOXKRNL_EXPORT1(NtOpenFile, kFileSystem, kImplemented);

static void QueueIoCompletion(uint32_t apc_routine, uint32_t apc_context,
                              uint32_t io_status_block) {
  constexpr uint32_t kMaxInlineDepth = 16;
  static thread_local uint32_t inline_depth = 0;
  auto thread = XThread::GetCurrentThread();
  if (!(apc_routine & 1) && kernel_state()->title_id() == kXefuID &&
      inline_depth < kMaxInlineDepth) {
    uint64_t args[] = {apc_context, io_status_block, 0};
    ++inline_depth;
    kernel_state()->processor()->Execute(thread->thread_state(), apc_routine,
                                         args, xe::countof(args));
    --inline_depth;
    return;
  }
  thread->EnqueueApc(apc_routine & ~1u, apc_context, io_status_block, 0);
}

static void SetRequestRegisters(cpu::ppc::PPCContext* context) {
  static std::atomic<uint32_t> request_count{0x10000};
  context->r[0] = 0;
  context->r[4] = 0;
  context->r[5] = 0;
  context->r[6] = ++request_count;
}

dword_result_t NtReadFile_entry(dword_t file_handle, dword_t event_handle,
                                lpvoid_t apc_routine_ptr, lpvoid_t apc_context,
                                pointer_t<X_IO_STATUS_BLOCK> io_status_block,
                                lpvoid_t buffer, dword_t buffer_length,
                                lpqword_t byte_offset_ptr,
                                const ppc_context_t& context) {
  X_STATUS result = X_STATUS_SUCCESS;

  bool signal_event = false;
  bool pending = false;
  auto ev = kernel_state()->object_table()->LookupObject<XEvent>(event_handle);
  if (event_handle && !ev) {
    result = X_STATUS_INVALID_HANDLE;
  }

  auto file = kernel_state()->object_table()->LookupObject<XFile>(file_handle);
  if (!file) {
    result = X_STATUS_INVALID_HANDLE;
  } else if (XSUCCEEDED(result) && NeedsByteOffset(*file, !!byte_offset_ptr)) {
    result = X_STATUS_INVALID_PARAMETER;
  }

  if (XSUCCEEDED(result)) {
    if (true || file->is_synchronous()) {
      // Synchronous.
      uint32_t bytes_read = 0;
      result = file->Read(
          buffer.guest_address(), buffer_length,
          byte_offset_ptr ? static_cast<uint64_t>(*byte_offset_ptr) : -1,
          &bytes_read, apc_context, true, &pending);

      if (io_status_block) {
        io_status_block->status = result;
        io_status_block->information = bytes_read;
      }

      if (kernel_state()->title_id() == kXefuID) {
        XELOGI("[disc] {:.3f} s read '{}' at {:X} size {:X}, got {:X}{}",
               stall_meter::NowMicros() / 1000000.0, file->entry()->name(),
               byte_offset_ptr ? static_cast<uint64_t>(*byte_offset_ptr) : 0,
               uint32_t(buffer_length), bytes_read,
               apc_context ? " ahead" : "");
      }

      // Queue the APC callback. It must be delivered via the APC mechanism even
      // though were are completing immediately.
      // Low bit probably means do not queue to IO ports.
      if ((uint32_t)apc_routine_ptr & ~1) {
        if (apc_context && result == X_STATUS_SUCCESS) {
          QueueIoCompletion(apc_routine_ptr, apc_context, io_status_block);
        }
      }

      // LOAD-BEARING: an async handle gets PENDING even though the read has
      // completed. Guest code branches on it - issue, see PENDING, wait on the
      // event or APC - and SUCCESS sends it down the other path. The canary
      // merge narrowed this to queued devices and unbuffered files, and Gears
      // of War's disc loader then parsed a buffer it had not waited for.
      if (!file->is_synchronous() && result != X_STATUS_END_OF_FILE) {
        result = X_STATUS_PENDING;
      }

      // Mark that we should signal the event now. We do this after
      // we have written the info out.
      signal_event = true;

      if (XSUCCEEDED(result)) {
        if (auto patch = kernel_state()->xmp_volume_patch()) {
          auto host_buf =
              kernel_memory()->TranslateVirtual(buffer.guest_address());
          patch->OnFileRead(file->entry()->name(), host_buf, buffer_length,
                            buffer.guest_address());
        }
      }
    } else {
      // TODO(benvanik): async.

      // X_STATUS_PENDING if not returning immediately.
      // XFile is waitable and signalled after each async req completes.
      // reset the input event (->Reset())
      /*xeNtReadFileState* call_state = new xeNtReadFileState();
      XAsyncRequest* request = new XAsyncRequest(
      state, file,
      (XAsyncRequest::CompletionCallback)xeNtReadFileCompleted,
      call_state);*/
      // result = file->Read(buffer.guest_address(), buffer_length, byte_offset,
      //                     request);
      if (io_status_block) {
        io_status_block->status = X_STATUS_PENDING;
        io_status_block->information = 0;
      }

      result = X_STATUS_PENDING;
    }
  }

  if (XFAILED(result) && io_status_block) {
    io_status_block->status = result;
    io_status_block->information = 0;
  }

  if (ev && signal_event) {
    ev->Set(0, false);
  }

  if (signal_event) {
    SetRequestRegisters(context);
  }

  return pending ? X_STATUS_PENDING : result;
}
DECLARE_XBOXKRNL_EXPORT2(NtReadFile, kFileSystem, kImplemented, kHighFrequency);

dword_result_t NtReadFileScatter_entry(
    dword_t file_handle, dword_t event_handle, lpvoid_t apc_routine_ptr,
    lpvoid_t apc_context, pointer_t<X_IO_STATUS_BLOCK> io_status_block,
    lpdword_t segment_array, dword_t length, lpqword_t byte_offset_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;

  bool signal_event = false;
  bool pending = false;
  auto ev = kernel_state()->object_table()->LookupObject<XEvent>(event_handle);
  if (event_handle && !ev) {
    result = X_STATUS_INVALID_HANDLE;
  }

  auto file = kernel_state()->object_table()->LookupObject<XFile>(file_handle);
  if (!file) {
    result = X_STATUS_INVALID_HANDLE;
  }

  if (XSUCCEEDED(result)) {
    if (true || file->is_synchronous()) {
      // Synchronous.
      uint32_t bytes_read = 0;
      result = file->ReadScatter(
          segment_array.guest_address(), length,
          byte_offset_ptr ? static_cast<uint64_t>(*byte_offset_ptr) : -1,
          &bytes_read, apc_context, &pending);
      if (io_status_block) {
        io_status_block->status = result;
        io_status_block->information = bytes_read;
      }

      // Queue the APC callback. It must be delivered via the APC mechanism even
      // though were are completing immediately.
      // Low bit probably means do not queue to IO ports.
      if ((uint32_t)apc_routine_ptr & ~1) {
        if (apc_context) {
          QueueIoCompletion(apc_routine_ptr, apc_context, io_status_block);
        }
      }

      // LOAD-BEARING, as in NtReadFile: an async handle gets PENDING.
      if (!file->is_synchronous()) {
        result = X_STATUS_PENDING;
      }

      // Mark that we should signal the event now. We do this after
      // we have written the info out.
      signal_event = true;
    } else {
      // TODO(benvanik): async.

      // TODO: On Windows it might be worth trying to use Win32 ReadFileScatter
      // here instead of handling it ourselves

      // X_STATUS_PENDING if not returning immediately.
      // XFile is waitable and signalled after each async req completes.
      // reset the input event (->Reset())
      /*xeNtReadFileState* call_state = new xeNtReadFileState();
      XAsyncRequest* request = new XAsyncRequest(
      state, file,
      (XAsyncRequest::CompletionCallback)xeNtReadFileCompleted,
      call_state);*/
      // result = file->Read(buffer.guest_address(), buffer_length, byte_offset,
      //                     request);
      if (io_status_block) {
        io_status_block->status = X_STATUS_PENDING;
        io_status_block->information = 0;
      }

      result = X_STATUS_PENDING;
    }
  }

  if (XFAILED(result) && io_status_block && !signal_event) {
    io_status_block->status = result;
    io_status_block->information = 0;
  }

  if (ev && signal_event) {
    ev->Set(0, false);
  }

  return pending ? X_STATUS_PENDING : result;
}
DECLARE_XBOXKRNL_EXPORT1(NtReadFileScatter, kFileSystem, kImplemented);

dword_result_t NtWriteFile_entry(dword_t file_handle, dword_t event_handle,
                                 function_t apc_routine, lpvoid_t apc_context,
                                 pointer_t<X_IO_STATUS_BLOCK> io_status_block,
                                 lpvoid_t buffer, dword_t buffer_length,
                                 lpqword_t byte_offset_ptr,
                                 const ppc_context_t& context) {
  X_STATUS result = X_STATUS_SUCCESS;

  // Grab event to signal.
  bool signal_event = false;
  bool pending = false;
  auto ev = kernel_state()->object_table()->LookupObject<XEvent>(event_handle);
  if (event_handle && !ev) {
    result = X_STATUS_INVALID_HANDLE;
  }

  // Grab file.
  auto file = kernel_state()->object_table()->LookupObject<XFile>(file_handle);
  if (!file) {
    result = X_STATUS_INVALID_HANDLE;
  } else if (XSUCCEEDED(result) && NeedsByteOffset(*file, !!byte_offset_ptr)) {
    result = X_STATUS_INVALID_PARAMETER;
  }

  // Execute write.
  if (XSUCCEEDED(result)) {
    // TODO(benvanik): async path.
    if (true || file->is_synchronous()) {
      // Synchronous request.
      uint32_t bytes_written = 0;
      result = file->Write(
          buffer.guest_address(), buffer_length,
          byte_offset_ptr ? static_cast<uint64_t>(*byte_offset_ptr) : -1,
          &bytes_written, apc_context, &pending);

      if (io_status_block) {
        io_status_block->status = result;
        io_status_block->information = static_cast<uint32_t>(bytes_written);
      }

      // Queue the APC callback. It must be delivered via the APC mechanism even
      // though were are completing immediately.
      // Low bit probably means do not queue to IO ports.
      if ((uint32_t)apc_routine & ~1) {
        if (apc_context) {
          QueueIoCompletion(apc_routine, apc_context, io_status_block);
        }
      }

      // LOAD-BEARING, as in NtReadFile: an async handle gets PENDING. This is
      // the one whose loss broke saving ("Your save device is unavailable").
      if (!file->is_synchronous()) {
        result = X_STATUS_PENDING;
      }

      // Mark that we should signal the event now. We do this after
      // we have written the info out.
      signal_event = true;

      if (XSUCCEEDED(result)) {
        if (auto patch = kernel_state()->xmp_volume_patch()) {
          auto host_buf =
              kernel_memory()->TranslateVirtual(buffer.guest_address());
          patch->OnFileWrite(file->entry()->name(), host_buf, buffer_length,
                             buffer.guest_address());
        }
      }
    } else {
      // X_STATUS_PENDING if not returning immediately.
      result = X_STATUS_PENDING;

      if (io_status_block) {
        io_status_block->status = X_STATUS_PENDING;
        io_status_block->information = 0;
      }
    }
  }

  if (XFAILED(result) && io_status_block) {
    io_status_block->status = result;
    io_status_block->information = 0;
  }

  if (ev && signal_event) {
    ev->Set(0, false);
  }

  if (signal_event) {
    SetRequestRegisters(context);
  }

  return pending ? X_STATUS_PENDING : result;
}
DECLARE_XBOXKRNL_EXPORT1(NtWriteFile, kFileSystem, kImplemented);

dword_result_t NtWriteFileGather_entry(
    dword_t file_handle, dword_t event_handle, lpvoid_t apc_routine_ptr,
    lpvoid_t apc_context, pointer_t<X_IO_STATUS_BLOCK> io_status_block,
    lpdword_t segment_array, dword_t length, lpqword_t byte_offset_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto ev = kernel_state()->object_table()->LookupObject<XEvent>(event_handle);

  if (event_handle && !ev) {
    result = X_STATUS_INVALID_HANDLE;
  }

  auto file = kernel_state()->object_table()->LookupObject<XFile>(file_handle);

  if (!file) {
    result = X_STATUS_INVALID_HANDLE;
  }

  if (XFAILED(result)) {
    if (io_status_block) {
      io_status_block->status = result;
      io_status_block->information = 0;
    }

    return result;
  }

  uint32_t bytes_written = 0;
  result = file->WriteGather(
      segment_array.guest_address(), length,
      byte_offset_ptr ? static_cast<uint64_t>(*byte_offset_ptr) : -1,
      &bytes_written, apc_context);

  if (io_status_block) {
    io_status_block->status = result;
    io_status_block->information = XSUCCEEDED(result) ? bytes_written : 0;
  }

  if ((uint32_t)apc_routine_ptr & ~1) {
    if (apc_context) {
      QueueIoCompletion(apc_routine_ptr, apc_context, io_status_block);
    }
  }

  if (ev) {
    ev->Set(0, false);
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT1(NtWriteFileGather, kFileSystem, kImplemented);

dword_result_t NtCreateIoCompletion_entry(
    lpdword_t out_handle, dword_t desired_access,
    pointer_t<X_OBJECT_ATTRIBUTES> object_attribs,
    dword_t num_concurrent_threads) {
  auto completion =
      object_ref<XIOCompletion>(new XIOCompletion(kernel_state()));
  if (out_handle) {
    *out_handle = completion->handle();
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtCreateIoCompletion, kFileSystem, kImplemented);

dword_result_t NtSetIoCompletion_entry(dword_t handle, dword_t key_context,
                                       dword_t apc_context,
                                       dword_t completion_status,
                                       dword_t num_bytes) {
  auto port =
      kernel_state()->object_table()->LookupObject<XIOCompletion>(handle);
  if (!port) {
    return X_STATUS_INVALID_HANDLE;
  }

  XIOCompletion::IONotification notification;
  notification.key_context = key_context;
  notification.apc_context = apc_context;
  notification.num_bytes = num_bytes;
  notification.status = completion_status;

  port->QueueNotification(notification);
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT2(NtSetIoCompletion, kFileSystem, kImplemented,
                         kHighFrequency);

// Dequeues a packet from the completion port.
dword_result_t NtRemoveIoCompletion_entry(
    dword_t handle, lpdword_t key_context, lpdword_t apc_context,
    pointer_t<X_IO_STATUS_BLOCK> io_status_block, lpqword_t timeout) {
  X_STATUS status = X_STATUS_SUCCESS;
  uint32_t info = 0;

  auto port =
      kernel_state()->object_table()->LookupObject<XIOCompletion>(handle);
  if (!port) {
    return X_STATUS_INVALID_HANDLE;
  }

  uint64_t timeout_ticks = timeout ? static_cast<uint64_t>(*timeout) : 0;
  XIOCompletion::IONotification notification;
  if (port->WaitForNotification(timeout ? &timeout_ticks : nullptr,
                                &notification)) {
    if (key_context) {
      *key_context = notification.key_context;
    }
    if (apc_context) {
      *apc_context = notification.apc_context;
    }

    if (io_status_block) {
      io_status_block->status = notification.status;
      io_status_block->information = notification.num_bytes;
    }
  } else {
    status = X_STATUS_TIMEOUT;
  }

  return status;
}
DECLARE_XBOXKRNL_EXPORT2(NtRemoveIoCompletion, kFileSystem, kImplemented,
                         kHighFrequency);

dword_result_t NtCancelIoFile_entry(dword_t handle) {
  auto file = kernel_state()->object_table()->LookupObject<XFile>(handle);
  if (!file) {
    return X_STATUS_INVALID_HANDLE;
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtCancelIoFile, kFileSystem, kStub);

dword_result_t NtQueryFullAttributesFile_entry(
    pointer_t<X_OBJECT_ATTRIBUTES> obj_attribs,
    pointer_t<X_FILE_NETWORK_OPEN_INFORMATION> file_info) {
  auto object_name =
      kernel_memory()->TranslateVirtual<X_ANSI_STRING*>(obj_attribs->name_ptr);

  object_ref<XFile> root_file;
  if (obj_attribs->root_directory != 0xFFFFFFFD &&  // ObDosDevices
      obj_attribs->root_directory != 0) {
    root_file = kernel_state()->object_table()->LookupObject<XFile>(
        obj_attribs->root_directory);
    assert_not_null(root_file);
    assert_true(root_file->type() == XObject::Type::File);
    assert_always();
  }

  auto target_path = std::string(StripDosDevicesPrefix(
      util::TranslateAnsiPath(kernel_memory(), object_name)));

  // Enforce that the path is ASCII.
  if (!IsValidPath(target_path, false)) {
    return X_STATUS_OBJECT_NAME_INVALID;
  }

  // Resolve the file using the virtual file system.
  auto entry = kernel_state()->file_system()->ResolvePath(target_path);
  if (entry) {
    // Found.
    entry->update();
    file_info->creation_time = entry->create_timestamp();
    file_info->last_access_time = entry->access_timestamp();
    file_info->last_write_time = entry->write_timestamp();
    file_info->change_time = entry->write_timestamp();
    file_info->allocation_size = entry->allocation_size();
    file_info->end_of_file = entry->size();
    file_info->attributes = entry->attributes();

    return X_STATUS_SUCCESS;
  }

  auto folder_path = xe::utf8::find_base_guest_path(target_path);

  if (!folder_path.empty() &&
      !kernel_state()->file_system()->ResolvePath(folder_path)) {
    return X_STATUS_OBJECT_PATH_NOT_FOUND;
  }

  return X_STATUS_OBJECT_NAME_NOT_FOUND;
}
DECLARE_XBOXKRNL_EXPORT1(NtQueryFullAttributesFile, kFileSystem, kImplemented);

dword_result_t NtQueryDirectoryFile_entry(
    dword_t file_handle, dword_t event_handle, function_t apc_routine,
    lpvoid_t apc_context, pointer_t<X_IO_STATUS_BLOCK> io_status_block,
    pointer_t<X_FILE_DIRECTORY_INFORMATION> file_info_ptr, dword_t length,
    pointer_t<X_ANSI_STRING> file_name, dword_t restart_scan) {
  if (length < 72) {
    return X_STATUS_INFO_LENGTH_MISMATCH;
  }

  X_STATUS result = X_STATUS_UNSUCCESSFUL;
  uint32_t info = 0;

  auto file = kernel_state()->object_table()->LookupObject<XFile>(file_handle);
  auto name = util::TranslateAnsiPath(kernel_memory(), file_name);

  // Enforce that the path is ASCII.
  if (!IsValidPath(name, true)) {
    return X_STATUS_INVALID_PARAMETER;
  }

  if (file) {
    X_FILE_DIRECTORY_INFORMATION dir_info = {0};
    result =
        file->QueryDirectory(file_info_ptr, length, name, restart_scan != 0);
    if (XSUCCEEDED(result)) {
      info = length;
    }
  } else {
    result = X_STATUS_NO_SUCH_FILE;
  }

  if (XFAILED(result)) {
    info = 0;
  }

  if (io_status_block) {
    io_status_block->status = result;
    io_status_block->information = info;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT1(NtQueryDirectoryFile, kFileSystem, kImplemented);

dword_result_t NtFlushBuffersFile_entry(
    dword_t file_handle, pointer_t<X_IO_STATUS_BLOCK> io_status_block_ptr) {
  auto result = X_STATUS_SUCCESS;

  if (io_status_block_ptr) {
    io_status_block_ptr->status = result;
    io_status_block_ptr->information = 0;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT1(NtFlushBuffersFile, kFileSystem, kStub);

// https://docs.microsoft.com/en-us/windows/win32/devnotes/ntopensymboliclinkobject
dword_result_t NtOpenSymbolicLinkObject_entry(
    lpdword_t handle_out, pointer_t<X_OBJECT_ATTRIBUTES> object_attrs) {
  if (!object_attrs) {
    return X_STATUS_INVALID_PARAMETER;
  }
  assert_not_null(handle_out);

  assert_true(object_attrs->attributes == 64);  // case insensitive

  auto object_name =
      kernel_memory()->TranslateVirtual<X_ANSI_STRING*>(object_attrs->name_ptr);

  auto target_path = std::string(StripDosDevicesPrefix(
      util::TranslateAnsiPath(kernel_memory(), object_name)));

  // Enforce that the path is ASCII.
  if (!IsValidPath(target_path, false)) {
    return X_STATUS_OBJECT_NAME_INVALID;
  }

  if (object_attrs->root_directory != 0) {
    assert_always();
  }

  std::string link_path;
  if (!kernel_state()->file_system()->FindSymbolicLink(target_path,
                                                       link_path)) {
    return X_STATUS_OBJECT_NAME_NOT_FOUND;
  }

  object_ref<XSymbolicLink> symlink(new XSymbolicLink(kernel_state()));
  symlink->Initialize(target_path, link_path);

  *handle_out = symlink->handle();

  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtOpenSymbolicLinkObject, kFileSystem, kImplemented);

// https://docs.microsoft.com/en-us/windows/win32/devnotes/ntquerysymboliclinkobject
dword_result_t NtQuerySymbolicLinkObject_entry(dword_t handle,
                                               pointer_t<X_ANSI_STRING> target,
                                               lpdword_t returned_length_ptr) {
  auto symlink =
      kernel_state()->object_table()->LookupObject<XSymbolicLink>(handle);
  if (!symlink) {
    return X_STATUS_NO_SUCH_FILE;
  }
  const auto length = static_cast<uint32_t>(symlink->target().size());
  if (returned_length_ptr) {
    *returned_length_ptr = length;
  }
  if (length > target->maximum_length) {
    return X_STATUS_BUFFER_TOO_SMALL;
  }
  if (length > 0) {
    auto target_buf = kernel_memory()->TranslateVirtual(target->pointer);
    std::memcpy(target_buf, symlink->target().c_str(), length);
  }
  target->length = static_cast<uint16_t>(length);
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtQuerySymbolicLinkObject, kFileSystem, kImplemented);

dword_result_t FscGetCacheElementCount_entry(dword_t r3) { return 0; }
DECLARE_XBOXKRNL_EXPORT1(FscGetCacheElementCount, kFileSystem, kStub);

dword_result_t FscSetCacheElementCount_entry(dword_t unk_0, dword_t unk_1) {
  // unk_0 = 0
  // unk_1 looks like a count? in what units? 256 is a common value
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(FscSetCacheElementCount, kFileSystem, kStub);

struct X_DRIVE_GEOMETRY {
  xe::be<uint32_t> sector_count;
  xe::be<uint32_t> sector_size;
};
static_assert_size(X_DRIVE_GEOMETRY, 0x8);

struct X_PARTITION_INFO {
  xe::be<uint64_t> unk;
  xe::be<uint64_t> total_size;
};
static_assert_size(X_PARTITION_INFO, 0x10);

// todo: this should fill in the io status block and queue the apc
dword_result_t NtDeviceIoControlFile_entry(
    dword_t handle, dword_t event_handle, dword_t apc_routine,
    dword_t apc_context, pointer_t<X_IO_STATUS_BLOCK> io_status_block,
    dword_t io_control_code, lpvoid_t input_buffer, dword_t input_buffer_len,
    lpvoid_t output_buffer, dword_t output_buffer_len) {
  // Called by XMountUtilityDrive cache-mounting code
  // (checks if the returned values look valid, values below seem to pass the
  // checks)
  constexpr uint32_t cache_size = 0xFF000;

  if (io_control_code == X_IOCTL_DISK_GET_DRIVE_GEOMETRY) {
    if (output_buffer_len < sizeof(X_DRIVE_GEOMETRY)) {
      assert_always();
      return X_STATUS_BUFFER_TOO_SMALL;
    }
    auto buffer = output_buffer.as<X_DRIVE_GEOMETRY*>();
    buffer->sector_count = cache_size / 0x200;
    buffer->sector_size = 0x200;  // 0x200, 0x1000, 0x4000
  } else if (io_control_code == X_IOCTL_DISK_GET_PARTITION_INFO) {
    if (output_buffer_len < sizeof(X_PARTITION_INFO)) {
      assert_always();
      return X_STATUS_BUFFER_TOO_SMALL;
    }
    auto buffer = output_buffer.as<X_PARTITION_INFO*>();
    buffer->unk = 0;
    buffer->total_size = cache_size;
  } else if (io_control_code == X_IOCTL_CDROM_AUTHENTICATE_DISC &&
             kernel_state()->title_id() == kXefuID) {
    return X_STATUS_SUCCESS;
  } else {
    XELOGD("NtDeviceIoControlFile(0x{:X}) - unhandled IOCTL!",
           uint32_t(io_control_code));
    assert_always();
    return X_STATUS_INVALID_PARAMETER;
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtDeviceIoControlFile, kFileSystem, kStub);

dword_result_t StfsCreateDevice_entry(lpvoid_t params, dword_t params_size) {
  constexpr uint32_t kParamsSize = 0x58;
  return params_size == kParamsSize ? X_STATUS_SUCCESS
                                    : X_STATUS_INVALID_PARAMETER;
}
DECLARE_XBOXKRNL_EXPORT1(StfsCreateDevice, kFileSystem, kStub);

dword_result_t StfsControlDevice_entry(lpvoid_t device, dword_t control_code,
                                       lpvoid_t buffer) {
  constexpr uint32_t kLastControlCode = 4;
  return control_code <= kLastControlCode ? X_STATUS_SUCCESS
                                          : X_STATUS_INVALID_DEVICE_REQUEST;
}
DECLARE_XBOXKRNL_EXPORT1(StfsControlDevice, kFileSystem, kStub);

dword_result_t IoDismountVolume_entry(lpvoid_t device_object) {
  return device_object ? X_STATUS_SUCCESS : X_STATUS_INVALID_PARAMETER;
}
DECLARE_XBOXKRNL_EXPORT1(IoDismountVolume, kFileSystem, kStub);

// device_extension_size = additional bytes of data (aligned up to 8 byte
// granularity) that will be allocated at the tail of the resulting device
// object. although it is allocated at the tail, it is accessed through a
// pointer at offset 0x18 so in theory a guest could be unaware that its a
// single allocation device_name is optional, extra_device_object_attributes
// gets assigned to the attributes field of the OBJECT_ATTRIBUTES used for
// ObCreateObject

// todo: need device guest object struct + host object for device
struct X_DRIVER_OBJECT {
  xe::be<uint32_t> driver_start_io_ptr;
  xe::be<uint32_t> driver_delete_device_ptr;
  xe::be<uint32_t> driver_dismount_volume_ptr;
  xe::be<uint32_t> major_function_ptr[11];
};
static_assert_size(X_DRIVER_OBJECT, 0x38);

struct X_KDEVICE_QUEUE {
  xe::be<uint16_t> type;                  // 0x0 sz:0x2
  xe::be<uint8_t> padding;                // 0x2 sz:0x1
  xe::be<uint8_t> busy;                   // 0x3 sz:0x1
  xe::be<uint32_t> lock;                  // 0x4 sz:0x4
  xe::be<X_LIST_ENTRY> device_list_head;  // 0x8 sz:0x8
};
static_assert_size(X_KDEVICE_QUEUE, 0x10);

struct X_KDEVICE_QUEUE_ENTRY {
  X_LIST_ENTRY device_list_entry;  // 0x0 sz:0x2
  xe::be<uint32_t> sort_key;       // 0x8 sz:0x4
  xe::be<uint8_t> inserted;        // 0xC sz:0x1
};
static_assert_size(X_KDEVICE_QUEUE_ENTRY, 0x10);

struct X_IRP_ASYNC_PARAM {
  xe::be<uint32_t> user_apc_routine_ptr;  // 0x0 sz:0x4
  xe::be<uint32_t> user_apc_context_ptr;  // 0x4 sz:0x4
};
static_assert_size(X_IRP_ASYNC_PARAM, 0x8);

union X_UNION_IRP_OVERLAY {
  X_IRP_ASYNC_PARAM asynchronous_parameters;
  xe::be<int64_t> allocation_size;
};

struct X_IRP_OVERLAY {
  union {
    X_KDEVICE_QUEUE_ENTRY device_queue_entry;  // 0x0 sz:0x10
    X_LIST_ENTRY device_list_entry;            // 0x0 sz:0x8
    xe::be<uint32_t> driver_context_ptr[4];    // 0x0 sz:0x10
  };
  xe::be<uint32_t> locked_buffer_length;    // 0x10 sz:0x4
  TypedGuestPointer<X_KTHREAD> thread_ptr;  // 0x14 sz:0x4
  X_LIST_ENTRY list_entry;                  // 0x18 sz:0x8
  union {
    xe::be<uint32_t>
        current_stack_location_ptr;  // 0x20 sz:0x4, X_IO_STACK_LOCATION -> 0x24
    xe::be<uint32_t> packet_type;    // 0x20 sz:0x4
  };
  xe::be<uint32_t>
      original_file_object_ptr;  // 0x24 sz:0x4, X_FILE_OBJECT -> 0x68
};
static_assert_size(X_IRP_OVERLAY, 0x28);

union X_IRP_TAIL {
  X_IRP_OVERLAY overlay;                // 0x0 sz:0x28
  xe::be<XAPC> apc;                     // 0x0 sz:0x28
  xe::be<uint32_t> completion_key_ptr;  // 0x0 sz:0x4
};

struct X_IRP {
  xe::be<uint16_t> type;                               // 0x0 sz:0x2
  xe::be<uint16_t> size;                               // 0x2 sz:0x2
  xe::be<uint32_t> flags;                              // 0x4 sz:0x4
  X_LIST_ENTRY thread_list_entry;                      // 0x8 sz:0x8
  X_IO_STATUS_BLOCK io_status;                         // 0x10 sz:0x8
  xe::be<uint8_t> stack_count;                         // 0x18 sz:0x1
  xe::be<uint8_t> current_location;                    // 0x19 sz:0x1
  xe::be<uint8_t> pending_returned;                    // 0x1A sz:0x1
  xe::be<uint8_t> cancel;                              // 0x1B sz:0x1
  xe::be<uint32_t> user_buffer_ptr;                    // 0x1C sz:0x4
  TypedGuestPointer<X_IO_STATUS_BLOCK> user_iosb_ptr;  // 0x20 sz:0x4
  TypedGuestPointer<X_KEVENT> user_event_ptr;          // 0x24 sz:0x4
  X_UNION_IRP_OVERLAY overlay;                         // 0x28 sz:0x8
  X_IRP_TAIL tail;                                     // 0x30 sz:0x28
  xe::be<uint32_t> cancel_routine_ptr;                 // 0x58 sz:0x4
};
static_assert_size(X_IRP, 0x60);

struct X_DEVICE_OBJECT {
  xe::be<uint16_t> type;                                      // 0x0 sz:0x2
  xe::be<uint16_t> device_extension_size;                     // 0x2 sz:0x2
  xe::be<uint32_t> reference_count;                           // 0x4 sz:0x4
  TypedGuestPointer<X_DRIVER_OBJECT> drive_object_ptr;        // 0x8 sz:0x4
  TypedGuestPointer<X_DEVICE_OBJECT> mounted_or_self_device;  // 0xC sz:0x4
  TypedGuestPointer<X_IRP> current_irp_ptr;                   // 0x10 sz:0x4
  xe::be<uint32_t> flags;                                     // 0x14 sz:0x4
  xe::be<uint32_t> device_extension_ptr;                      // 0x18 sz:0x4
  xe::be<uint8_t> device_type;                                // 0x1C sz:0x1
  xe::be<uint8_t> start_io_flags;                             // 0x1D sz:0x1
  xe::be<uint8_t> stack_size;                                 // 0x1E sz:0x1
  xe::be<uint8_t> delete_pending;                             // 0x1F sz:0x1
  xe::be<uint32_t> sector_size;  // 0x20 sz:0x4, set by XamRamDriveCreate
  xe::be<uint32_t>
      alignment;  // 0x24 sz:0x4, NtQueryInformationFile called to verify
  xe::be<X_KDEVICE_QUEUE> device_queue;  // 0x28 sz:0x10
  xe::be<X_KEVENT> device_lock;          // 0x38 sz:0x10
  xe::be<uint32_t> start_io_count;       // 0x48 sz:0x4
  xe::be<uint32_t> start_io_key;         // 0x4C sz:0x4
};
static_assert_size(X_DEVICE_OBJECT, 0x50);

dword_result_t IoCreateDevice_entry(pointer_t<X_DRIVER_OBJECT> driver_object,
                                    dword_t device_extension_size,
                                    pointer_t<X_ANSI_STRING> device_name,
                                    dword_t device_type,
                                    dword_t extra_device_object_attributes,
                                    lpdword_t device_object,
                                    const ppc_context_t& ctx) {
  // Called from XMountUtilityDrive XAM-task code
  // We'll alloc some scratch space for it so it doesn't cause any exceptions
  auto kernel_mem = ctx->kernel_state->memory();

  uint32_t required_size =
      sizeof(X_DEVICE_OBJECT) + xe::align<uint32_t>(device_extension_size, 8);

  auto out_guest = kernel_mem->SystemHeapAlloc(required_size);

  auto out = kernel_mem->TranslateVirtual<X_DEVICE_OBJECT*>(out_guest);

  memset(out, 0, required_size);

  out->type = 3;  // maybe device object's Ob type?

  // this stores the total object size, without alignment!
  out->device_extension_size = device_extension_size + sizeof(X_DEVICE_OBJECT);

  // from 17559
  if (device_type == 7 || device_type == 58 || device_type == 62 ||
      device_type == 45 || device_type == 2 || device_type == 60 ||
      device_type == 61 || device_type == 36 || device_type == 64 ||
      device_type == 65 || device_type == 66 || device_type == 67 ||
      device_type == 68 || device_type == 69 || device_type == 70 ||
      device_type == 72 || device_type == 73) {
    out->mounted_or_self_device = 0;
  } else {
    out->mounted_or_self_device = static_cast<uint32_t>(out_guest);
  }
  out->device_type = static_cast<uint8_t>(device_type);

  uint32_t flags_field_value = 16;
  if (device_name) {
    flags_field_value |= 8;
  }
  out->stack_size = 1;
  out->flags = flags_field_value;
  if (device_extension_size != 0) {
    // pointer to device specific data
    // XMountUtilityDrive writes some kind of header here
    out->device_extension_ptr = out_guest + 80;
  }

  out->drive_object_ptr = static_cast<uint32_t>(driver_object);

  *device_object = static_cast<uint32_t>(out_guest);
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(IoCreateDevice, kFileSystem, kStub);

// supposed to invoke a callback on the driver object! its some sort of
// destructor function intended to be called for all devices created from the
// driver
void IoDeleteDevice_entry(pointer_t<X_DEVICE_OBJECT> device_ptr,
                          const ppc_context_t& ctx) {
  if (device_ptr) {
    auto kernel_mem = ctx->kernel_state->memory();
    kernel_mem->SystemHeapFree(device_ptr);
  }
}

DECLARE_XBOXKRNL_EXPORT1(IoDeleteDevice, kFileSystem, kStub);

// IoDismountVolumeByFileHandle (ord 0x3C). On a real 360 this tears down the
// mounted volume backing a file handle so the DVD can be re-read. MW3's
// map-load path calls it (after XFileFsDeviceInformation) to remount+re-read
// content; unimplemented, it was an "undefined extern" and the game's IO
// handler (0x824D721C) then fired XamShowDirtyDiscErrorUI. Our disc is a host
// folder that is always present, so there is nothing to dismount -- succeed so
// the subsequent re-open reads the map fastfile normally.
dword_result_t IoDismountVolumeByFileHandle_entry(dword_t file_handle) {
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(IoDismountVolumeByFileHandle, kFileSystem, kStub);

}  // namespace xboxkrnl
}  // namespace kernel
}  // namespace xe

DECLARE_XBOXKRNL_EMPTY_REGISTER_EXPORTS(Io);
