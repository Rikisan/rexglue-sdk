/**
 * @file        launcher/launcher_settings.h
 * @brief       The title's settings files: read root values, write edits in place
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/cvar_file.h>

#include "launcher_manifest.h"

namespace rex::launcher {

struct SettingsFile {
  std::filesystem::path path;
  std::unordered_map<std::string, ValueText> values;  // root keys, as the loader reads them
  std::string text;  // complete snapshot, including comments and line endings
  bool exists = false;
  std::string error;  // set when the file can't be read: nothing is written to it
};

// Keep absence distinct from an explicit value equal to the displayed
// fallback. Reset may remove an override without changing what the UI shows.
struct RowState {
  ValueText current;
  ValueText saved;
  bool present = false;
  bool saved_present = false;

  RowState() = default;
  RowState(const std::optional<ValueText>& value, const ValueText& fallback)
      : current(value.value_or(fallback)),
        saved(current),
        present(value.has_value()),
        saved_present(present) {}

  bool Changed() const {
    return present != saved_present || (present && !SameValue(current, saved));
  }
  void Set(ValueText value) {
    current = std::move(value);
    present = true;
  }
  void Restore(const std::optional<ValueText>& value, const ValueText& fallback) {
    current = value.value_or(fallback);
    present = value.has_value();
  }
};

class Settings {
 public:
  // Reads settings/<name>.toml for each name.
  void Load(const std::filesystem::path& settings_dir, const std::vector<std::string>& names,
            bool required = false);

  // All requested reference files must exist and parse before a reset starts.
  bool Validate(const std::vector<std::string>& names, std::string& error) const;

  const SettingsFile* File(const std::string& name) const;
  std::optional<ValueText> Get(const std::string& file, const std::string& key) const;

  // Edits the file in place (rex::cvar::EditConfigText): only these lines
  // change. A file that doesn't exist yet is created. Removals erase root
  // overrides; replacement supplies a complete reference snapshot instead
  // of the current file, with edits/removals then applied on top. A complete
  // replacement can recover an unreadable or malformed working config.
  bool Write(const std::string& file, const std::vector<rex::cvar::ConfigEdit>& edits,
             std::string& error, const std::vector<std::string>& removals = {},
             const std::string* replacement = nullptr);

 private:
  std::filesystem::path settings_dir_;
  std::map<std::string, SettingsFile> files_;
};

}  // namespace rex::launcher
