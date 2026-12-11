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
std::mutex& ModulesMutex() {
  static std::mutex mutex;
  return mutex;
}

std::vector<ProfileModule>& Modules() {
  static std::vector<ProfileModule> modules;
  return modules;
}

}  // namespace

void RegisterProfileModule(const ProfileModule& module) {
  if (!module.write || !module.reset || !module.set_filename) {
    return;
  }
  std::lock_guard<std::mutex> lock(ModulesMutex());
  std::vector<ProfileModule>& modules = Modules();
  // A module registers once; its runtime is known by its writer.
  if (std::find_if(modules.begin(), modules.end(), [&](const ProfileModule& registered) {
        return registered.write == module.write;
      }) == modules.end()) {
    modules.push_back(module);
  }
}

void WriteProfiles() {
  std::lock_guard<std::mutex> lock(ModulesMutex());
  for (const ProfileModule& module : Modules()) {
    module.write();
    // A later write (the DLL's atexit writer) then merges nothing twice.
    module.reset();
  }
}

void RedirectProfiles(const char* pattern) {
  if (!pattern || !*pattern) {
    return;
  }
  std::lock_guard<std::mutex> lock(ModulesMutex());
  for (const ProfileModule& module : Modules()) {
    module.set_filename(pattern);
  }
}

}  // namespace rex::pgo

// rexruntime's own profile (rexcore is part of it).
REX_PGO_REGISTER_MODULE()
