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

#include <algorithm>
#include <atomic>
#include <iterator>
#include <string>

#include <fmt/format.h>

#include <rex/dbg.h>
#include <rex/kernel/xboxkrnl/private.h>
#include <rex/kernel/xboxkrnl/bug_check.h>
#include <rex/logging.h>
#include <rex/hook.h>
#include <rex/types.h>
#include <rex/system/kernel_state.h>
#include <rex/system/thread_state.h>
#include <rex/system/xexception.h>
#include <rex/system/xthread.h>
#include <rex/system/xtypes.h>

#if REX_PLATFORM_WIN32
#include <windows.h>
#elif REX_PLATFORM_MAC
#include <mach/mach.h>
#include <mach/mach_vm.h>
#elif REX_PLATFORM_LINUX
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace rex::kernel::xboxkrnl {
using namespace rex::system;

void DbgBreakPoint_entry() {
  rex::debug::Break();
}

// https://msdn.microsoft.com/en-us/library/xcb2z8hs.aspx
typedef struct {
  rex::be<uint32_t> type;
  rex::be<uint32_t> name_ptr;
  rex::be<uint32_t> thread_id;
  rex::be<uint32_t> flags;
} X_THREADNAME_INFO;
static_assert_size(X_THREADNAME_INFO, 0x10);

void HandleSetThreadName(ppc_ptr_t<X_EXCEPTION_RECORD> record) {
  // SetThreadName. FFS.
  // https://msdn.microsoft.com/en-us/library/xcb2z8hs.aspx

  // TODO(benvanik): check record->number_parameters to make sure it's a
  // correct size.
  auto thread_info = reinterpret_cast<X_THREADNAME_INFO*>(&record->exception_information[0]);

  assert_true(thread_info->type == 0x1000);

  if (!thread_info->name_ptr) {
    REXKRNL_DEBUG("SetThreadName called with null name_ptr");
    return;
  }

  // 4D5307D6 (and its demo) has a bug where it ends up passing freed memory for
  // the name, so at the point of SetThreadName it's filled with junk.

  // TODO(gibbed): cvar for thread name encoding for conversion, some games use
  // SJIS and there's no way to automatically know this.
  auto name =
      std::string(REX_KERNEL_MEMORY()->TranslateVirtual<const char*>(thread_info->name_ptr));
  std::replace_if(name.begin(), name.end(), [](auto c) { return c < 32 || c > 127; }, '?');

  object_ref<XThread> thread;
  if (thread_info->thread_id == -1) {
    // Current thread.
    thread = retain_object(XThread::GetCurrentThread());
  } else {
    // Lookup thread by ID.
    thread = REX_KERNEL_STATE()->GetThreadByID(thread_info->thread_id);
  }

  if (thread) {
    REXKRNL_DEBUG("SetThreadName({}, {})", thread->thread_id(), name);
    thread->set_name(name);
  }

  // TODO(benvanik): unwinding required here?
}

typedef struct {
  rex::be<int32_t> mdisp;
  rex::be<int32_t> pdisp;
  rex::be<int32_t> vdisp;
} x_PMD;

typedef struct {
  rex::be<uint32_t> properties;
  rex::be<uint32_t> type_ptr;
  x_PMD this_displacement;
  rex::be<int32_t> size_or_offset;
  rex::be<uint32_t> copy_function_ptr;
} x_s__CatchableType;

typedef struct {
  rex::be<int32_t> number_catchable_types;
  rex::be<uint32_t> catchable_type_ptrs[1];
} x_s__CatchableTypeArray;

typedef struct {
  rex::be<uint32_t> attributes;
  rex::be<uint32_t> unwind_ptr;
  rex::be<uint32_t> forward_compat_ptr;
  rex::be<uint32_t> catchable_type_array_ptr;
} x_s__ThrowInfo;

void HandleCppException(ppc_ptr_t<X_EXCEPTION_RECORD> record) {
  // C++ exception.
  // https://blogs.msdn.com/b/oldnewthing/archive/2010/07/30/10044061.aspx
  // http://www.drdobbs.com/visual-c-exception-handling-instrumentat/184416600
  // http://www.openrce.org/articles/full_view/21

  assert_true(record->number_parameters == 3);
  assert_true(record->exception_information[0] == 0x19930520);

  auto thrown_ptr = record->exception_information[1];
  auto thrown = REX_KERNEL_MEMORY()->TranslateVirtual(thrown_ptr);
  auto vftable_ptr = *reinterpret_cast<rex::be<uint32_t>*>(thrown);

  auto throw_info_ptr = record->exception_information[2];
  auto throw_info = REX_KERNEL_MEMORY()->TranslateVirtual<x_s__ThrowInfo*>(throw_info_ptr);
  auto catchable_types = REX_KERNEL_MEMORY()->TranslateVirtual<x_s__CatchableTypeArray*>(
      throw_info->catchable_type_array_ptr);

  rex::debug::Break();
}

void RtlRaiseException_entry(ppc_ptr_t<X_EXCEPTION_RECORD> record) {
  switch (record->code) {
    case 0x406D1388: {
      HandleSetThreadName(record);
      return;
    }
    case 0xE06D7363: {
      HandleCppException(record);
      return;
    }
  }

  // No guest exception dispatch: name the exception before the break, as its
  // code and parameters are often all that says why (a guest heap out of
  // memory raises STATUS_NO_MEMORY, for one). Upstream rexglue PR #607.
  const uint32_t count = std::min<uint32_t>(
      record->number_parameters, static_cast<uint32_t>(std::size(record->exception_information)));
  std::string parameters;
  for (uint32_t i = 0; i < count; ++i) {
    parameters += fmt::format("{}{:08X}", i ? " " : "",
                              static_cast<uint32_t>(record->exception_information[i]));
  }
  REXKRNL_ERROR("RtlRaiseException: code {:08X}, flags {:08X}, address {:08X}, parameters [{}]",
                static_cast<uint32_t>(record->code),
                static_cast<uint32_t>(record->exception_flags),
                static_cast<uint32_t>(record->exception_address), parameters);

  // TODO(benvanik): unwinding.
  // This is going to suck.
  rex::debug::Break();
}

namespace {
std::atomic<BugCheckHook> bug_check_hook{nullptr};
}

BugCheckHook SetBugCheckHook(BugCheckHook hook) {
  return bug_check_hook.exchange(hook, std::memory_order_acq_rel);
}

bool detail::TryReadBugCheckWord(const memory::Memory* memory, uint32_t address, uint32_t& value) {
  if (!memory || !memory->virtual_membase() || (address & 3) || address > UINT32_MAX - 3) {
    return false;
  }
  const void* source = memory->TranslateVirtual<const void*>(address);
  uint8_t bytes[4];
#if REX_PLATFORM_WIN32
  SIZE_T copied = 0;
  if (!ReadProcessMemory(GetCurrentProcess(), source, bytes, sizeof(bytes), &copied) ||
      copied != sizeof(bytes))
    return false;
#elif REX_PLATFORM_MAC
  mach_vm_size_t copied = 0;
  if (mach_vm_read_overwrite(mach_task_self(), reinterpret_cast<mach_vm_address_t>(source),
                             sizeof(bytes), reinterpret_cast<mach_vm_address_t>(bytes),
                             &copied) != KERN_SUCCESS ||
      copied != sizeof(bytes))
    return false;
#elif REX_PLATFORM_LINUX && defined(SYS_process_vm_readv)
  iovec local{bytes, sizeof(bytes)};
  iovec remote{const_cast<void*>(source), sizeof(bytes)};
  if (syscall(SYS_process_vm_readv, getpid(), &local, 1, &remote, 1, 0) != long(sizeof(bytes))) {
    return false;
  }
#else
  return false;
#endif
  value = (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) | (uint32_t(bytes[2]) << 8) |
          uint32_t(bytes[3]);
  return true;
}

void ReportBugCheck(const BugCheckInfo& info, const memory::Memory* memory) {
  // Write the essential evidence BEFORE inspecting possibly corrupt memory.
  REXKRNL_ERROR(
      "*** STOP: 0x{:08X} (0x{:08X}, 0x{:08X}, 0x{:08X}, 0x{:08X}); "
      "guest LR 0x{:08X}, r1 0x{:08X}, thread 0x{:X}",
      info.code, info.params[0], info.params[1], info.params[2], info.params[3], info.guest_lr,
      info.guest_sp, info.thread_id);
  rex::FlushLogging();
  const auto stack =
      detail::WalkBugCheckStack(info.guest_sp, [&](uint32_t address, uint32_t& word) {
        return detail::TryReadBugCheckWord(memory, address, word);
      });
  if (stack.count) {
    std::string addresses;
    for (size_t i = 0; i < stack.count; ++i) {
      addresses += fmt::format(" {:08X}", stack.return_addresses[i]);
    }
    REXKRNL_ERROR("Guest bugcheck stack (best effort):{}", addresses);
    rex::FlushLogging();
  }
  if (const auto hook = bug_check_hook.load(std::memory_order_acquire)) {
    hook(info, std::span(stack.return_addresses.data(), stack.count));
  }
}

void KeBugCheckEx_entry(u32 code, u32 param1, u32 param2, u32 param3, u32 param4) {
  const auto* thread = rex::runtime::ThreadState::Get();
  const auto* context = thread ? thread->context() : nullptr;
  ReportBugCheck({code,
                  {param1, param2, param3, param4},
                  context ? uint32_t(context->lr) : 0,
                  context ? context->r1.u32 : 0,
                  thread ? thread->thread_id() : 0},
                 thread ? thread->memory() : nullptr);
  fflush(stdout);
  rex::debug::Break();
  assert_always();
}

void KeBugCheck_entry(u32 code) {
  KeBugCheckEx_entry(code, 0, 0, 0, 0);
}

void RtlRip_entry(mapped_string message_1, mapped_string message_2) {
  REXKRNL_ERROR("RtlRip called, arg1 = {}, arg2 = {}", message_1 ? message_1.value() : "",
                message_2 ? message_2.value() : "");
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__DbgBreakPoint, rex::kernel::xboxkrnl::DbgBreakPoint_entry)
REX_EXPORT(__imp__RtlRaiseException, rex::kernel::xboxkrnl::RtlRaiseException_entry)
REX_EXPORT(__imp__KeBugCheckEx, rex::kernel::xboxkrnl::KeBugCheckEx_entry)
REX_EXPORT(__imp__KeBugCheck, rex::kernel::xboxkrnl::KeBugCheck_entry)
REX_EXPORT(__imp__RtlRip, rex::kernel::xboxkrnl::RtlRip_entry)

REX_EXPORT_STUB(__imp__DbgBreakPointWithStatus);
REX_EXPORT_STUB(__imp__DbgPrompt);
REX_EXPORT_STUB(__imp__DbgLoadImageSymbols);
REX_EXPORT_STUB(__imp__DbgUnLoadImageSymbols);
REX_EXPORT_STUB(__imp__DmPrintData);

REX_EXPORT_STUB(__imp__DumpGetRawDumpInfo);
REX_EXPORT_STUB(__imp__DumpRegisterDedicatedDataBlock);
REX_EXPORT_STUB(__imp__DumpSetCollectionFacility);
REX_EXPORT_STUB(__imp__DumpUpdateDumpSettings);
REX_EXPORT_STUB(__imp__DumpWriteDump);
REX_EXPORT_STUB(__imp__DumpXitThread);
REX_EXPORT_STUB(__imp__RtlAssert);
REX_EXPORT_STUB(__imp__RtlRaiseStatus);
