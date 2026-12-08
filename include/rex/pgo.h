/**
 * @file        rex/pgo.h
 * @brief       Profile writers of the SDK's instrumented modules (REXGLUE_PGO=GENERATE)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

namespace rex::pgo {

// A module's profile runtime writer (__llvm_profile_write_file).
using ProfileWriter = int (*)();

// REXGLUE_PGO=GENERATE: every instrumented SDK module (rexruntime, the GPU
// plugins) has its own copy of the profile runtime and registers its writer
// here when it loads (REX_PGO_REGISTER_MODULE), since the app leaves through
// std::_Exit, which skips the runtime's atexit writer.
void RegisterProfileWriter(ProfileWriter writer);

// Writes the profile of every registered module; nothing outside GENERATE
// builds. Before the app's hard exit (rex_app.cpp).
void WriteProfiles();

}  // namespace rex::pgo

// Once in one source file of each SDK module (shared library or executable).
#if defined(REXGLUE_PGO_GENERATE)
extern "C" int __llvm_profile_write_file(void);
#define REX_PGO_REGISTER_MODULE()                                                          \
  namespace {                                                                              \
  [[maybe_unused]] const bool rex_pgo_module_registered_ =                                 \
      (::rex::pgo::RegisterProfileWriter(&__llvm_profile_write_file), true);              \
  }
#else
#define REX_PGO_REGISTER_MODULE()
#endif
