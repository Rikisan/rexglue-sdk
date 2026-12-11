/**
 * @file        cvar_test.cpp
 * @brief       Unit tests for the cvar system
 *
 * @copyright   Copyright (c) 2026 Tom Clay
 * @license     BSD 3-Clause License
 */

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <rex/cvar.h>
#include <rex/cvar_file.h>

// Test cvars
REXCVAR_DEFINE_BOOL(test_bool_flag, false, "Test", "Test boolean flag");
REXCVAR_DEFINE_INT32(test_int32_flag, 42, "Test", "Test int32 flag");
REXCVAR_DEFINE_STRING(test_string_flag, "default", "Test", "Test string flag");
REXCVAR_DEFINE_DOUBLE(test_double_flag, 3.14, "Test", "Test double flag");
REXCVAR_DEFINE_INT32(test_ranged_flag, 5, "Test", "Test ranged flag").range(1, 10);
REXCVAR_DEFINE_STRING(test_enum_flag, "low", "Test", "Test enum-like flag")
    .allowed({"low", "medium", "high"});
REXCVAR_DEFINE_STRING(test_init_only_flag, "initial", "Test", "Init-only flag")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(test_restart_flag, false, "Test", "Requires restart")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
// Only for the SetDefaultValue test: its default is changed for the whole run.
REXCVAR_DEFINE_INT32(test_app_default_flag, 10, "TestAppDefault", "App default test flag")
    .range(0, 100);

// Command dispatch test fixtures.
static int g_noarg_cmd_calls = 0;
static std::string g_args_cmd_received;
REXCVAR_DEFINE_COMMAND(
    test_noarg_cmd, []() { ++g_noarg_cmd_calls; }, "Test", "No-arg test command");
REXCVAR_DEFINE_COMMAND_ARGS(
    test_args_cmd, [](std::string_view a) { g_args_cmd_received = std::string(a); }, "Test",
    "Arg test command");

TEST_CASE("cvar registry stores flag metadata", "[cvar]") {
  auto flags = rex::cvar::ListFlags();

  SECTION("Flags are registered") {
    REQUIRE(flags.size() > 0);

    bool found_bool = false;
    bool found_int32 = false;
    bool found_string = false;

    for (const auto& name : flags) {
      if (name == "test_bool_flag")
        found_bool = true;
      if (name == "test_int32_flag")
        found_int32 = true;
      if (name == "test_string_flag")
        found_string = true;
    }

    CHECK(found_bool);
    CHECK(found_int32);
    CHECK(found_string);
  }
}

TEST_CASE("cvar REXCVAR_SET and REXCVAR_GET macros", "[cvar]") {
  SECTION("Set and get boolean flag") {
    REXCVAR_SET(test_bool_flag, true);
    CHECK(REXCVAR_GET(test_bool_flag) == true);

    REXCVAR_SET(test_bool_flag, false);
    CHECK(REXCVAR_GET(test_bool_flag) == false);
  }

  SECTION("Set and get int32 flag") {
    REXCVAR_SET(test_int32_flag, 123);
    CHECK(REXCVAR_GET(test_int32_flag) == 123);
  }

  SECTION("Set and get string flag") {
    REXCVAR_SET(test_string_flag, "hello world");
    CHECK(REXCVAR_GET(test_string_flag) == "hello world");
  }

  SECTION("Set and get double flag") {
    REXCVAR_SET(test_double_flag, 2.718);
    CHECK(REXCVAR_GET(test_double_flag) == Catch::Approx(2.718));
  }
}

TEST_CASE("cvar SetFlagByName and GetFlagByName string API", "[cvar]") {
  SECTION("Set and get by name with string conversion") {
    REQUIRE(rex::cvar::SetFlagByName("test_bool_flag", "true"));
    CHECK(rex::cvar::GetFlagByName("test_bool_flag") == "true");

    REQUIRE(rex::cvar::SetFlagByName("test_int32_flag", "456"));
    CHECK(rex::cvar::GetFlagByName("test_int32_flag") == "456");

    REQUIRE(rex::cvar::SetFlagByName("test_string_flag", "test value"));
    CHECK(rex::cvar::GetFlagByName("test_string_flag") == "test value");
  }

  SECTION("Unknown flag returns false") {
    CHECK_FALSE(rex::cvar::SetFlagByName("nonexistent_flag", "value"));
    CHECK(rex::cvar::GetFlagByName("nonexistent_flag").empty());
  }
}

TEST_CASE("cvar boolean parsing accepts multiple formats", "[cvar]") {
  // This test specifically tests the string-based SetFlagByName API
  // which parses string representations into native types
  SECTION("true values") {
    rex::cvar::SetFlagByName("test_bool_flag", "true");
    CHECK(REXCVAR_GET(test_bool_flag) == true);

    rex::cvar::SetFlagByName("test_bool_flag", "1");
    CHECK(REXCVAR_GET(test_bool_flag) == true);

    rex::cvar::SetFlagByName("test_bool_flag", "yes");
    CHECK(REXCVAR_GET(test_bool_flag) == true);
  }

  SECTION("false values") {
    rex::cvar::SetFlagByName("test_bool_flag", "false");
    CHECK(REXCVAR_GET(test_bool_flag) == false);

    rex::cvar::SetFlagByName("test_bool_flag", "0");
    CHECK(REXCVAR_GET(test_bool_flag) == false);

    rex::cvar::SetFlagByName("test_bool_flag", "no");
    CHECK(REXCVAR_GET(test_bool_flag) == false);
  }
}

TEST_CASE("cvar ListFlagsByCategory", "[cvar]") {
  auto test_flags = rex::cvar::ListFlagsByCategory("Test");

  CHECK(test_flags.size() >= 4);

  bool found = false;
  for (const auto& name : test_flags) {
    if (name == "test_bool_flag") {
      found = true;
      break;
    }
  }
  CHECK(found);
}

TEST_CASE("cvar GetFlagInfo returns metadata", "[cvar]") {
  auto* info = rex::cvar::GetFlagInfo("test_int32_flag");

  REQUIRE(info != nullptr);
  CHECK(info->name == "test_int32_flag");
  CHECK(info->type == rex::cvar::FlagType::Int32);
  CHECK(info->category == "Test");
  CHECK(info->default_value == "42");
  CHECK(info->lifecycle == rex::cvar::Lifecycle::kHotReload);

  SECTION("Unknown flag returns nullptr") {
    CHECK(rex::cvar::GetFlagInfo("nonexistent") == nullptr);
  }
}

