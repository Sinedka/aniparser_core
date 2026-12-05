#pragma once

#include <api.hpp>
#include <nlohmann/json_fwd.hpp>

#include <filesystem>

#include "history.hpp"

class SaveManager {
  public:
  SaveManager();

  yani::Result<aniparser::PersistentState> loadState() const;
  yani::Result<void> saveState(const aniparser::PersistentState &state) const;
  yani::Result<std::optional<nlohmann::json>> loadAppSettings() const;
  yani::Result<void> saveAppSettings(const nlohmann::json &settings) const;
  const std::filesystem::path &dataDirectory() const { return data_directory_; }

  private:
  static std::filesystem::path resolveDataDirectory();
  yani::Result<void> writeStorageFile(const char* filename,
                                      const nlohmann::json &document) const;
  std::filesystem::path data_directory_;
  mutable std::optional<yani::ApiError> load_error_;
};
