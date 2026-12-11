/**
 * @file        profile_setting_file_test.cpp
 * @brief       Profile setting replacement and failure preservation
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */

#include <barrier>
#include <chrono>
#include <fstream>
#include <iterator>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "../../../src/system/xam/profile_setting_file.h"

namespace {
struct SettingDirectory {
  std::filesystem::path path =
      std::filesystem::temp_directory_path() /
      ("rex_profile_" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  SettingDirectory() { REQUIRE(std::filesystem::create_directory(path)); }
  ~SettingDirectory() {
    std::error_code ec;
    std::filesystem::remove(path / "setting" / "keep", ec);
    std::filesystem::remove(path / "setting", ec);
    std::filesystem::remove(path, ec);
  }
  std::vector<uint8_t> Read() const {
    std::ifstream file(path / "setting", std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  }
  size_t Entries() const {
    return std::distance(std::filesystem::directory_iterator(path),
                         std::filesystem::directory_iterator());
  }
};
using rex::system::xam::detail::WriteProfileSettingFile;
}  // namespace

TEST_CASE("Profile setting replacement supports existing and empty files",
          "[kernel][profile_file]") {
  SettingDirectory dir;
  const std::vector<uint8_t> old(1024, 0x11), replacement{0x22, 0x33};
  REQUIRE(WriteProfileSettingFile(dir.path / "setting", old));
  REQUIRE(WriteProfileSettingFile(dir.path / "setting", replacement));
  CHECK(dir.Read() == replacement);
  CHECK(dir.Entries() == 1);
  REQUIRE(WriteProfileSettingFile(dir.path / "setting", {}));
  CHECK(dir.Read().empty());
  CHECK(dir.Entries() == 1);
}

TEST_CASE("Failed profile replacement preserves the destination and cleans its sibling",
          "[kernel][profile_file]") {
  SettingDirectory dir;
  REQUIRE(std::filesystem::create_directory(dir.path / "setting"));
  {
    std::ofstream keep(dir.path / "setting" / "keep");
    keep << "old";
  }
  const std::vector<uint8_t> replacement{1, 2, 3};
  CHECK_FALSE(WriteProfileSettingFile(dir.path / "setting", replacement));
  CHECK(std::filesystem::file_size(dir.path / "setting" / "keep") == 3);
  CHECK(dir.Entries() == 1);
  CHECK_FALSE(WriteProfileSettingFile(dir.path / "missing" / "setting", replacement));
  CHECK(dir.Entries() == 1);
}

TEST_CASE("Concurrent profile replacements publish one complete setting",
          "[kernel][profile_file]") {
  SettingDirectory dir;
  const std::vector<uint8_t> a(32768, 0xA1), b(65536, 0xB2);
  for (unsigned iteration = 0; iteration < 16; ++iteration) {
    CAPTURE(iteration);
    bool a_ok = false, b_ok = false;
    std::barrier start(3);
    std::thread first([&] {
      start.arrive_and_wait();
      a_ok = WriteProfileSettingFile(dir.path / "setting", a);
    });
    std::thread second([&] {
      start.arrive_and_wait();
      b_ok = WriteProfileSettingFile(dir.path / "setting", b);
    });
    start.arrive_and_wait();
    first.join();
    second.join();
    REQUIRE(a_ok);
    REQUIRE(b_ok);
    const auto saved = dir.Read();
    CHECK((saved == a || saved == b));
    CHECK(dir.Entries() == 1);
  }
}