TEST_CASE("cvar TOML config loading", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  auto temp_dir = std::filesystem::temp_directory_path();
  auto config_path = temp_dir / "test_config.toml";

  SECTION("Load flat config") {
    std::ofstream file(config_path);
    file << "test_bool_flag = true\n";
    file << "test_int32_flag = 999\n";
    file << "test_string_flag = \"from config\"\n";
    file.close();

    // Set initial values using REXCVAR_SET
    REXCVAR_SET(test_bool_flag, false);
    REXCVAR_SET(test_int32_flag, 0);
    REXCVAR_SET(test_string_flag, "");

    rex::cvar::LoadConfig(config_path);

    CHECK(REXCVAR_GET(test_bool_flag) == true);
    CHECK(REXCVAR_GET(test_int32_flag) == 999);
    CHECK(REXCVAR_GET(test_string_flag) == "from config");

    std::filesystem::remove(config_path);
  }

  SECTION("Nonexistent config is handled gracefully") {
    auto missing = temp_dir / "nonexistent.toml";
    rex::cvar::LoadConfig(missing);
  }
}

TEST_CASE("cvar config replays values for flags registered after loading", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  auto config_path = std::filesystem::temp_directory_path() / "test_deferred_cvar.toml";
  {
    std::ofstream file(config_path);
    file << "test_deferred_flag = \"F10\"\n";
  }

  rex::cvar::LoadConfig(config_path);
  char argv0[] = "cvar_test";
  char* argv[] = {argv0};
  rex::cvar::Init(1, argv);
  std::string value = "F7";
  {
    rex::cvar::FlagRegistrar registrar({
        .name = "test_deferred_flag",
        .type = rex::cvar::FlagType::String,
        .category = "Test",
        .description = "Late registered test flag",
        .setter =
            [&value](std::string_view new_value) {
              value = new_value;
              return true;
            },
        .getter = [&value]() { return value; },
        .default_value = "F7",
    });

    CHECK(value == "F10");
  }

  std::filesystem::remove(config_path);
  rex::cvar::testing::ResetAllForTesting();
}

namespace {

void SetTestEnv(const char* name, const char* value) {
#ifdef _WIN32
  _putenv_s(name, value);
#else
  if (*value == '\0') {
    unsetenv(name);
  } else {
    setenv(name, value, 1);
  }
#endif
}

}  // namespace

TEST_CASE("cvar source precedence", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  auto config_path = std::filesystem::temp_directory_path() / "test_precedence.toml";
  {
    std::ofstream file(config_path);
    file << "test_string_flag = \"from config\"\n";
    file << "test_int32_flag = 111\n";
  }

  SECTION("Command line beats the config file regardless of load order") {
    char argv0[] = "cvar_test";
    char arg1[] = "--test_string_flag=from cmdline";
    char* argv[] = {argv0, arg1};
    rex::cvar::Init(2, argv);

    rex::cvar::LoadConfig(config_path);

    CHECK(REXCVAR_GET(test_string_flag) == "from cmdline");
    CHECK(rex::cvar::GetFlagSource("test_string_flag") == rex::cvar::Source::kCommandLine);

    // A flag the command line did not mention still takes the config value
    CHECK(REXCVAR_GET(test_int32_flag) == 111);
    CHECK(rex::cvar::GetFlagSource("test_int32_flag") == rex::cvar::Source::kConfig);
  }

  SECTION("Command line beats the environment") {
    SetTestEnv("REX_TEST_INT32_FLAG", "222");

    char argv0[] = "cvar_test";
    char arg1[] = "--test_int32_flag=333";
    char* argv[] = {argv0, arg1};
    rex::cvar::Init(2, argv);
    rex::cvar::ApplyEnvironment();

    CHECK(REXCVAR_GET(test_int32_flag) == 333);
    CHECK(rex::cvar::GetFlagSource("test_int32_flag") == rex::cvar::Source::kCommandLine);

    SetTestEnv("REX_TEST_INT32_FLAG", "");
  }

  SECTION("Environment beats the config file") {
    SetTestEnv("REX_TEST_INT32_FLAG", "222");

    rex::cvar::ApplyEnvironment();
    rex::cvar::LoadConfig(config_path);

    CHECK(REXCVAR_GET(test_int32_flag) == 222);
    CHECK(rex::cvar::GetFlagSource("test_int32_flag") == rex::cvar::Source::kEnvironment);

    SetTestEnv("REX_TEST_INT32_FLAG", "");
  }

  SECTION("Runtime writes beat every startup source") {
    char argv0[] = "cvar_test";
    char arg1[] = "--test_string_flag=from cmdline";
    char* argv[] = {argv0, arg1};
    rex::cvar::Init(2, argv);

    REQUIRE(rex::cvar::SetFlagByName("test_string_flag", "from console"));
    CHECK(REXCVAR_GET(test_string_flag) == "from console");
    CHECK(rex::cvar::GetFlagSource("test_string_flag") == rex::cvar::Source::kRuntime);
  }

  SECTION("An empty command-line value applies and keeps the other arguments") {
    char argv0[] = "cvar_test";
    char arg1[] = "--test_int32_flag=333";
    char arg2[] = "--test_string_flag=";
    char* argv[] = {argv0, arg1, arg2};
    rex::cvar::Init(3, argv);

    rex::cvar::LoadConfig(config_path);

    CHECK(REXCVAR_GET(test_string_flag).empty());
    CHECK(rex::cvar::GetFlagSource("test_string_flag") == rex::cvar::Source::kCommandLine);
    CHECK(REXCVAR_GET(test_int32_flag) == 333);
  }

  SECTION("Boolean negation from the command line beats the config file") {
    {
      std::ofstream file(config_path);
      file << "test_bool_flag = true\n";
    }

    char argv0[] = "cvar_test";
    char arg1[] = "--no-test_bool_flag";
    char* argv[] = {argv0, arg1};
    rex::cvar::Init(2, argv);

    rex::cvar::LoadConfig(config_path);

    CHECK(REXCVAR_GET(test_bool_flag) == false);
  }

  std::filesystem::remove(config_path);
  rex::cvar::testing::ResetAllForTesting();
}

