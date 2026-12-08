/**
 * @file        core/pgo.cpp
 * @brief       Profile writers of the SDK's instrumented modules (REXGLUE_PGO=GENERATE)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/pgo.h>

#include <algorithm>
#include <mutex>
#include <vector>

namespace rex::pgo {

namespace {

// Function-local: modules register from their static initializers, possibly
// before this module's own.
std::mutex& WritersMutex() {
  static std::mutex mutex;
  return mutex;
}

std::vector<ProfileWriter>& Writers() {
  static std::vector<ProfileWriter> writers;
  return writers;
}

}  // namespace

void RegisterProfileWriter(ProfileWriter writer) {
  if (!writer) {
    return;
  }
  std::lock_guard<std::mutex> lock(WritersMutex());
  std::vector<ProfileWriter>& writers = Writers();
  if (std::find(writers.begin(), writers.end(), writer) == writers.end()) {
    writers.push_back(writer);
  }
}

void WriteProfiles() {
  std::lock_guard<std::mutex> lock(WritersMutex());
  for (ProfileWriter writer : Writers()) {
    writer();
  }
}

}  // namespace rex::pgo

// rexruntime's own profile (rexcore is part of it).
REX_PGO_REGISTER_MODULE()
