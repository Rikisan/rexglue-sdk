/**
 * @file        launcher/settings_test.cpp
 * @brief       Release defaults, key removal and complete settings restoration
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "launcher/launcher_settings.h"

namespace {

struct SettingsFixture {
  std::filesystem::path root;
  SettingsFixture() {
    static std::atomic<unsigned> next{0};
    root = std::filesystem::temp_directory_path() /
           ("rex-launcher-defaults-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
            std::to_string(next++));
    std::filesystem::create_directories(root);
  }
  ~SettingsFixture() {
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
  }
  void Put(const std::string& path, const std::string& text) const {
    std::filesystem::create_directories((root / path).parent_path());
    std::ofstream out(root / path, std::ios::binary);
    out << text;
    REQUIRE(out.good());
  }
  std::string Read(const std::string& path) const {
    std::ifstream in(root / path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  }
};

using rex::launcher::RowState;
using rex::launcher::Settings;

}  // namespace

TEST_CASE("launcher release references must exist and parse", "[launcher][settings]") {
  SettingsFixture files;
  Settings defaults;
  std::string error;
  defaults.Load(files.root / "defaults", {"hardware", "mapping"}, true);
  CHECK_FALSE(defaults.Validate({"hardware", "mapping"}, error));
  CHECK(error.find("hardware.toml") != std::string::npos);

  files.Put("defaults/hardware.toml", "vsync = false\n");
  files.Put("defaults/mapping.toml", "keybind_a = [\n");
  defaults.Load(files.root / "defaults", {"hardware", "mapping"}, true);
  CHECK_FALSE(defaults.Validate({"hardware", "mapping"}, error));
  CHECK(error.find("mapping.toml") != std::string::npos);
  files.Put("defaults/mapping.toml", "# empty mapping is valid\n");
  defaults.Load(files.root / "defaults", {"hardware", "mapping"}, true);
  REQUIRE(defaults.Validate({"hardware", "mapping"}, error));
  CHECK(defaults.Get("hardware", "vsync") == "false");
  CHECK_FALSE(defaults.Get("mapping", "keybind_a"));
}

TEST_CASE("launcher restores complete reference bytes only when saved", "[launcher][settings]") {
  SettingsFixture files;
  const std::string working = "# player\nvsync = true\nextra = 123\n";
  const std::string reference = "# release\r\nvsync = false # checked\r\nunlisted = 42\r\n";
  files.Put("settings/hardware.toml", working);
  files.Put("defaults/hardware.toml", reference);
  Settings settings;
  Settings defaults;
  settings.Load(files.root / "settings", {"hardware"});
  defaults.Load(files.root / "defaults", {"hardware"}, true);
  const std::string staged = defaults.File("hardware")->text;
  CHECK(files.Read("settings/hardware.toml") == working);
  std::string error;
  REQUIRE(settings.Write("hardware", {}, error, {}, &staged));
  CHECK(files.Read("settings/hardware.toml") == reference);
  CHECK(files.Read("defaults/hardware.toml") == reference);
  CHECK_FALSE(settings.Get("hardware", "extra"));
  CHECK(settings.Get("hardware", "unlisted") == "42");
}

TEST_CASE("launcher edits after a full reset apply to the reference", "[launcher][settings]") {
  SettingsFixture files;
  files.Put("settings/hardware.toml", "vsync = true\nplayer_only = 1\n");
  Settings settings;
  settings.Load(files.root / "settings", {"hardware"});
  const std::string reference = "# release\nvsync = false\nremove_me = 2\n";
  std::string error;
  // The player put vsync back to its old saved value after clicking Reset.
  REQUIRE(settings.Write("hardware", {{"vsync", "true"}}, error, {"remove_me"}, &reference));
  CHECK(files.Read("settings/hardware.toml") == "# release\nvsync = true\n");
}

TEST_CASE("launcher partial resets preserve unrelated edits and tables", "[launcher][settings]") {
  SettingsFixture files;
  files.Put("settings/mapping.toml", "keybind_a = \"Space\"\nkeep = 1\n");
  Settings settings;
  settings.Load(files.root / "settings", {"mapping"});
  files.Put("settings/mapping.toml",
            "# hand edit\nkeybind_a = \"Space\"\nkeep = 2\n[table]\nkeybind_a = \"Z\"\n");
  std::string error;
  REQUIRE(settings.Write("mapping", {}, error, {"keybind_a"}));
  CHECK(files.Read("settings/mapping.toml") ==
        "# hand edit\nkeep = 2\n[table]\nkeybind_a = \"Z\"\n");
}

TEST_CASE("launcher full reset can recover a malformed working file", "[launcher][settings]") {
  SettingsFixture files;
  files.Put("settings/hardware.toml", "vsync = [\n");
  Settings settings;
  settings.Load(files.root / "settings", {"hardware"});
  std::string error;
  CHECK_FALSE(settings.Write("hardware", {{"vsync", "true"}}, error));
  const std::string reference = "vsync = false\n";
  REQUIRE(settings.Write("hardware", {}, error, {}, &reference));
  CHECK(settings.File("hardware")->error.empty());
  CHECK(files.Read("settings/hardware.toml") == reference);
}

TEST_CASE("launcher retains its saved state after a failed write", "[launcher][settings]") {
  SettingsFixture files;
  files.Put("settings/hardware.toml", "vsync = true\n");
  Settings settings;
  settings.Load(files.root / "settings", {"hardware"});
  // A directory at the temporary file path forces failure on both platforms.
  std::filesystem::create_directory(files.root / "settings/hardware.toml.tmp");
  std::string error;
  const std::string reference = "vsync = false\n";
  CHECK_FALSE(settings.Write("hardware", {}, error, {}, &reference));
  CHECK(settings.Get("hardware", "vsync") == "true");
  CHECK(files.Read("settings/hardware.toml") == "vsync = true\n");
  std::filesystem::remove(files.root / "settings/hardware.toml.tmp");
  REQUIRE(settings.Write("hardware", {}, error, {}, &reference));
  CHECK(settings.Get("hardware", "vsync") == "false");
}

TEST_CASE("launcher distinguishes absent, explicit and empty settings", "[launcher][settings]") {
  RowState state(std::optional<std::string>("false"), "false");
  state.Restore(std::nullopt, "false");
  CHECK(state.Changed());
  CHECK_FALSE(state.present);
  state.Set("false");
  CHECK_FALSE(state.Changed());

  RowState absent(std::nullopt, "false");
  absent.Restore(std::optional<std::string>("false"), "false");
  CHECK(absent.Changed());
  CHECK(absent.present);

  RowState binding(std::optional<std::string>("\"Space\""), "\"Space\"");
  binding.Restore(std::optional<std::string>("\"\""), "\"Space\"");
  CHECK(binding.present);
  CHECK(binding.current == "\"\"");
  binding.Restore(std::nullopt, "\"Space\"");
  CHECK_FALSE(binding.present);
  CHECK(binding.current == "\"Space\"");
}
