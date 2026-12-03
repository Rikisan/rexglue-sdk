/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

// Disable warnings about unused parameters for kernel functions
#pragma GCC diagnostic ignored "-Wunused-parameter"

#include <atomic>

#include <rex/filesystem/device.h>
#include <rex/kernel/xboxkrnl/ob.h>
#include <rex/kernel/xboxkrnl/private.h>
#include <rex/logging.h>
#include <rex/memory.h>
#include <rex/hook.h>
#include <rex/types.h>
#include <rex/system/info/file.h>
#include <rex/system/kernel_state.h>
#include <rex/system/util/string_utils.h>
#include <rex/system/xevent.h>
#include <rex/system/xfile.h>
#include <rex/system/xiocompletion.h>
#include <rex/system/xsymboliclink.h>
#include <rex/system/xthread.h>
#include <rex/system/xtypes.h>
#include <rex/thread/mutex.h>

namespace rex::kernel::xboxkrnl {
using namespace rex::system;

struct CreateOptions {
  // https://processhacker.sourceforge.io/doc/ntioapi_8h.html
  static const uint32_t FILE_DIRECTORY_FILE = 0x00000001;
  // Optimization - files access will be sequential, not random.
  static const uint32_t FILE_SEQUENTIAL_ONLY = 0x00000004;
  static const uint32_t FILE_NO_INTERMEDIATE_BUFFERING = 0x00000008;
  static const uint32_t FILE_SYNCHRONOUS_IO_ALERT = 0x00000010;
  static const uint32_t FILE_SYNCHRONOUS_IO_NONALERT = 0x00000020;
  static const uint32_t FILE_NON_DIRECTORY_FILE = 0x00000040;
  // Optimization - file access will be random, not sequential.
  static const uint32_t FILE_RANDOM_ACCESS = 0x00000800;
};

// The file position is marked -1. A synchronous handle uses it without an offset or with
// FILE_USE_FILE_POINTER_POSITION (-2). A write given FILE_WRITE_TO_END_OF_FILE (-1) appends at
// XFile::kEndOfFile. Any other negative offset is invalid.
static X_STATUS ResolveByteOffset(XFile* file, const mapped_u64& byte_offset_ptr, bool is_write,
                                  uint64_t* out_byte_offset) {
  *out_byte_offset = uint64_t(-1);
  if (!byte_offset_ptr) {
    // Without a byte offset only a synchronous handle uses its file position;
    // an asynchronous one fails, as on NT (xenia-edge 90f47ed85).
    return file->is_synchronous() ? X_STATUS_SUCCESS : X_STATUS_INVALID_PARAMETER;
  }
  int64_t byte_offset = int64_t(static_cast<uint64_t>(*byte_offset_ptr));
  if (byte_offset == -2 && file->is_synchronous()) {
    return X_STATUS_SUCCESS;
  }
  if (byte_offset == -1 && is_write) {
    *out_byte_offset = XFile::kEndOfFile;
    return X_STATUS_SUCCESS;
  }
  if (byte_offset < 0) {
    return X_STATUS_INVALID_PARAMETER;
  }
  *out_byte_offset = uint64_t(byte_offset);
  return X_STATUS_SUCCESS;
}

static bool IsValidPath(const std::string_view s, bool is_pattern) {
  // TODO(gibbed): validate path components individually
  bool got_asterisk = false;
  for (const auto& c : s) {
    if (c <= 31 || c >= 127) {
      return false;
    }
    if (got_asterisk) {
      // * must be followed by a . (*.)
      //
      // 4D530819 has a bug in its game code where it attempts to
      // FindFirstFile() with filters of "Game:\\*_X3.rkv", "Game:\\m*_X3.rkv",
      // and "Game:\\w*_X3.rkv" and will infinite loop if the path filter is
      // allowed.
      if (c != '.') {
        return false;
      }
      got_asterisk = false;
    }
    switch (c) {
      case '"':
      // case '*':
      case '+':
      case ',':
      // case ':':
      // case ';':
      case '<':
      // case '=':
      case '>':
      // case '?':
      case '|': {
        return false;
      }
      case '*': {
        // Pattern-specific (for NtQueryDirectoryFile)
        if (!is_pattern) {
          return false;
        }
        got_asterisk = true;
        break;
      }
      case '?': {
        // Pattern-specific (for NtQueryDirectoryFile)
        if (!is_pattern) {
          return false;
        }
        break;
      }
      default: {
        break;
      }
    }
  }
  return true;
}

// IoCreateFile option that opens the directory holding the path's last
// component.
constexpr uint32_t kIoOpenTargetDirectory = 0x4;

// NtCreateFile is IoCreateFile without options. Option 4 opens the directory
// holding the path's last component and reports in the status block whether
// that component exists, which a rename uses to open its target.
u32 IoCreateFile_entry(mapped_u32 handle_out, u32 desired_access,
                       ppc_ptr_t<X_OBJECT_ATTRIBUTES> object_attrs,
                       ppc_ptr_t<X_IO_STATUS_BLOCK> io_status_block, mapped_u64 allocation_size_ptr,
                       u32 file_attributes, u32 share_access, u32 creation_disposition,
                       u32 create_options, u32 options) {
  // note used. maybe later
  // uint64_t allocation_size = 0;  // is this correct???
  // if (allocation_size_ptr) {
  //  allocation_size = *allocation_size_ptr;
  //}

  if (!object_attrs) {
    // ..? Some games do this. This parameter is not optional.
    return X_STATUS_INVALID_PARAMETER;
  }
  assert_not_null(handle_out);

  // A null name opens what the root directory handle refers to. That's how a
  // file is reopened from a handle.
  auto object_name =
      util::TranslateAnsiStringPointer(REX_KERNEL_MEMORY(), object_attrs->name_ptr);

  rex::filesystem::Entry* root_entry = nullptr;

  const bool has_root_handle = object_attrs->root_directory != 0xFFFFFFFD &&  // ObDosDevices
                               object_attrs->root_directory != 0;

  // Compute path, possibly attrs relative.
  auto target_path = util::TranslateAnsiPath(REX_KERNEL_MEMORY(), object_name);
  // A name relative to a directory handle is never under \??\.
  if (!has_root_handle) {
    xeObStripDosDevicesPrefix(target_path);
  }
  REXKRNL_IMPORT_TRACE(
      "NtCreateFile", "path={} access={:#x} attrs={:#x} share={:#x} disp={:#x} options={:#x}",
      target_path, (uint32_t)desired_access, (uint32_t)file_attributes, (uint32_t)share_access,
      (uint32_t)creation_disposition, (uint32_t)create_options);

  // Enforce that the path is ASCII.
  if (!IsValidPath(target_path, false)) {
    return X_STATUS_OBJECT_NAME_INVALID;
  }

  if (has_root_handle) {
    auto root_file = REX_KERNEL_OBJECTS()->LookupObject<XFile>(object_attrs->root_directory);
    assert_not_null(root_file);
    assert_true(root_file->type() == XObject::Type::File);

    root_entry = root_file->entry();
  }

  // Attempt open (or create).
  rex::filesystem::File* vfs_file;
  rex::filesystem::FileAction file_action;
  X_STATUS result;
  if (options & kIoOpenTargetDirectory) {
    result = REX_KERNEL_FS()->OpenFile(root_entry, rex::string::utf8_find_base_guest_path(target_path),
                                       rex::filesystem::FileDisposition::kOpen, desired_access,
                                       true, false, &vfs_file, &file_action);
    if (result == X_STATUS_OBJECT_NAME_NOT_FOUND) {
      result = X_STATUS_OBJECT_PATH_NOT_FOUND;
    }
    if (XSUCCEEDED(result)) {
      file_action =
          vfs_file->entry()->GetChild(rex::string::utf8_find_name_from_guest_path(target_path))
              ? rex::filesystem::FileAction::kExists
              : rex::filesystem::FileAction::kDoesNotExist;
    }
  } else {
    result = REX_KERNEL_FS()->OpenFile(
        root_entry, target_path, rex::filesystem::FileDisposition((uint32_t)creation_disposition),
        desired_access, (create_options & CreateOptions::FILE_DIRECTORY_FILE) != 0,
        (create_options & CreateOptions::FILE_NON_DIRECTORY_FILE) != 0, &vfs_file, &file_action);
  }
  object_ref<XFile> file = nullptr;

  // A failed open leaves the handle and the information 0.
  X_HANDLE handle = 0;
  if (XSUCCEEDED(result)) {
    // If true, desired_access SYNCHRONIZE flag must be set.
    bool synchronous = (create_options & CreateOptions::FILE_SYNCHRONOUS_IO_ALERT) ||
                       (create_options & CreateOptions::FILE_SYNCHRONOUS_IO_NONALERT);
    bool allow_buffering = !(create_options & CreateOptions::FILE_NO_INTERMEDIATE_BUFFERING);
    file =
        object_ref<XFile>(new XFile(REX_KERNEL_STATE(), vfs_file, synchronous, allow_buffering));

    // Handle ref is incremented, so return that.
    handle = file->handle();
  }

  if (io_status_block) {
    io_status_block->status = result;
    io_status_block->information = XSUCCEEDED(result) ? uint32_t(file_action) : 0;
  }

  *handle_out = handle;
  if (XFAILED(result)) {
    REXKRNL_IMPORT_FAIL("NtCreateFile", "path='{}' -> {:#x}", target_path, result);
  } else {
    REXKRNL_IMPORT_RESULT("NtCreateFile", "{:#x} handle={:#x}", result, handle);
  }
  return result;
}

u32 NtCreateFile_entry(mapped_u32 handle_out, u32 desired_access,
                       ppc_ptr_t<X_OBJECT_ATTRIBUTES> object_attrs,
                       ppc_ptr_t<X_IO_STATUS_BLOCK> io_status_block, mapped_u64 allocation_size_ptr,
                       u32 file_attributes, u32 share_access, u32 creation_disposition,
                       u32 create_options) {
  return IoCreateFile_entry(handle_out, desired_access, object_attrs, io_status_block,
                            allocation_size_ptr, file_attributes, share_access,
                            creation_disposition, create_options, 0);
}

u32 NtOpenFile_entry(mapped_u32 handle_out, u32 desired_access,
                     ppc_ptr_t<X_OBJECT_ATTRIBUTES> object_attributes,
                     ppc_ptr_t<X_IO_STATUS_BLOCK> io_status_block, u32 share_access,
                     u32 open_options) {
  return NtCreateFile_entry(handle_out, desired_access, object_attributes, io_status_block, nullptr,
                            0, share_access,
                            static_cast<uint32_t>(rex::filesystem::FileDisposition::kOpen),
                            open_options);
}

// The console queues an I/O completion routine as a kernel APC, which runs
// before the service returns on an inline completion. Bit 0 asks for a user APC
// instead, as XAPI's ReadFileEx completion trampoline does (edge 7598c1779).
static void QueueIoApc(XThread* thread, uint32_t apc_routine, uint32_t apc_context,
                       uint32_t status_block_address) {
  thread->EnqueueApc(apc_routine & ~1u, apc_context, status_block_address, 0, apc_routine & 1);
}

// A kernel APC the completion queued runs before the service returns.
static void DeliverIoKernelApcs() {
  XThread::GetCurrentThread()->DeliverKernelAPCs();
}

// Low bit only picks the APC mode, see QueueIoApc.
static bool QueuesApc(uint32_t apc_routine, uint32_t apc_context) {
  return (apc_routine & ~1u) && apc_context;
}

// Status last, so a caller polling it for completion reads a valid count.
static void WriteIoStatus(X_IO_STATUS_BLOCK* status_block, X_STATUS status, uint32_t information) {
  status_block->information = information;
  std::atomic_thread_fence(std::memory_order_release);
  status_block->status = status;
}

// A read on an asynchronous handle that does not complete inline is told
// STATUS_PENDING and finishes on the file I/O worker, which writes the status
// block, queues the APC and signals the event and completion ports (xenia-edge
// c6cc76167, e60b90ac0, beb3230fe, af615b322). A failure the caller was not told
// PENDING for completes nothing.
template <typename ReadFn>
static X_STATUS CompleteRead(object_ref<XFile> file, object_ref<XEvent> ev, uint32_t length,
                             uint64_t byte_offset, uint32_t apc_routine, uint32_t apc_context,
                             X_IO_STATUS_BLOCK* status_block, uint32_t status_block_address,
                             ReadFn read) {
  auto thread = retain_object(XThread::GetCurrentThread());
  auto complete = [file, ev, thread, apc_routine, apc_context, status_block,
                   status_block_address, read](bool posted) -> X_STATUS {
    uint32_t bytes_read = 0;
    X_STATUS status = read(file.get(), &bytes_read);
    if (!posted && XFAILED(status)) {
      return status;
    }
    if (status_block) {
      WriteIoStatus(status_block, status, bytes_read);
    }
    // A caller told PENDING always gets its APC, as on NT.
    if (QueuesApc(apc_routine, apc_context)) {
      QueueIoApc(thread.get(), apc_routine, apc_context, status_block_address);
    }
    file->NotifyCompletion(status, bytes_read, apc_context);
    if (ev) {
      ev->Set(0, false);
    }
    return status;
  };
  if (file->CompletesAsync(length, byte_offset)) {
    if (ev) {
      ev->Reset();
    }
    file->BeginAsyncIo();
    // The status block keeps what the caller left there until the request
    // completes (xenia-edge f2da83314).
    if (thread) {
      thread->AddPostedIo();
    }
    if (!REX_KERNEL_STATE()->PostIo([complete, thread]() {
          complete(true);
          if (thread) {
            thread->RemovePostedIo();
          }
        }) &&
        thread) {
      thread->RemovePostedIo();
    }
    return X_STATUS_PENDING;
  }
  X_STATUS result = complete(false);
  DeliverIoKernelApcs();
  return result;
}

u32 NtReadFile_entry(u32 file_handle, u32 event_handle, mapped_void apc_routine_ptr,
                     mapped_void apc_context, ppc_ptr_t<X_IO_STATUS_BLOCK> io_status_block,
                     mapped_void buffer, u32 buffer_length, mapped_u64 byte_offset_ptr) {
  uint64_t byte_offset = byte_offset_ptr ? static_cast<uint64_t>(*byte_offset_ptr) : 0;
  REXKRNL_IMPORT_TRACE(
      "NtReadFile",
      "handle={:#x} event={:#x} apc={:#x} apc_ctx={:#x} iosb={:#x} buf={:#x} len={:#x} offset={}",
      (uint32_t)file_handle, (uint32_t)event_handle, apc_routine_ptr.guest_address(),
      apc_context.guest_address(), io_status_block.guest_address(), buffer.guest_address(),
      (uint32_t)buffer_length, byte_offset_ptr ? (int64_t)byte_offset : -1);
  X_STATUS result = X_STATUS_SUCCESS;

  auto ev = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(event_handle);
  if (event_handle && !ev) {
    result = X_STATUS_INVALID_HANDLE;
  }

  auto file = REX_KERNEL_OBJECTS()->LookupObject<XFile>(file_handle);
  uint64_t file_offset = uint64_t(-1);
  if (!file) {
    result = X_STATUS_INVALID_HANDLE;
  } else if (XSUCCEEDED(result)) {
    result = ResolveByteOffset(file.get(), byte_offset_ptr, false, &file_offset);
  }

  if (XSUCCEEDED(result)) {
    const uint32_t buffer_address = buffer.guest_address();
    const uint32_t length = buffer_length;
    const uint32_t apc_context_address = apc_context.guest_address();
    result = CompleteRead(
        file, ev, length, file_offset, static_cast<uint32_t>(apc_routine_ptr),
        apc_context_address, io_status_block.host_address(), io_status_block.guest_address(),
        [buffer_address, length, file_offset, apc_context_address](XFile* read_file,
                                                                   uint32_t* bytes_read) {
          return read_file->Read(buffer_address, length, file_offset, bytes_read,
                                 apc_context_address, false);
        });
  }

  REXKRNL_IMPORT_RESULT("NtReadFile", "{:#x}", result);
  return result;
}

u32 NtReadFileScatter_entry(u32 file_handle, u32 event_handle, mapped_void apc_routine_ptr,
                            mapped_void apc_context, ppc_ptr_t<X_IO_STATUS_BLOCK> io_status_block,
                            mapped_u32 segment_array, u32 length, mapped_u64 byte_offset_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto ev = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(event_handle);
  if (event_handle && !ev) {
    result = X_STATUS_INVALID_HANDLE;
  }

  auto file = REX_KERNEL_OBJECTS()->LookupObject<XFile>(file_handle);
  uint64_t file_offset = uint64_t(-1);
  if (!file) {
    result = X_STATUS_INVALID_HANDLE;
  } else if (XSUCCEEDED(result)) {
    result = ResolveByteOffset(file.get(), byte_offset_ptr, false, &file_offset);
  }

  if (XSUCCEEDED(result)) {
    const uint32_t segments_address = segment_array.guest_address();
    const uint32_t read_length = length;
    const uint32_t apc_context_address = apc_context.guest_address();
    result = CompleteRead(
        file, ev, read_length, file_offset, static_cast<uint32_t>(apc_routine_ptr),
        apc_context_address, io_status_block.host_address(), io_status_block.guest_address(),
        [segments_address, read_length, file_offset, apc_context_address](XFile* read_file,
                                                                         uint32_t* bytes_read) {
          return read_file->ReadScatter(segments_address, read_length, file_offset, bytes_read,
                                        apc_context_address, nullptr, false);
        });
  }

  return result;
}

u32 NtWriteFile_entry(u32 file_handle, u32 event_handle, u32 apc_routine, mapped_void apc_context,
                      ppc_ptr_t<X_IO_STATUS_BLOCK> io_status_block, mapped_void buffer,
                      u32 buffer_length, mapped_u64 byte_offset_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;
  bool apc_queued = false;

  // Grab event to signal.
  bool signal_event = false;
  bool pending = false;
  auto ev = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(event_handle);
  if (event_handle && !ev) {
    result = X_STATUS_INVALID_HANDLE;
  }

  // Grab file.
  auto file = REX_KERNEL_OBJECTS()->LookupObject<XFile>(file_handle);
  uint64_t file_offset = uint64_t(-1);
  if (!file) {
    result = X_STATUS_INVALID_HANDLE;
  } else if (XSUCCEEDED(result)) {
    result = ResolveByteOffset(file.get(), byte_offset_ptr, true, &file_offset);
  }

  // Execute write.
  if (XSUCCEEDED(result)) {
    // TODO(benvanik): async path.
    if (true || file->is_synchronous()) {
      // Synchronous request.
      uint32_t bytes_written = 0;
      result = file->Write(buffer.guest_address(), buffer_length, file_offset, &bytes_written,
                           apc_context.guest_address(), &pending);

      if (io_status_block) {
        io_status_block->status = result;
        io_status_block->information = static_cast<uint32_t>(bytes_written);
      }

      // Queue the APC callback. It must be delivered via the APC mechanism even
      // though were are completing immediately.
      // Low bit probably means do not queue to IO ports.
      if ((uint32_t)apc_routine & ~1) {
        if (apc_context) {
          QueueIoApc(XThread::GetCurrentThread(), apc_routine, apc_context.guest_address(),
                     io_status_block.guest_address());
          apc_queued = true;
        }
      }

      // Mark that we should signal the event now. We do this after
      // we have written the info out.
      signal_event = true;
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

  if (apc_queued) {
    DeliverIoKernelApcs();
  }
  return pending ? X_STATUS_PENDING : result;
}

// NtWriteFile from page segments (as NtReadFileScatter reads into them):
// completes synchronously, with the same offsets, status block, APC and event.
u32 NtWriteFileGather_entry(u32 file_handle, u32 event_handle, u32 apc_routine,
                            mapped_void apc_context, ppc_ptr_t<X_IO_STATUS_BLOCK> io_status_block,
                            mapped_u32 segment_array, u32 length, mapped_u64 byte_offset_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto ev = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(event_handle);
  if (event_handle && !ev) {
    result = X_STATUS_INVALID_HANDLE;
  }

  auto file = REX_KERNEL_OBJECTS()->LookupObject<XFile>(file_handle);
  uint64_t file_offset = uint64_t(-1);
  if (!file) {
    result = X_STATUS_INVALID_HANDLE;
  } else if (XSUCCEEDED(result)) {
    result = ResolveByteOffset(file.get(), byte_offset_ptr, true, &file_offset);
  }

  bool apc_queued = false;
  if (XSUCCEEDED(result)) {
    uint32_t bytes_written = 0;
    result = file->WriteGather(segment_array.guest_address(), length, file_offset, &bytes_written,
                               apc_context.guest_address());
    if (io_status_block) {
      io_status_block->status = result;
      io_status_block->information = XSUCCEEDED(result) ? bytes_written : 0;
    }
    // Delivered as an APC even though the write is done (low bit: not to the
    // completion ports).
    if ((apc_routine & ~1u) && apc_context) {
      QueueIoApc(XThread::GetCurrentThread(), apc_routine, apc_context.guest_address(),
                 io_status_block.guest_address());
      apc_queued = true;
    }
    if (ev) {
      ev->Set(0, false);
    }
  } else if (io_status_block) {
    io_status_block->status = result;
    io_status_block->information = 0;
  }

  if (apc_queued) {
    DeliverIoKernelApcs();
  }
  REXKRNL_IMPORT_RESULT("NtWriteFileGather", "{:#x}", result);
  return result;
}

u32 NtCreateIoCompletion_entry(mapped_u32 out_handle, u32 desired_access,
                               mapped_void object_attribs, u32 num_concurrent_threads) {
  auto completion = object_ref<XIOCompletion>(new XIOCompletion(REX_KERNEL_STATE()));
  if (out_handle) {
    *out_handle = completion->handle();
  }

  return X_STATUS_SUCCESS;
}

u32 NtSetIoCompletion_entry(u32 handle, u32 key_context, u32 apc_context, u32 completion_status,
                            u32 num_bytes) {
  auto port = REX_KERNEL_OBJECTS()->LookupObject<XIOCompletion>(handle);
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

// Dequeues a packet from the completion port.
u32 NtRemoveIoCompletion_entry(u32 handle, mapped_u32 key_context, mapped_u32 apc_context,
                               ppc_ptr_t<X_IO_STATUS_BLOCK> io_status_block, mapped_u64 timeout) {
  X_STATUS status = X_STATUS_SUCCESS;
  // uint32_t info = 0;

  auto port = REX_KERNEL_OBJECTS()->LookupObject<XIOCompletion>(handle);
  if (!port) {
    return X_STATUS_INVALID_HANDLE;
  }

  // All 64 bits: a relative timeout (negative) cut to 32 bits became a huge
  // positive (absolute) time and waited for weeks.
  uint64_t timeout_ticks = timeout ? static_cast<uint64_t>(*timeout)
                                   : static_cast<uint64_t>(std::numeric_limits<int64_t>::min());
  XIOCompletion::IONotification notification;
  if (port->WaitForNotification(timeout_ticks, &notification)) {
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

u32 NtQueryFullAttributesFile_entry(ppc_ptr_t<X_OBJECT_ATTRIBUTES> obj_attribs,
                                    ppc_ptr_t<X_FILE_NETWORK_OPEN_INFORMATION> file_info) {
  auto object_name =
      util::TranslateAnsiStringPointer(REX_KERNEL_MEMORY(), obj_attribs->name_ptr);
  auto path_str = util::TranslateAnsiPath(REX_KERNEL_MEMORY(), object_name);
  REXKRNL_IMPORT_TRACE("NtQueryFullAttributesFile", "path={}", path_str);

  object_ref<XFile> root_file;
  if (obj_attribs->root_directory != 0xFFFFFFFD &&  // ObDosDevices
      obj_attribs->root_directory != 0) {
    root_file = REX_KERNEL_OBJECTS()->LookupObject<XFile>(obj_attribs->root_directory);
    assert_not_null(root_file);
    assert_true(root_file->type() == XObject::Type::File);
    assert_always();
  }

  auto target_path = util::TranslateAnsiPath(REX_KERNEL_MEMORY(), object_name);
  // A name relative to a directory handle is never under \??\.
  if (!root_file) {
    xeObStripDosDevicesPrefix(target_path);
  }

  // Enforce that the path is ASCII.
  if (!IsValidPath(target_path, false)) {
    return X_STATUS_OBJECT_NAME_INVALID;
  }

  // Resolve the file using the virtual file system.
  auto entry = REX_KERNEL_FS()->ResolvePath(target_path);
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

    REXKRNL_IMPORT_RESULT("NtQueryFullAttributesFile", "0x0 size={}", (uint64_t)entry->size());
    return X_STATUS_SUCCESS;
  }

  // A missing last component is a missing name, a missing directory or link
  // before it a missing path, the same split opens make: titles get
  // ERROR_FILE_NOT_FOUND or ERROR_PATH_NOT_FOUND from RtlNtStatusToDosError.
  auto base_path = rex::string::utf8_find_base_guest_path(target_path);
  if (!base_path.empty() && !REX_KERNEL_FS()->ResolvePath(base_path)) {
    REXKRNL_IMPORT_RESULT("NtQueryFullAttributesFile", "X_STATUS_OBJECT_PATH_NOT_FOUND");
    return X_STATUS_OBJECT_PATH_NOT_FOUND;
  }
  REXKRNL_IMPORT_RESULT("NtQueryFullAttributesFile", "X_STATUS_OBJECT_NAME_NOT_FOUND");
  return X_STATUS_OBJECT_NAME_NOT_FOUND;
}

u32 NtQueryDirectoryFile_entry(u32 file_handle, u32 event_handle, u32 apc_routine,
                               mapped_void apc_context,
                               ppc_ptr_t<X_IO_STATUS_BLOCK> io_status_block,
                               ppc_ptr_t<X_FILE_DIRECTORY_INFORMATION> file_info_ptr, u32 length,
                               ppc_ptr_t<X_ANSI_STRING> file_name, u32 restart_scan) {
  if (length < 72) {
    return X_STATUS_INFO_LENGTH_MISMATCH;
  }

  X_STATUS result = X_STATUS_UNSUCCESSFUL;
  uint32_t info = 0;

  auto file = REX_KERNEL_OBJECTS()->LookupObject<XFile>(file_handle);
  auto name = util::TranslateAnsiPath(REX_KERNEL_MEMORY(), file_name);

  // Enforce that the path is ASCII.
  if (!IsValidPath(name, true)) {
    return X_STATUS_INVALID_PARAMETER;
  }

  if (file) {
    // X_FILE_DIRECTORY_INFORMATION dir_info = {0};
    result = file->QueryDirectory(file_info_ptr, length, name, restart_scan != 0);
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

u32 NtFlushBuffersFile_entry(u32 file_handle, ppc_ptr_t<X_IO_STATUS_BLOCK> io_status_block_ptr) {
  auto file = REX_KERNEL_OBJECTS()->LookupObject<XFile>(file_handle);
  const X_STATUS result = file ? file->Flush() : X_STATUS_INVALID_HANDLE;

  if (io_status_block_ptr) {
    io_status_block_ptr->status = result;
    io_status_block_ptr->information = 0;
  }

  return result;
}

// https://docs.microsoft.com/en-us/windows/win32/devnotes/ntopensymboliclinkobject
u32 NtOpenSymbolicLinkObject_entry(mapped_u32 handle_out,
                                   ppc_ptr_t<X_OBJECT_ATTRIBUTES> object_attrs) {
  if (!object_attrs) {
    return X_STATUS_INVALID_PARAMETER;
  }
  assert_not_null(handle_out);

  assert_true(object_attrs->attributes == 64);  // case insensitive

  auto object_name =
      util::TranslateAnsiStringPointer(REX_KERNEL_MEMORY(), object_attrs->name_ptr);

  // The prefix goes before the check: IsValidPath rejects '?'.
  auto target_path =
      xeObSymbolicLinkName(util::TranslateAnsiPath(REX_KERNEL_MEMORY(), object_name));

  // Enforce that the path is ASCII.
  if (!IsValidPath(target_path, false)) {
    return X_STATUS_OBJECT_NAME_INVALID;
  }

  if (object_attrs->root_directory != 0) {
    assert_always();
  }

  std::string link_path;
  if (!REX_KERNEL_FS()->FindSymbolicLink(target_path, link_path)) {
    return X_STATUS_NO_SUCH_FILE;
  }

  object_ref<XSymbolicLink> symlink(new XSymbolicLink(REX_KERNEL_STATE()));
  symlink->Initialize(target_path, link_path);

  *handle_out = symlink->handle();

  return X_STATUS_SUCCESS;
}

// https://docs.microsoft.com/en-us/windows/win32/devnotes/ntquerysymboliclinkobject
u32 NtQuerySymbolicLinkObject_entry(u32 handle, ppc_ptr_t<X_ANSI_STRING> target,
                                   mapped_u32 returned_length_ptr) {
  auto symlink = REX_KERNEL_OBJECTS()->LookupObject<XSymbolicLink>(handle);
  if (!symlink) {
    return X_STATUS_NO_SUCH_FILE;
  }
  const uint32_t length = static_cast<uint32_t>(symlink->target().size());
  if (returned_length_ptr) {
    *returned_length_ptr = length;
  }
  if (length > target->maximum_length) {
    return X_STATUS_BUFFER_TOO_SMALL;
  }
  if (length > 0) {
    auto target_buf = REX_KERNEL_MEMORY()->TranslateVirtual(target->pointer);
    std::memcpy(target_buf, symlink->target().c_str(), length);
  }
  target->length = static_cast<uint16_t>(length);
  return X_STATUS_SUCCESS;
}

u32 FscGetCacheElementCount_entry(u32 r3) {
  return 0;
}

u32 FscSetCacheElementCount_entry(u32 unk_0, u32 unk_1) {
  // unk_0 = 0
  // unk_1 looks like a count? in what units? 256 is a common value
  return X_STATUS_SUCCESS;
}

u32 NtDeviceIoControlFile_entry(u32 handle, u32 event_handle, u32 apc_routine, u32 apc_context,
                                u32 io_status_block, u32 io_control_code, mapped_void input_buffer,
                                u32 input_buffer_len, mapped_void output_buffer,
                                u32 output_buffer_len) {
  auto file = REX_KERNEL_OBJECTS()->LookupObject<XObject>(handle);
  if (!file)
    return X_STATUS_INVALID_HANDLE;
  if (file->type() != XFile::kObjectType)
    return X_STATUS_OBJECT_TYPE_MISMATCH;
  // Called by XMountUtilityDrive cache-mounting code
  // (checks if the returned values look valid, values below seem to pass the
  // checks)
  const uint32_t cache_size = 0xFF000;

  const uint32_t X_IOCTL_DISK_GET_DRIVE_GEOMETRY = 0x70000;
  const uint32_t X_IOCTL_DISK_GET_PARTITION_INFO = 0x74004;

  if (io_control_code == X_IOCTL_DISK_GET_DRIVE_GEOMETRY) {
    if (output_buffer_len < 0x8) {
      assert_always();
      return X_STATUS_BUFFER_TOO_SMALL;
    }
    memory::store_and_swap<uint32_t>(output_buffer, cache_size / 512);
    memory::store_and_swap<uint32_t>(output_buffer + 4, 512);
  } else if (io_control_code == X_IOCTL_DISK_GET_PARTITION_INFO) {
    if (output_buffer_len < 0x10) {
      assert_always();
      return X_STATUS_BUFFER_TOO_SMALL;
    }
    memory::store_and_swap<uint64_t>(output_buffer, 0);
    memory::store_and_swap<uint64_t>(output_buffer + 8, cache_size);
  } else {
    REXKRNL_DEBUG("NtDeviceIoControlFile(0x{:X}) - unhandled IOCTL!", uint32_t(io_control_code));
    assert_always();
    return X_STATUS_INVALID_PARAMETER;
  }

  return X_STATUS_SUCCESS;
}

u32 IoCreateDevice_entry(u32 device_struct, u32 r4, u32 r5, u32 r6, u32 r7, mapped_u32 out_struct) {
  // Called from XMountUtilityDrive XAM-task code
  // That code tries writing things to a pointer at out_struct+0x18
  // We'll alloc some scratch space for it so it doesn't cause any exceptions

  // 0x24 is guessed size from accesses to out_struct - likely incorrect
  auto out_guest = REX_KERNEL_MEMORY()->SystemHeapAlloc(0x24);

  auto out = REX_KERNEL_MEMORY()->TranslateVirtual<uint8_t*>(out_guest);
  memset(out, 0, 0x24);

  // XMountUtilityDrive writes some kind of header here
  // 0x1000 bytes should be enough to store it
  auto out_guest2 = REX_KERNEL_MEMORY()->SystemHeapAlloc(0x1000);
  memory::store_and_swap(out + 0x18, out_guest2);

  *out_struct = out_guest;
  return X_STATUS_SUCCESS;
}

u32 IoDismountVolumeByFileHandle_entry(u32 handle) {
  REXKRNL_WARN("IoDismountVolumeByFileHandle({:#x}) - stub", (uint32_t)handle);
  return X_STATUS_SUCCESS;
}

u32 IoDismountVolumeByName_entry(ppc_ptr_t<X_ANSI_STRING> name) {
  REXKRNL_WARN("IoDismountVolumeByName - stub");
  return X_STATUS_SUCCESS;
}

u32 IoSynchronousDeviceIoControlRequest_entry(u32 ioctl, mapped_void device_object,
                                              mapped_void input_buffer, u32 input_length,
                                              mapped_void output_buffer, u32 output_length,
                                              mapped_u32 returned_length, u32 unk) {
  REXKRNL_WARN("IoSynchronousDeviceIoControlRequest({:#x}) - stub", (uint32_t)ioctl);
  return X_STATUS_SUCCESS;
}

// Titles mount their utility drive (an STFS volume over a cache partition)
// through these. No such volume is made: both check their arguments and
// succeed, and the caller's device object stays as it was.
u32 StfsCreateDevice_entry(mapped_void params, u32 params_size) {
  if (params_size != 0x58) {
    return X_STATUS_INVALID_PARAMETER;
  }
  REXKRNL_WARN("StfsCreateDevice - stub");
  return X_STATUS_SUCCESS;
}

u32 StfsControlDevice_entry(mapped_void device, u32 control_code, mapped_void buffer) {
  if (control_code > 4) {
    return X_STATUS_INVALID_DEVICE_REQUEST;
  }
  REXKRNL_WARN("StfsControlDevice({:#x}) - stub", (uint32_t)control_code);
  return X_STATUS_SUCCESS;
}

void IoDeleteDevice_entry(mapped_void device_ptr) {
  if (device_ptr) {
    REX_KERNEL_MEMORY()->SystemHeapFree(device_ptr.guest_address());
  }
}

u32 NtCancelIoFile_entry(u32 handle) {
  // I/O completes synchronously here, so there is never anything to cancel.
  auto file = REX_KERNEL_OBJECTS()->LookupObject<XFile>(handle);
  return file ? X_STATUS_SUCCESS : X_STATUS_INVALID_HANDLE;
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__IoCreateFile, rex::kernel::xboxkrnl::IoCreateFile_entry)
REX_EXPORT(__imp__NtCreateFile, rex::kernel::xboxkrnl::NtCreateFile_entry)
REX_EXPORT(__imp__NtOpenFile, rex::kernel::xboxkrnl::NtOpenFile_entry)
REX_EXPORT(__imp__NtReadFile, rex::kernel::xboxkrnl::NtReadFile_entry)
REX_EXPORT(__imp__NtReadFileScatter, rex::kernel::xboxkrnl::NtReadFileScatter_entry)
REX_EXPORT(__imp__NtWriteFile, rex::kernel::xboxkrnl::NtWriteFile_entry)
REX_EXPORT(__imp__NtWriteFileGather, rex::kernel::xboxkrnl::NtWriteFileGather_entry)
REX_EXPORT(__imp__NtCreateIoCompletion, rex::kernel::xboxkrnl::NtCreateIoCompletion_entry)
REX_EXPORT(__imp__NtSetIoCompletion, rex::kernel::xboxkrnl::NtSetIoCompletion_entry)
REX_EXPORT(__imp__NtRemoveIoCompletion, rex::kernel::xboxkrnl::NtRemoveIoCompletion_entry)
REX_EXPORT(__imp__NtQueryFullAttributesFile, rex::kernel::xboxkrnl::NtQueryFullAttributesFile_entry)
REX_EXPORT(__imp__NtQueryDirectoryFile, rex::kernel::xboxkrnl::NtQueryDirectoryFile_entry)
REX_EXPORT(__imp__NtFlushBuffersFile, rex::kernel::xboxkrnl::NtFlushBuffersFile_entry)
REX_EXPORT(__imp__NtOpenSymbolicLinkObject, rex::kernel::xboxkrnl::NtOpenSymbolicLinkObject_entry)
REX_EXPORT(__imp__NtQuerySymbolicLinkObject, rex::kernel::xboxkrnl::NtQuerySymbolicLinkObject_entry)
REX_EXPORT(__imp__FscGetCacheElementCount, rex::kernel::xboxkrnl::FscGetCacheElementCount_entry)
REX_EXPORT(__imp__FscSetCacheElementCount, rex::kernel::xboxkrnl::FscSetCacheElementCount_entry)
REX_EXPORT(__imp__NtDeviceIoControlFile, rex::kernel::xboxkrnl::NtDeviceIoControlFile_entry)
REX_EXPORT(__imp__IoCreateDevice, rex::kernel::xboxkrnl::IoCreateDevice_entry)
REX_EXPORT(__imp__IoDismountVolumeByFileHandle,
           rex::kernel::xboxkrnl::IoDismountVolumeByFileHandle_entry)
REX_EXPORT(__imp__IoDismountVolumeByName, rex::kernel::xboxkrnl::IoDismountVolumeByName_entry)
REX_EXPORT(__imp__IoSynchronousDeviceIoControlRequest,
           rex::kernel::xboxkrnl::IoSynchronousDeviceIoControlRequest_entry)
REX_EXPORT(__imp__StfsCreateDevice, rex::kernel::xboxkrnl::StfsCreateDevice_entry)
REX_EXPORT(__imp__StfsControlDevice, rex::kernel::xboxkrnl::StfsControlDevice_entry)
REX_EXPORT(__imp__IoDeleteDevice, rex::kernel::xboxkrnl::IoDeleteDevice_entry)
REX_EXPORT(__imp__NtCancelIoFile, rex::kernel::xboxkrnl::NtCancelIoFile_entry)

REX_EXPORT_STUB(__imp__IoAcquireDeviceObjectLock);
REX_EXPORT_STUB(__imp__IoAllocateIrp);
REX_EXPORT_STUB(__imp__IoBuildAsynchronousFsdRequest);
REX_EXPORT_STUB(__imp__IoBuildDeviceIoControlRequest);
REX_EXPORT_STUB(__imp__IoBuildSynchronousFsdRequest);
REX_EXPORT_STUB(__imp__IoCallDriver);
REX_EXPORT_STUB(__imp__IoCheckShareAccess);
REX_EXPORT_STUB(__imp__IoCompleteRequest);
REX_EXPORT_STUB(__imp__IoDismountVolume);
REX_EXPORT_STUB(__imp__IoFreeIrp);
REX_EXPORT_STUB(__imp__IoInitializeIrp);
REX_EXPORT_STUB(__imp__IoInvalidDeviceRequest);
REX_EXPORT_STUB(__imp__IoQueueThreadIrp);
REX_EXPORT_STUB(__imp__IoReleaseDeviceObjectLock);
REX_EXPORT_STUB(__imp__IoRemoveShareAccess);
REX_EXPORT_STUB(__imp__IoSetIoCompletion);
REX_EXPORT_STUB(__imp__IoSetShareAccess);
REX_EXPORT_STUB(__imp__IoStartNextPacket);
REX_EXPORT_STUB(__imp__IoStartNextPacketByKey);
REX_EXPORT_STUB(__imp__IoStartPacket);
REX_EXPORT_STUB(__imp__IoSynchronousFsdRequest);
REX_EXPORT_STUB(__imp__NtDeleteFile);
REX_EXPORT_STUB(__imp__NtSetSystemTime);
REX_EXPORT_STUB(__imp__IoAcquireCancelSpinLock);
REX_EXPORT_STUB(__imp__IoReleaseCancelSpinLock);
REX_EXPORT_STUB(__imp__NtCancelIoFileEx);
REX_EXPORT_STUB(__imp__SvodCreateDevice);

REX_EXPORT_STUB(__imp__SataCdRomRecordReset);
