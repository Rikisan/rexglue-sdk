/**
 * @file        codegen/manifest_stamp_test.cpp
 * @brief       The manifest's sdk_version stamp leaves an up-to-date manifest
 *              alone
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <rex/codegen/manifest.h>

namespace fs = std::filesystem;
using rex::codegen::ManifestConfig;

namespace {

std::string ReadBytes(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), {});
}

void WriteBytes(const fs::path& path, const std::string& bytes) {
  std::ofstream out(path, std::ios::binary);
  out << bytes;
}

}  // namespace

// wwe2k14-recomp full/124: the manifest is an input of the codegen depfile, so
// rewriting it after the build stamp left the codegen step out of date at
// every build.
TEST_CASE("Stamping a manifest with its own sdk_version leaves the file alone",
          "[codegen][manifest]") {
  const fs::path dir = fs::temp_directory_path() / "rexglue_manifest_stamp_test";
  fs::remove_all(dir);
  fs::create_directories(dir);
  const fs::path manifest = dir / "game.toml";

  SECTION("unchanged version: same bytes, line endings included") {
    const std::string bytes = "[project]\r\nname = \"game\"\r\nsdk_version = \"1.2.3\"\r\n";
    WriteBytes(manifest, bytes);
    const fs::file_time_type before = fs::last_write_time(manifest);
    REQUIRE(ManifestConfig::WriteSdkVersionStamp(manifest, "1.2.3"));
    CHECK(ReadBytes(manifest) == bytes);
    CHECK(fs::last_write_time(manifest) == before);
  }

  SECTION("another version is written") {
    WriteBytes(manifest, "[project]\nname = \"game\"\nsdk_version = \"1.2.2\"\n");
    REQUIRE(ManifestConfig::WriteSdkVersionStamp(manifest, "1.2.3"));
    CHECK(ReadBytes(manifest) == "[project]\nname = \"game\"\nsdk_version = \"1.2.3\"\n");
  }

  std::error_code ec;
  fs::remove_all(dir, ec);
}
