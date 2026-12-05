/**
 * @file        graphics/native_readback_completion_test.cpp
 * @brief       Tests of deferred readback completion
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/native/readback_completion.h>

namespace {
struct Copy {
  uint64_t submission;
  bool host_visible = false;
};
}  // namespace

TEST_CASE("Deferred readback waits once and invalidates each mapping once", "[graphics][native]") {
  Copy first{3}, last{8}, absent{0};
  std::vector<Copy*> copies{&first, nullptr, &last, &first, &absent};
  std::vector<Copy*> pending;
  uint32_t waits = 0, invalidations = 0;
  auto await = [&](uint64_t submission) {
    CHECK(submission == 8);
    ++waits;
    return true;
  };
  auto invalidate = [&](const std::vector<Copy*>& batch) {
    CHECK(waits == 1);
    REQUIRE(batch.size() == 2);
    CHECK(batch[0] == &first);
    CHECK(batch[1] == &last);
    ++invalidations;
    return true;
  };
  CHECK(rex::graphics::native::CompleteDeferredCopies(copies, pending, await, invalidate));
  CHECK(waits == 1);
  CHECK(invalidations == 1);
  CHECK(first.host_visible);
  CHECK(last.host_visible);
  CHECK_FALSE(absent.host_visible);

  // The bytes did not change: still await the fence, reuse host visibility.
  CHECK(rex::graphics::native::CompleteDeferredCopies(copies, pending, await, invalidate));
  CHECK(waits == 2);
  CHECK(invalidations == 1);

  // Another copy, even with the same submission, must invalidate again.
  first.host_visible = false;
  uint32_t reinvalidated = 0;
  CHECK(rex::graphics::native::CompleteDeferredCopies(copies, pending, await,
                                                      [&](const std::vector<Copy*>& batch) {
                                                        REQUIRE(batch.size() == 1);
                                                        CHECK(batch[0] == &first);
                                                        ++reinvalidated;
                                                        return true;
                                                      }));
  CHECK(reinvalidated == 1);
}

TEST_CASE("Failed deferred completion does not publish host visibility", "[graphics][native]") {
  Copy copy{4};
  std::vector<Copy*> copies{&copy}, pending;
  bool invalidated = false;
  SECTION("Fence failure") {
    CHECK_FALSE(rex::graphics::native::CompleteDeferredCopies(
        copies, pending, [](uint64_t) { return false; },
        [&](const std::vector<Copy*>&) {
          invalidated = true;
          return true;
        }));
    CHECK_FALSE(invalidated);
  }
  SECTION("Cache invalidation failure") {
    CHECK_FALSE(rex::graphics::native::CompleteDeferredCopies(
        copies, pending, [](uint64_t) { return true; },
        [](const std::vector<Copy*>&) { return false; }));
  }
  CHECK_FALSE(copy.host_visible);
  CHECK(rex::graphics::native::CompleteDeferredCopies(
      copies, pending, [](uint64_t) { return true; },
      [](const std::vector<Copy*>& batch) { return batch.size() == 1; }));
  CHECK(copy.host_visible);
}

TEST_CASE("Missing deferred copies perform no completion work", "[graphics][native]") {
  Copy absent{0};
  std::vector<Copy*> copies{nullptr, &absent}, pending{&absent};
  CHECK_FALSE(rex::graphics::native::CompleteDeferredCopies(
      copies, pending,
      [](uint64_t) {
        FAIL("No submission to await");
        return false;
      },
      [](const std::vector<Copy*>&) {
        FAIL("No mapping to invalidate");
        return false;
      }));
  CHECK(pending.empty());
}