TEST_CASE("cvar precedence holds for flags registered after startup", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  auto config_path = std::filesystem::temp_directory_path() / "test_late_precedence.toml";
  {
    std::ofstream file(config_path);
    file << "test_late_flag = \"from config\"\n";
  }

  rex::cvar::LoadConfig(config_path);

  char argv0[] = "cvar_test";
  char arg1[] = "--test_late_flag=from cmdline";
  char* argv[] = {argv0, arg1};
  rex::cvar::Init(2, argv);

  std::string value = "default";
  {
    rex::cvar::FlagRegistrar registrar({
        .name = "test_late_flag",
        .type = rex::cvar::FlagType::String,
        .category = "Test",
        .description = "Late registered flag",
        .setter =
            [&value](std::string_view new_value) {
              value = new_value;
              return true;
            },
        .getter = [&value]() { return value; },
        .default_value = "default",
    });

    CHECK(value == "from cmdline");
  }

  std::filesystem::remove(config_path);
  rex::cvar::testing::ResetAllForTesting();
}

TEST_CASE("cvar runtime value set before registration becomes the default", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  auto config_path = std::filesystem::temp_directory_path() / "test_late_runtime.toml";
  {
    std::ofstream file(config_path);
    file << "test_late_config_wins = \"from config\"\n";
  }
  rex::cvar::LoadConfig(config_path);
  char argv0[] = "cvar_test";
  char* argv[] = {argv0};
  rex::cvar::Init(1, argv);

  CHECK(rex::cvar::GetFlagSource("test_late_config_wins") == rex::cvar::Source::kConfig);
  CHECK(rex::cvar::GetFlagSource("test_late_runtime") == rex::cvar::Source::kDefault);
  CHECK(rex::cvar::SetFlagByName("test_late_runtime", "from app"));
  CHECK(rex::cvar::SetFlagByName("test_late_config_wins", "from app"));

  auto make_flag = [](const char* name, std::string& value) {
    return rex::cvar::FlagEntry{
        .name = name,
        .type = rex::cvar::FlagType::String,
        .category = "Test",
        .description = "Late registered flag",
        .setter =
            [&value](std::string_view new_value) {
              value = new_value;
              return true;
            },
        .getter = [&value]() { return value; },
        .default_value = "default",
    };
  };
  std::string runtime_value = "default";
  std::string config_value = "default";
  {
    rex::cvar::FlagRegistrar runtime_flag(make_flag("test_late_runtime", runtime_value));
    rex::cvar::FlagRegistrar config_flag(make_flag("test_late_config_wins", config_value));

    CHECK(runtime_value == "from app");
    CHECK(rex::cvar::GetFlagSource("test_late_runtime") == rex::cvar::Source::kDefault);
    CHECK(config_value == "from config");
  }

  std::filesystem::remove(config_path);
  rex::cvar::testing::ResetAllForTesting();
}

TEST_CASE("cvar range validation", "[cvar]") {
  SECTION("Value within range succeeds") {
    REQUIRE(rex::cvar::SetFlagByName("test_ranged_flag", "5"));
    CHECK(REXCVAR_GET(test_ranged_flag) == 5);

    REQUIRE(rex::cvar::SetFlagByName("test_ranged_flag", "1"));
    CHECK(REXCVAR_GET(test_ranged_flag) == 1);

    REQUIRE(rex::cvar::SetFlagByName("test_ranged_flag", "10"));
    CHECK(REXCVAR_GET(test_ranged_flag) == 10);
  }

  SECTION("Value outside range fails") {
    REXCVAR_SET(test_ranged_flag, 5);  // Reset to known value

    CHECK_FALSE(rex::cvar::SetFlagByName("test_ranged_flag", "0"));
    CHECK(REXCVAR_GET(test_ranged_flag) == 5);  // Unchanged

    CHECK_FALSE(rex::cvar::SetFlagByName("test_ranged_flag", "11"));
    CHECK(REXCVAR_GET(test_ranged_flag) == 5);  // Unchanged
  }
}

TEST_CASE("cvar allowed values validation", "[cvar]") {
  SECTION("Allowed value succeeds") {
    REQUIRE(rex::cvar::SetFlagByName("test_enum_flag", "low"));
    CHECK(REXCVAR_GET(test_enum_flag) == "low");

    REQUIRE(rex::cvar::SetFlagByName("test_enum_flag", "medium"));
    CHECK(REXCVAR_GET(test_enum_flag) == "medium");

    REQUIRE(rex::cvar::SetFlagByName("test_enum_flag", "high"));
    CHECK(REXCVAR_GET(test_enum_flag) == "high");
  }

  SECTION("Disallowed value fails") {
    REXCVAR_SET(test_enum_flag, "low");  // Reset

    CHECK_FALSE(rex::cvar::SetFlagByName("test_enum_flag", "ultra"));
    CHECK(REXCVAR_GET(test_enum_flag) == "low");  // Unchanged
  }
}

TEST_CASE("cvar lifecycle enforcement", "[cvar]") {
  // Note: This test must run before FinalizeInit is called elsewhere,
  // or use testing utilities to reset state

  SECTION("InitOnly flag can be set before finalization") {
    // Assuming not finalized yet in test context
    if (!rex::cvar::IsFinalized()) {
      REQUIRE(rex::cvar::SetFlagByName("test_init_only_flag", "modified"));
      CHECK(REXCVAR_GET(test_init_only_flag) == "modified");
    }
  }
}

TEST_CASE("cvar restart tracking", "[cvar]") {
  // Clear any existing pending flags
  rex::cvar::ClearPendingRestartFlags();

  SECTION("Changing RequiresRestart flag tracks it") {
    auto pending = rex::cvar::GetPendingRestartFlags();
    CHECK(pending.empty());

    REQUIRE(rex::cvar::SetFlagByName("test_restart_flag", "true"));

    pending = rex::cvar::GetPendingRestartFlags();
    REQUIRE(pending.size() == 1);
    CHECK(pending[0] == "test_restart_flag");
  }

  SECTION("ClearPendingRestartFlags clears the list") {
    rex::cvar::SetFlagByName("test_restart_flag", "true");
    CHECK_FALSE(rex::cvar::GetPendingRestartFlags().empty());

    rex::cvar::ClearPendingRestartFlags();
    CHECK(rex::cvar::GetPendingRestartFlags().empty());
  }
}

