/**
 * @file        kernel/bug_check_test.cpp
 * @brief       Bounded stack diagnostics, inaccessible memory and stop hooks
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#include <catch2/catch_test_macros.hpp>

#include <map>
#include <sstream>

#include <spdlog/logger.h>
#include <spdlog/sinks/ostream_sink.h>

#include <rex/kernel/xboxkrnl/bug_check.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/system/xthread.h>

#include "test_memory.h"

namespace {
using namespace rex::kernel::xboxkrnl;
static_assert(rex::system::XThread::kStackAddressRangeBegin == 0x70000000u);
static_assert(rex::system::XThread::kStackAddressRangeEnd == 0x7F000000u);

BugCheckInfo reported;
size_t hook_calls = 0, reported_frames = 0;
std::ostringstream* captured_log = nullptr;
bool logged_before_hook = false;
void Hook(const BugCheckInfo& info, std::span<const uint32_t> stack) noexcept {
  reported = info;
  reported_frames = stack.size();
  ++hook_calls;
  logged_before_hook = captured_log && captured_log->str().find("*** STOP:") != std::string::npos;
}
}  // namespace

TEST_CASE("Bugcheck walks a bounded PPC backchain and stops at unreadable memory",
          "[kernel][pdzr]") {
  std::map<uint32_t, uint32_t> words{{0x70001000, 0x70001040},
                                     {0x70001038, 0x82001234},
                                     {0x70001040, 0x70001080},
                                     {0x70001078, 0x83005678}};
  auto read = [&](uint32_t address, uint32_t& value) {
    auto it = words.find(address);
    if (it == words.end())
      return false;
    value = it->second;
    return true;
  };
  const auto stack = detail::WalkBugCheckStack(0x70001000, read);
  REQUIRE(stack.count == 2);
  CHECK(stack.return_addresses[0] == 0x82001234);
  CHECK(stack.return_addresses[1] == 0x83005678);
  SECTION("An inaccessible saved LR ends the walk") {
    words.erase(0x70001078);
    CHECK(detail::WalkBugCheckStack(0x70001000, read).count == 1);
  }
  SECTION("A backchain cycle ends the walk") {
    words[0x70001040] = 0x70001000;
    CHECK(detail::WalkBugCheckStack(0x70001000, read).count == 1);
  }
  SECTION("An implausibly large frame ends the walk") {
    words[0x70001000] = 0x70011008;
    CHECK(detail::WalkBugCheckStack(0x70001000, read).count == 0);
  }
  SECTION("An unaligned next frame ends the walk") {
    words[0x70001000] = 0x70001044;
    CHECK(detail::WalkBugCheckStack(0x70001000, read).count == 0);
  }
  SECTION("An invalid return address ends the walk") {
    for (uint32_t lr : {0u, 0x70001000u, 0xA0000000u, 0x82001235u}) {
      words[0x70001038] = lr;
      CHECK(detail::WalkBugCheckStack(0x70001000, read).count == 0);
    }
  }
}

TEST_CASE("Bugcheck never probes outside the guest stack range or walks forever",
          "[kernel][pdzr]") {
  for (uint32_t sp : {0u, 0x10000u, 0x6FFFFFF8u, 0x70000004u, 0x7F000000u, 0xFFFFFFF8u}) {
    int probes = 0;
    CHECK(detail::WalkBugCheckStack(sp, [&](uint32_t, uint32_t&) {
            ++probes;
            return false;
          }).count == 0);
    CHECK(probes == 0);
  }
  size_t probes = 0;
  const auto stack = detail::WalkBugCheckStack(0x70001000, [&](uint32_t a, uint32_t& v) {
    ++probes;
    v = (a & 8) ? 0x82001000u : a + 0x40;
    return true;
  });
  CHECK(stack.count == 16);
  CHECK(probes == 32);
}

TEST_CASE("Bugcheck OS reads fail safely on protected and released guest pages", "[kernel][pdzr]") {
  auto& memory = rex::testing::GetTestMemory();
  auto* heap = const_cast<rex::memory::BaseHeap*>(memory.LookupHeap(0x10000000));
  REQUIRE(heap);
  uint32_t address = 0;
  REQUIRE(heap->Alloc(
      4096, 4096, rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
      rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, false, &address));
  rex::memory::store_and_swap<uint32_t>(memory.TranslateVirtual(address), 0x82001234u);
  uint32_t value = 0;
  // Some sandboxed POSIX environments deny self inspection. Report that
  // limitation while still exercising failure on inaccessible pages.
  const bool readable = detail::TryReadBugCheckWord(&memory, address, value);
#if REX_PLATFORM_WIN32
  REQUIRE(readable);
#endif
  if (readable) {
    CHECK(value == 0x82001234u);
  } else {
    WARN("OS self inspection denied; readable-page check unavailable");
  }
  REQUIRE(heap->Protect(address, 4096, rex::memory::kMemoryProtectNoAccess));
  value = 0x12345678;
  CHECK_FALSE(detail::TryReadBugCheckWord(&memory, address, value));
  CHECK(value == 0x12345678);
  REQUIRE(heap->Release(address, nullptr));
  CHECK_FALSE(detail::TryReadBugCheckWord(&memory, address, value));
  CHECK_FALSE(detail::TryReadBugCheckWord(nullptr, address, value));
  CHECK_FALSE(detail::TryReadBugCheckWord(&memory, address + 1, value));
}

TEST_CASE("Bugcheck diagnostics preserve parameters and call the optional hook without breaking",
          "[kernel][pdzr]") {
  rex::InitLoggingEarly();
  std::ostringstream text;
  auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(text);
  sink->set_level(spdlog::level::err);
  const auto category = rex::log::krnl();
  auto logger = rex::GetLogger(category);
  REQUIRE(logger);
  struct Restore {
    std::shared_ptr<spdlog::logger> logger;
    spdlog::sink_ptr sink;
    spdlog::level::level_enum level;
    BugCheckHook previous = SetBugCheckHook(Hook);
    ~Restore() {
      SetBugCheckHook(previous);
      captured_log = nullptr;
      logger->set_level(level);
      rex::RemoveSink(rex::log::krnl(), sink);
    }
  } restore{logger, sink, logger->level()};
  rex::AddSink(category, sink);
  logger->set_level(spdlog::level::info);  // DEBUG would be filtered out.
  captured_log = &text;
  hook_calls = 0;
  const BugCheckInfo info{0xDEAD, {1, 2, 3, 4}, 0x82001234, 0x70001000, 0x42};
  ReportBugCheck(info);  // No memory/context: still reports the primary stop.
  CHECK(hook_calls == 1);
  CHECK(reported.code == info.code);
  CHECK(reported.params == info.params);
  CHECK(reported.guest_lr == info.guest_lr);
  CHECK(reported.guest_sp == info.guest_sp);
  CHECK(reported.thread_id == info.thread_id);
  CHECK(reported_frames == 0);
  CHECK(logged_before_hook);
  CHECK(text.str().find("0000DEAD") != std::string::npos);
  CHECK(text.str().find("82001234") != std::string::npos);
  CHECK((SetBugCheckHook(nullptr) == Hook));
  ReportBugCheck(info);
  CHECK(hook_calls == 1);
}
