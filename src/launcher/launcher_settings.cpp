/**
 * @file        launcher/launcher_settings.cpp
 * @brief       The title's settings files: read root values, write edits in place
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "launcher_settings.h"

#include <fstream>
#include <iterator>
#include <system_error>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/filesystem.h>

namespace rex::launcher {

namespace {

std::optional<std::string> ReadText(const std::filesystem::path& path) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec)) {
    return std::nullopt;
  }
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return std::nullopt;
  }
  std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  return file.bad() ? std::nullopt : std::optional<std::string>(std::move(text));
}

// Temporary file and rename, so an interrupted write can't leave half a file.
bool WriteText(const std::filesystem::path& path, const std::string& text, std::string& error) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::filesystem::path temp = path;
  temp += ".tmp";
  {
    std::ofstream file(temp, std::ios::binary | std::ios::trunc);
    if (!file) {
      error = fmt::format("Can't write {}", rex::path_to_utf8(temp));
      return false;
    }
    file << text;
    file.flush();
    if (!file) {
      error = fmt::format("Can't write {}", rex::path_to_utf8(temp));
      std::filesystem::remove(temp, ec);
      return false;
    }
  }
  std::filesystem::rename(temp, path, ec);
  if (ec) {
    error = fmt::format("Can't replace {}: {}", rex::path_to_utf8(path), ec.message());
    std::filesystem::remove(temp, ec);
    return false;
  }
  return true;
}

SettingsFile ParseFile(const std::filesystem::path& path, const std::string& text) {
  SettingsFile file;
  file.path = path;
  file.text = text;
  file.exists = true;
  std::vector<std::string> dropped;
  const std::string deduplicated = rex::cvar::DropEarlierConfigDuplicates(text, dropped);
  try {
    const toml::table root = toml::parse(deduplicated, rex::path_to_utf8(path));
    for (const auto& [key, node] : root) {
      if (auto value = NodeToValueText(node)) {
        file.values.emplace(std::string(key.str()), std::move(*value));
      }
    }
  } catch (const toml::parse_error& e) {
    file.error = fmt::format("{} can't be read (line {}: {})", rex::path_to_utf8(path),
                             e.source().begin.line, e.description());
  }
  return file;
}

}  // namespace

void Settings::Load(const std::filesystem::path& settings_dir,
                    const std::vector<std::string>& names, bool required) {
  settings_dir_ = settings_dir;
  files_.clear();
  for (const std::string& name : names) {
    SettingsFile file;
    file.path = settings_dir / rex::to_path(name + ".toml");
    const auto text = ReadText(file.path);
    if (text) {
      file = ParseFile(file.path, *text);
    } else {
      std::error_code ec;
      if (required || std::filesystem::exists(file.path, ec) || ec) {
        file.error = fmt::format("Can't read {}", rex::path_to_utf8(file.path));
      }
    }
    files_.emplace(name, std::move(file));
  }
}

bool Settings::Validate(const std::vector<std::string>& names, std::string& error) const {
  for (const auto& name : names) {
    const SettingsFile* file = File(name);
    if (!file || !file->exists || !file->error.empty()) {
      error = file && !file->error.empty() ? file->error
                                           : fmt::format("Missing reference file: {}.toml", name);
      return false;
    }
  }
  return true;
}

const SettingsFile* Settings::File(const std::string& name) const {
  auto it = files_.find(name);
  return it == files_.end() ? nullptr : &it->second;
}

std::optional<ValueText> Settings::Get(const std::string& file, const std::string& key) const {
  const SettingsFile* settings_file = File(file);
  if (!settings_file) {
    return std::nullopt;
  }
  auto it = settings_file->values.find(key);
  if (it == settings_file->values.end()) {
    return std::nullopt;
  }
  return it->second;
}

bool Settings::Write(const std::string& file, const std::vector<rex::cvar::ConfigEdit>& edits,
                     std::string& error, const std::vector<std::string>& removals,
                     const std::string* replacement) {
  auto it = files_.find(file);
  if (it == files_.end()) {
    SettingsFile settings_file;
    settings_file.path = settings_dir_ / rex::to_path(file + ".toml");
    it = files_.emplace(file, std::move(settings_file)).first;
  }
  SettingsFile& settings_file = it->second;
  if (!replacement && !settings_file.error.empty()) {
    error = settings_file.error;
    return false;
  }
  std::string text;
  if (replacement) {
    text = *replacement;
  } else {
    // Re-read: edits made by hand while the launcher was open stay.
    const auto latest = ReadText(settings_file.path);
    std::error_code ec;
    if (!latest && (std::filesystem::exists(settings_file.path, ec) || ec)) {
      error = fmt::format("Can't read {}", rex::path_to_utf8(settings_file.path));
      return false;
    }
    text = latest.value_or("");
  }
  try {
    text = rex::cvar::RemoveConfigKeys(text, removals);
    if (!edits.empty()) {
      text = rex::cvar::EditConfigText(text, edits);
    }
  } catch (const toml::parse_error& e) {
    error =
        fmt::format("Can't edit {}: {}", rex::path_to_utf8(settings_file.path), e.description());
    return false;
  }
  SettingsFile updated = ParseFile(settings_file.path, text);
  if (!updated.error.empty()) {
    error = updated.error;
    return false;
  }
  if (!WriteText(settings_file.path, text, error)) {
    return false;
  }
  settings_file = std::move(updated);
  return true;
}

}  // namespace rex::launcher