TEST_CASE("cvar ListFlagsByLifecycle", "[cvar]") {
  auto init_only = rex::cvar::ListFlagsByLifecycle(rex::cvar::Lifecycle::kInitOnly);
  auto restart = rex::cvar::ListFlagsByLifecycle(rex::cvar::Lifecycle::kRequiresRestart);

  bool found_init =
      std::find(init_only.begin(), init_only.end(), "test_init_only_flag") != init_only.end();
  bool found_restart =
      std::find(restart.begin(), restart.end(), "test_restart_flag") != restart.end();

  CHECK(found_init);
  CHECK(found_restart);
}

TEST_CASE("cvar reset and diff utilities", "[cvar]") {
  SECTION("HasNonDefaultValue detects changes") {
    REXCVAR_SET(test_int32_flag, 42);  // Reset to default
    CHECK_FALSE(rex::cvar::HasNonDefaultValue("test_int32_flag"));

    REXCVAR_SET(test_int32_flag, 100);
    CHECK(rex::cvar::HasNonDefaultValue("test_int32_flag"));
  }

  SECTION("ResetToDefault restores default value") {
    REXCVAR_SET(test_int32_flag, 100);
    CHECK(REXCVAR_GET(test_int32_flag) == 100);

    rex::cvar::ResetToDefault("test_int32_flag");
    CHECK(REXCVAR_GET(test_int32_flag) == 42);
  }

  SECTION("ListModifiedFlags returns changed flags") {
    REXCVAR_SET(test_int32_flag, 42);    // Default
    REXCVAR_SET(test_bool_flag, false);  // Default

    auto modified = rex::cvar::ListModifiedFlags();
    bool found_int =
        std::find(modified.begin(), modified.end(), "test_int32_flag") != modified.end();
    CHECK_FALSE(found_int);

    REXCVAR_SET(test_int32_flag, 999);
    modified = rex::cvar::ListModifiedFlags();
    found_int = std::find(modified.begin(), modified.end(), "test_int32_flag") != modified.end();
    CHECK(found_int);
  }
}

TEST_CASE("cvar testing utilities", "[cvar]") {
  SECTION("ResetAllForTesting resets state") {
    REXCVAR_SET(test_int32_flag, 999);
    rex::cvar::testing::ResetAllForTesting();
    CHECK(REXCVAR_GET(test_int32_flag) == 42);  // Back to default
  }
}

TEST_CASE("cvar TOML serialization", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  REXCVAR_SET(test_int32_flag, 999);
  REXCVAR_SET(test_string_flag, "custom");

  auto toml = rex::cvar::SerializeToTOML();

  // Should contain modified flags
  CHECK(toml.find("test_int32_flag = 999") != std::string::npos);
  CHECK(toml.find("test_string_flag = \"custom\"") != std::string::npos);

  // Should not contain flags at default
  CHECK(toml.find("test_bool_flag") == std::string::npos);
}

// A string the writer does not escape makes LoadConfig reject the whole file,
// and every saved setting silently reverts to its default.
TEST_CASE("cvar SaveConfig round-trips strings that need escaping", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  auto config_path = std::filesystem::temp_directory_path() / "test_escaped_strings.toml";
  const std::string value = "Z:\\home\\user \"quoted\" it's\nline\ttab\x01\x7f";

  REXCVAR_SET(test_string_flag, value);
  REXCVAR_SET(test_int32_flag, 7);
  rex::cvar::SaveConfig(config_path);

  rex::cvar::testing::ResetAllForTesting();
  rex::cvar::LoadConfig(config_path);

  CHECK(REXCVAR_GET(test_string_flag) == value);
  CHECK(REXCVAR_GET(test_int32_flag) == 7);

  std::filesystem::remove(config_path);
}

TEST_CASE("cvar metadata integration test", "[cvar][integration]") {
  rex::cvar::testing::ResetAllForTesting();

  SECTION("Full metadata workflow") {
    // 1. Verify metadata is queryable
    auto* info = rex::cvar::GetFlagInfo("test_ranged_flag");
    REQUIRE(info != nullptr);
    CHECK(info->constraints.min.value_or(0) == 1);
    CHECK(info->constraints.max.value_or(0) == 10);

    // 2. Verify validation works (set to valid non-default value, then invalid)
    CHECK(rex::cvar::SetFlagByName("test_ranged_flag", "7"));
    CHECK_FALSE(rex::cvar::SetFlagByName("test_ranged_flag", "100"));

    // 3. Verify change tracking (value 7 is different from default 5)
    CHECK(rex::cvar::HasNonDefaultValue("test_ranged_flag"));

    // 4. Verify reset works
    rex::cvar::ResetToDefault("test_ranged_flag");
    CHECK_FALSE(rex::cvar::HasNonDefaultValue("test_ranged_flag"));
  }
}

// Additional test cvars for extended coverage
REXCVAR_DEFINE_INT64(test_int64_flag, 1000000000LL, "Test", "Test int64 flag");
REXCVAR_DEFINE_UINT32(test_uint32_flag, 42u, "Test", "Test uint32 flag");
REXCVAR_DEFINE_UINT64(test_uint64_flag, 999999999999ULL, "Test", "Test uint64 flag");
REXCVAR_DEFINE_STRING(test_validated_flag, "valid", "Test", "Custom validated flag")
    .validator([](std::string_view v) { return v.size() >= 3; });
REXCVAR_DEFINE_BOOL(test_debug_flag, false, "Test", "Debug-only flag").debug_only();
REXCVAR_DEFINE_STRING(test_category_flag, "value", "TestCategory", "For category filter test");

TEST_CASE("cvar INT64/UINT32/UINT64 types", "[cvar]") {
  SECTION("INT64 get/set") {
    REXCVAR_SET(test_int64_flag, 9876543210LL);
    CHECK(REXCVAR_GET(test_int64_flag) == 9876543210LL);

    REQUIRE(rex::cvar::SetFlagByName("test_int64_flag", "-123456789"));
    CHECK(REXCVAR_GET(test_int64_flag) == -123456789LL);
  }

  SECTION("UINT32 get/set") {
    REXCVAR_SET(test_uint32_flag, 4000000000u);
    CHECK(REXCVAR_GET(test_uint32_flag) == 4000000000u);

    REQUIRE(rex::cvar::SetFlagByName("test_uint32_flag", "123"));
    CHECK(REXCVAR_GET(test_uint32_flag) == 123u);
  }

  SECTION("UINT64 get/set") {
    REXCVAR_SET(test_uint64_flag, 18446744073709551000ULL);
    CHECK(REXCVAR_GET(test_uint64_flag) == 18446744073709551000ULL);

    REQUIRE(rex::cvar::SetFlagByName("test_uint64_flag", "999"));
    CHECK(REXCVAR_GET(test_uint64_flag) == 999ULL);
  }
}

