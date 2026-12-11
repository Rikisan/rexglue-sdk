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

// One instrumented module's profile runtime: each SDK module (rexruntime, the
// GPU plugins, the rexglue tool) links its own copy of it.
struct ProfileModule {
  int (*write)();                     // __llvm_profile_write_file
  void (*reset)();                    // __llvm_profile_reset_counters
  void (*set_filename)(const char*);  // __llvm_profile_set_filename
};

// REXGLUE_PGO=GENERATE: every instrumented SDK module registers its profile
// runtime here when it loads (REX_PGO_REGISTER_MODULE), since the app leaves
// through std::_Exit, which skips the runtime's atexit writer.
void RegisterProfileModule(const ProfileModule& module);

// Writes the profile of every registered module, then zeroes its counters;
// nothing outside GENERATE builds. Before the app's hard exit (rex_app.cpp).
// The zeroing matters: each module merges into its own raw file (%m), and a
// DLL's own atexit writer still runs when the process ends after std::_Exit
// (DLL_PROCESS_DETACH), which merged every count a second time.
void WriteProfiles();

// Sends the profile of every registered module to `pattern` (an LLVM profile
// file name; %m keeps one file per module) instead of the build's raw folder.
// For processes whose run is not training data for the game, such as the
// rexglue tool running codegen inside the instrumented build.
void RedirectProfiles(const char* pattern);

}  // namespace rex::pgo

// Once in one source file of each SDK module (shared library or executable).
#if defined(REXGLUE_PGO_GENERATE)
extern "C" int __llvm_profile_write_file(void);
extern "C" void __llvm_profile_reset_counters(void);
extern "C" void __llvm_profile_set_filename(const char*);
#define REX_PGO_REGISTER_MODULE()                                                          \
  namespace {                                                                              \
  [[maybe_unused]] const bool rex_pgo_module_registered_ =                                 \
      (::rex::pgo::RegisterProfileModule({&__llvm_profile_write_file,                      \
                                          &__llvm_profile_reset_counters,                  \
                                          &__llvm_profile_set_filename}),                  \
       true);                                                                              \
  }
#else
#define REX_PGO_REGISTER_MODULE()
#endif