TEST_CASE("cvar custom validator", "[cvar]") {
  SECTION("Valid value passes") {
    REQUIRE(rex::cvar::SetFlagByName("test_validated_flag", "abc"));
    CHECK(REXCVAR_GET(test_validated_flag) == "abc");

    REQUIRE(rex::cvar::SetFlagByName("test_validated_flag", "long_string"));
    CHECK(REXCVAR_GET(test_validated_flag) == "long_string");
  }

  SECTION("Invalid value fails") {
    REXCVAR_SET(test_validated_flag, "valid");

    // Too short (less than 3 chars)
    CHECK_FALSE(rex::cvar::SetFlagByName("test_validated_flag", "ab"));
    CHECK(REXCVAR_GET(test_validated_flag) == "valid");  // Unchanged

    CHECK_FALSE(rex::cvar::SetFlagByName("test_validated_flag", "x"));
    CHECK(REXCVAR_GET(test_validated_flag) == "valid");  // Unchanged
  }
}

TEST_CASE("cvar debug_only flag", "[cvar]") {
  auto* info = rex::cvar::GetFlagInfo("test_debug_flag");
  REQUIRE(info != nullptr);
  CHECK(info->is_debug_only == true);

  // Non-debug flag should have is_debug_only = false
  auto* non_debug = rex::cvar::GetFlagInfo("test_bool_flag");
  REQUIRE(non_debug != nullptr);
  CHECK(non_debug->is_debug_only == false);
}

TEST_CASE("cvar ScopedLifecycleOverride", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  // Finalize to lock init-only flags
  rex::cvar::FinalizeInit();
  CHECK(rex::cvar::IsFinalized());

  SECTION("Init-only blocked after finalization") {
    CHECK_FALSE(rex::cvar::SetFlagByName("test_init_only_flag", "blocked"));
  }

  SECTION("ScopedLifecycleOverride allows modification") {
    {
      rex::cvar::testing::ScopedLifecycleOverride override;
      REQUIRE(rex::cvar::SetFlagByName("test_init_only_flag", "overridden"));
      CHECK(REXCVAR_GET(test_init_only_flag) == "overridden");
    }
    // After scope, should be blocked again
    CHECK_FALSE(rex::cvar::SetFlagByName("test_init_only_flag", "blocked_again"));
  }

  rex::cvar::testing::ResetAllForTesting();
}

TEST_CASE("cvar ResetAllToDefaults", "[cvar]") {
  // Modify several flags
  REXCVAR_SET(test_bool_flag, true);
  REXCVAR_SET(test_int32_flag, 999);
  REXCVAR_SET(test_string_flag, "modified");

  CHECK(REXCVAR_GET(test_bool_flag) == true);
  CHECK(REXCVAR_GET(test_int32_flag) == 999);
  CHECK(REXCVAR_GET(test_string_flag) == "modified");

  rex::cvar::ResetAllToDefaults();

  CHECK(REXCVAR_GET(test_bool_flag) == false);
  CHECK(REXCVAR_GET(test_int32_flag) == 42);
  CHECK(REXCVAR_GET(test_string_flag) == "default");
}

TEST_CASE("cvar SerializeToTOML with category filter", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  // Modify flags in different categories
  REXCVAR_SET(test_int32_flag, 123);           // Category: Test
  REXCVAR_SET(test_category_flag, "changed");  // Category: TestCategory

  SECTION("Filter by category returns only that category") {
    auto test_toml = rex::cvar::SerializeToTOML("Test");
    auto category_toml = rex::cvar::SerializeToTOML("TestCategory");

    CHECK(test_toml.find("test_int32_flag") != std::string::npos);
    CHECK(test_toml.find("test_category_flag") == std::string::npos);

    CHECK(category_toml.find("test_category_flag") != std::string::npos);
    CHECK(category_toml.find("test_int32_flag") == std::string::npos);
  }
}

TEST_CASE("cvar SaveConfig", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  auto temp_dir = std::filesystem::temp_directory_path();
  auto save_path = temp_dir / "test_save_config.toml";

  // Clean up any existing file
  std::filesystem::remove(save_path);

  SECTION("SaveConfig writes modified flags to file") {
    REXCVAR_SET(test_int32_flag, 777);
    REXCVAR_SET(test_string_flag, "saved_value");

    rex::cvar::SaveConfig(save_path);

    // Verify file exists and contains expected content
    REQUIRE(std::filesystem::exists(save_path));

    std::string content;
    {
      std::ifstream file(save_path);
      content =
          std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    }

    CHECK(content.find("test_int32_flag = 777") != std::string::npos);
    CHECK(content.find("test_string_flag = \"saved_value\"") != std::string::npos);

    std::filesystem::remove(save_path);
  }

  SECTION("SaveConfig creates the folders of a new path") {
    auto folder = temp_dir / "test_save_config_folder";
    std::filesystem::remove_all(folder);
    auto nested_path = folder / "nested" / "config.toml";
    REXCVAR_SET(test_int32_flag, 778);

    rex::cvar::SaveConfig(nested_path);

    CHECK(std::filesystem::exists(nested_path));
    std::filesystem::remove_all(folder);
  }

  SECTION("SaveConfig replaces an existing file and leaves no temporary file") {
    {
      std::ofstream old_file(save_path);
      old_file << "stale content that is not even TOML [[[\n";
    }
    REXCVAR_SET(test_int32_flag, 778);

    rex::cvar::SaveConfig(save_path);

    std::string content;
    {
      std::ifstream file(save_path);
      content =
          std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    }
    CHECK(content.find("test_int32_flag = 778") != std::string::npos);
    CHECK(content.find("stale content") == std::string::npos);
    auto temp_path = save_path;
    temp_path += ".tmp";
    CHECK_FALSE(std::filesystem::exists(temp_path));

    std::filesystem::remove(save_path);
  }

  SECTION("SaveConfig with no modifications creates no file or empty") {
    rex::cvar::testing::ResetAllForTesting();
    rex::cvar::SaveConfig(save_path);
    // Either file doesn't exist or is minimal (just header comment)
  }
}

namespace {

std::string ReadTextFile(const std::filesystem::path& path) {
  std::ifstream file(path);
  return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

}  // namespace

// rexglue PR #524 (cod3 0042): a command-line value is a one-off for that run.
TEST_CASE("cvar SaveConfig keeps the file's value for a command-line flag", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  auto config_path = std::filesystem::temp_directory_path() / "test_one_off_config.toml";
  auto save_path = std::filesystem::temp_directory_path() / "test_one_off_saved.toml";
  {
    std::ofstream file(config_path);
    file << "test_string_flag = \"from file\"\n";
    file << "test_int32_flag = 111\n";
  }
  char argv0[] = "cvar_test";
  char arg1[] = "--test_string_flag=one-off";
  char arg2[] = "--test_double_flag=2.5";
  char* argv[] = {argv0, arg1, arg2};
  rex::cvar::Init(3, argv);
  rex::cvar::LoadConfig(config_path);
  REQUIRE(REXCVAR_GET(test_string_flag) == "one-off");
  CHECK(rex::cvar::GetConfigFileValue("test_string_flag") == "from file");
  CHECK_FALSE(rex::cvar::GetConfigFileValue("test_double_flag").has_value());

  rex::cvar::SaveConfig(save_path);
  std::string content = ReadTextFile(save_path);
  CHECK(content.find("test_string_flag = \"from file\"") != std::string::npos);
  CHECK(content.find("one-off") == std::string::npos);
  CHECK(content.find("test_int32_flag = 111") != std::string::npos);
  // Not in the file before: stays out.
  CHECK(content.find("test_double_flag") == std::string::npos);

  // Changed while the app runs: saved over the command-line value.
  REXCVAR_SET(test_string_flag, "changed in app");
  rex::cvar::SaveConfig(save_path);
  content = ReadTextFile(save_path);
  CHECK(content.find("test_string_flag = \"changed in app\"") != std::string::npos);

  std::filesystem::remove(config_path);
  std::filesystem::remove(save_path);
}

TEST_CASE("cvar SaveConfig keeps lines of flags nobody registered", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  auto config_path = std::filesystem::temp_directory_path() / "test_unknown_lines.toml";
  {
    std::ofstream file(config_path);
    file << "plugin_only_setting = \"kept\"\n";
    file << "another_plugin_number = 5\n";
  }
  rex::cvar::LoadConfig(config_path);
  REXCVAR_SET(test_int32_flag, 9);
  rex::cvar::SaveConfig(config_path);

  const std::string content = ReadTextFile(config_path);
  CHECK(content.find("test_int32_flag = 9") != std::string::npos);
  CHECK(content.find("plugin_only_setting = \"kept\"") != std::string::npos);
  CHECK(content.find("another_plugin_number = 5") != std::string::npos);

  std::filesystem::remove(config_path);
}

TEST_CASE("RemoveConfigKeys restores the absence of root settings", "[cvar]") {
  using rex::cvar::RemoveConfigKeys;
  SECTION("all duplicates are removed, tables and CRLF stay") {
    const std::string text =
        "# settings\r\nkey = 1\r\nkeep = 2\r\nkey = 3 # last\r\n"
        "[table]\r\nkey = 4\r\n";
    CHECK(RemoveConfigKeys(text, {"key"}) == "# settings\r\nkeep = 2\r\n[table]\r\nkey = 4\r\n");
  }
  SECTION("quoted keys and multiline values are whole assignments") {
    const std::string text = "\"key\" = \"\"\"first\nsecond\"\"\" # comment\nkeep = 2";
    CHECK(RemoveConfigKeys(text, {"key"}) == "keep = 2");
  }
  SECTION("key-looking lines and table headers inside strings stay") {
    const std::string text = "keep = '''\nkey = 1\n[table]\n'''\nkey = 2\n";
    CHECK(RemoveConfigKeys(text, {"key"}) == "keep = '''\nkey = 1\n[table]\n'''\n");
  }
  SECTION("multiline arrays are removed and unrelated keys are untouched") {
    CHECK(RemoveConfigKeys("key = [\n1,\n2]\nkeep = 3\n", {"key"}) == "keep = 3\n");
    CHECK(RemoveConfigKeys("keep = 3", {"key"}) == "keep = 3");
    CHECK(RemoveConfigKeys("key = 1", {"key"}).empty());
    CHECK(RemoveConfigKeys("", {"key"}).empty());
  }
}

TEST_CASE("EditConfigText changes only the edited values", "[cvar]") {
  using rex::cvar::ConfigEdit;
  using rex::cvar::EditConfigText;

  SECTION("A value is replaced in place, comment, spacing and other lines kept") {
    const std::string text =
        "# header comment\n"
        "\n"
        "  vsync   =  true   # keep me\n"
        "resolution_scale = 2\n";
    CHECK(EditConfigText(text, {ConfigEdit{"vsync", "false"}}) ==
          "# header comment\n"
          "\n"
          "  vsync   =  false   # keep me\n"
          "resolution_scale = 2\n");
  }

  SECTION("A string with a # inside and a comment after it") {
    const std::string text = "name = \"a # b\" # comment\n";
    CHECK(EditConfigText(text, {ConfigEdit{"name", "\"c\""}}) == "name = \"c\" # comment\n");
  }

  SECTION("A missing setting is added at the end, a final newline added") {
    CHECK(EditConfigText("a = 1", {ConfigEdit{"b", "2"}}) == "a = 1\nb = 2\n");
    CHECK(EditConfigText("", {ConfigEdit{"b", "2"}}) == "b = 2\n");
  }

  SECTION("A setting written twice: the last line, the one the loader uses, changes") {
    CHECK(EditConfigText("a = 1\na = 2\n", {ConfigEdit{"a", "3"}}) == "a = 1\na = 3\n");
  }

  SECTION("Tables stay as they are; a new setting goes after the root's last setting") {
    const std::string text =
        "a = 1\n"
        "# about the table\n"
        "[table]\n"
        "a = 5\n";
    CHECK(EditConfigText(text, {ConfigEdit{"a", "2"}, ConfigEdit{"b", "3"}}) ==
          "a = 2\n"
          "b = 3\n"
          "# about the table\n"
          "[table]\n"
          "a = 5\n");
  }

  SECTION("CRLF files keep CRLF, new lines included") {
    CHECK(EditConfigText("a = 1\r\nb = 2\r\n", {ConfigEdit{"b", "4"}, ConfigEdit{"c", "5"}}) ==
          "a = 1\r\nb = 4\r\nc = 5\r\n");
  }

  SECTION("Nothing to edit: the text comes back unchanged") {
    const std::string text = "# only a comment\nkey = [1, 2] # array\n";
    CHECK(EditConfigText(text, {}) == text);
    CHECK(EditConfigText(text, {ConfigEdit{"key", "[3]"}}) ==
          "# only a comment\nkey = [3] # array\n");
  }
}

TEST_CASE("cvar SaveConfig edits a loaded settings file in place", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  auto config_path = std::filesystem::temp_directory_path() / "test_in_place_config.toml";
  {
    std::ofstream file(config_path, std::ios::binary);
    file << "# Hand-written settings\n"
            "\n"
            "test_int32_flag = 5   # five\n"
            "test_double_flag = 2.5\n"
            "test_bool_flag = true\n"
            "plugin_only_setting = \"kept\"\n";
  }
  rex::cvar::LoadConfig(config_path);
  REQUIRE(REXCVAR_GET(test_int32_flag) == 5);

  REXCVAR_SET(test_int32_flag, 6);
  REXCVAR_SET(test_bool_flag, false);  // the default: the line stays, with false
  REXCVAR_SET(test_string_flag, "new");
  rex::cvar::SaveConfig(config_path);

  CHECK(ReadTextFile(config_path) ==
        "# Hand-written settings\n"
        "\n"
        "test_int32_flag = 6   # five\n"
        "test_double_flag = 2.5\n"
        "test_bool_flag = false\n"
        "plugin_only_setting = \"kept\"\n"
        "test_string_flag = \"new\"\n");

  // Saving again without a change leaves the file alone.
  rex::cvar::SaveConfig(config_path);
  CHECK(ReadTextFile(config_path).find("test_int32_flag = 6   # five") != std::string::npos);

  rex::cvar::testing::ResetAllForTesting();
  rex::cvar::LoadConfig(config_path);
  CHECK(REXCVAR_GET(test_int32_flag) == 6);
  CHECK(REXCVAR_GET(test_bool_flag) == false);
  CHECK(REXCVAR_GET(test_string_flag) == "new");
  CHECK(REXCVAR_GET(test_double_flag) == Catch::Approx(2.5));

  std::filesystem::remove(config_path);
}

TEST_CASE("cvar SaveConfig puts each setting back into the file it came from", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  const auto dir = std::filesystem::temp_directory_path();
  const auto hardware = dir / "test_two_files_hardware.toml";
  const auto mapping = dir / "test_two_files_mapping.toml";
  {
    std::ofstream file(hardware, std::ios::binary);
    file << "test_int32_flag = 1\n";
  }
  {
    std::ofstream file(mapping, std::ios::binary);
    file << "# input\ntest_string_flag = \"keys\"\n";
  }
  rex::cvar::LoadConfig(hardware);
  rex::cvar::LoadConfig(mapping);

  REXCVAR_SET(test_int32_flag, 2);
  REXCVAR_SET(test_string_flag, "other keys");
  REXCVAR_SET(test_double_flag, 1.5);  // in neither file: goes to the file saved to
  rex::cvar::SaveConfig(hardware);

  CHECK(ReadTextFile(hardware) == "test_int32_flag = 2\ntest_double_flag = 1.5\n");
  CHECK(ReadTextFile(mapping) == "# input\ntest_string_flag = \"other keys\"\n");

  std::filesystem::remove(hardware);
  std::filesystem::remove(mapping);
}

TEST_CASE("cvar SetDefaultValue makes an app default", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  REQUIRE(rex::cvar::SetDefaultValue("test_app_default_flag", "20"));
  CHECK(REXCVAR_GET(test_app_default_flag) == 20);
  // At the app's default: not written.
  CHECK(rex::cvar::SerializeToTOML("TestAppDefault").empty());
  // The SDK's old default is now a choice of its own, and is written.
  REXCVAR_SET(test_app_default_flag, 10);
  CHECK(rex::cvar::SerializeToTOML("TestAppDefault") == "test_app_default_flag = 10\n");
  rex::cvar::ResetToDefault("test_app_default_flag");
  CHECK(REXCVAR_GET(test_app_default_flag) == 20);

  CHECK_FALSE(rex::cvar::SetDefaultValue("test_app_default_flag", "1000"));
  CHECK_FALSE(rex::cvar::SetDefaultValue("no_such_flag_anywhere", "1"));
}

TEST_CASE("cvar LoadConfig reads a config under a non-ASCII folder", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  // Cyrillic and Japanese: path::string() would give toml++ ANSI bytes on
  // Windows, or throw for characters outside the code page.
  const auto dir =
      std::filesystem::temp_directory_path() / std::filesystem::path(u8"rex_профиль_日本語");
  const auto config_path = dir / "config.toml";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  {
    std::ofstream file(config_path);
    file << "test_int32_flag = 4242\n";
  }

  rex::cvar::LoadConfig(config_path);
  CHECK(REXCVAR_GET(test_int32_flag) == 4242);

  std::filesystem::remove_all(dir, ec);
  rex::cvar::testing::ResetAllForTesting();
}

TEST_CASE("cvar ApplyEnvironment", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();

  // Note: This test modifies the environment, which may affect other tests
  // In practice, environment application happens once at startup

  SECTION("Environment variables are applied with REX_ prefix") {
// Set environment variable
#ifdef _WIN32
    _putenv_s("REX_TEST_INT32_FLAG", "12345");
#else
    setenv("REX_TEST_INT32_FLAG", "12345", 1);
#endif

    rex::cvar::ApplyEnvironment();

    CHECK(REXCVAR_GET(test_int32_flag) == 12345);

// Clean up
#ifdef _WIN32
    _putenv_s("REX_TEST_INT32_FLAG", "");
#else
    unsetenv("REX_TEST_INT32_FLAG");
#endif
  }
}

TEST_CASE("cvar InvokeCommand dispatches commands", "[cvar]") {
  SECTION("no-arg command is invoked") {
    g_noarg_cmd_calls = 0;
    REQUIRE(rex::cvar::InvokeCommand("test_noarg_cmd", ""));
    CHECK(g_noarg_cmd_calls == 1);
  }
  SECTION("arg command receives its arguments") {
    g_args_cmd_received.clear();
    REQUIRE(rex::cvar::InvokeCommand("test_args_cmd", "hello world"));
    CHECK(g_args_cmd_received == "hello world");
  }
  SECTION("non-command name returns false") {
    CHECK_FALSE(rex::cvar::InvokeCommand("test_bool_flag", "x"));
  }
  SECTION("missing name returns false") {
    CHECK_FALSE(rex::cvar::InvokeCommand("does_not_exist", ""));
  }
}

TEST_CASE("RedactHomePath hides the home directory", "[cvar]") {
  using rex::cvar::RedactHomePath;
  CHECK(RedactHomePath("C:\\Users\\Bob\\saves", "C:\\Users\\Bob") == "~\\saves");
  CHECK(RedactHomePath("c:/users/bob/saves", "C:\\Users\\Bob\\") == "~/saves");
  CHECK(RedactHomePath("/home/bob", "/home/bob") == "~");
  CHECK(RedactHomePath("/home/bob2/saves", "/home/bob") == "/home/bob2/saves");
  CHECK(RedactHomePath("/home/bob/a;/home/bob/b", "/home/bob") == "~/a;~/b");
  CHECK(RedactHomePath("D:/games", "") == "D:/games");
}

TEST_CASE("DescribeFlags splits changed settings from the rest", "[cvar]") {
  const auto contains = [](const std::vector<std::string>& lines, std::string_view line) {
    return std::find(lines.begin(), lines.end(), line) != lines.end();
  };
  rex::cvar::ResetToDefault("test_string_flag");
  CHECK(contains(rex::cvar::DescribeFlags(false), "test_string_flag = default (default)"));

  REQUIRE(rex::cvar::SetFlagByName("test_string_flag", "changed"));
  CHECK(contains(rex::cvar::DescribeFlags(true), "test_string_flag = changed (runtime)"));
  CHECK_FALSE(contains(rex::cvar::DescribeFlags(false), "test_string_flag = changed (runtime)"));
  rex::cvar::ResetToDefault("test_string_flag");

  for (const auto modified : {false, true}) {
    for (const auto& line : rex::cvar::DescribeFlags(modified)) {
      CHECK_FALSE(line.starts_with("test_noarg_cmd"));
    }
  }
}

// Declaration order is registration order: the repeated flag comes before the
// last one, which a throw in the repeated flag's callback used to skip.
REXCVAR_DEFINE_STRING(test_repeated_flag, "default", "Test", "Given twice on the command line");
REXCVAR_DEFINE_STRING(test_after_repeated_flag, "default", "Test", "Registered after it");

TEST_CASE("cvar repeated command line switch: the last wins, later ones still apply", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();
  char argv0[] = "cvar_test";
  char arg1[] = "--test_repeated_flag=first";
  char arg2[] = "--test_repeated_flag=second";
  char arg3[] = "--test_after_repeated_flag=applied";
  char* argv[] = {argv0, arg1, arg2, arg3};
  rex::cvar::Init(4, argv);
  CHECK(REXCVAR_GET(test_repeated_flag) == "second");
  CHECK(REXCVAR_GET(test_after_repeated_flag) == "applied");
  rex::cvar::testing::ResetAllForTesting();
}

TEST_CASE("config duplicates: earlier lines of a repeated key are dropped per table", "[cvar]") {
  std::vector<std::string> dropped;
  const std::string text =
      "a = 1\n"
      "b = 2\n"
      "a = 3\n"
      "[GPU]\n"
      "a = 4\n"
      "x = 5\n"
      "x = 6\n";
  CHECK(rex::cvar::DropEarlierConfigDuplicates(text, dropped) ==
        "b = 2\n"
        "a = 3\n"
        "[GPU]\n"
        "a = 4\n"
        "x = 6\n");
  CHECK(dropped == std::vector<std::string>{"a", "x"});

  dropped.clear();
  const std::string clean = "# comment\nkey = \"v\"\n[T]\nkey = 1";
  CHECK(rex::cvar::DropEarlierConfigDuplicates(clean, dropped) == clean);
  CHECK(dropped.empty());
}

TEST_CASE("config load: a repeated key is read with its last value and reported", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();
  auto config_path = std::filesystem::temp_directory_path() / "test_config_duplicates.toml";
  {
    std::ofstream file(config_path, std::ios::trunc);
    file << "test_int32_flag = 11\n";
    file << "test_bool_flag = true\n";
    file << "test_int32_flag = 7\n";
  }
  rex::cvar::LoadConfig(config_path);
  CHECK(REXCVAR_GET(test_int32_flag) == 7);
  CHECK(REXCVAR_GET(test_bool_flag) == true);
  const auto reports = rex::cvar::GetConfigLoadReports();
  REQUIRE(reports.size() == 1);
  CHECK(reports[0].kind == rex::cvar::ConfigLoadReport::Kind::kDuplicates);
  CHECK(reports[0].duplicate_keys == std::vector<std::string>{"test_int32_flag"});
  std::filesystem::remove(config_path);
  rex::cvar::testing::ResetAllForTesting();
}

TEST_CASE("config load: an unreadable file is kept as .bad and defaults apply", "[cvar]") {
  rex::cvar::testing::ResetAllForTesting();
  auto config_path = std::filesystem::temp_directory_path() / "test_config_unreadable.toml";
  auto bad_path = config_path;
  bad_path += ".bad";
  std::filesystem::remove(bad_path);
  const std::string text = "test_int32_flag = 12\ntest_bool_flag = = true\n";
  {
    std::ofstream file(config_path, std::ios::binary | std::ios::trunc);
    file << text;
  }
  REXCVAR_SET(test_int32_flag, 42);
  rex::cvar::LoadConfig(config_path);
  CHECK(REXCVAR_GET(test_int32_flag) == 42);
  const auto reports = rex::cvar::GetConfigLoadReports();
  REQUIRE(reports.size() == 1);
  CHECK(reports[0].kind == rex::cvar::ConfigLoadReport::Kind::kUnreadable);
  CHECK(reports[0].line == 2);
  CHECK_FALSE(reports[0].error.empty());
  CHECK(reports[0].bad_copy == bad_path);
  {
    std::ifstream bad(bad_path, std::ios::binary);
    const std::string copied{std::istreambuf_iterator<char>(bad), std::istreambuf_iterator<char>()};
    CHECK(copied == text);
  }
  std::filesystem::remove(config_path);
  std::filesystem::remove(bad_path);
  rex::cvar::testing::ResetAllForTesting();
}
