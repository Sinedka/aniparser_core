#pragma once

#include <api.hpp>
#include <nlohmann/json_fwd.hpp>

#include <array>
#include <filesystem>
#include <functional>
#include <set>

#include "history.hpp"
#include "user_storage.hpp"

class SaveManager {
  public:
  SaveManager();

  yani::Result<aniparser::PersistentState> loadState() const;
  yani::Result<void> saveState(const aniparser::PersistentState &state) const;
  yani::Result<std::optional<nlohmann::json>> loadAppSettings() const;
  yani::Result<void> saveAppSettings(const nlohmann::json &settings) const;
  struct OfflineAnime {
    yani::AnimeResult anime;
    std::string download_title;
    std::set<std::array<std::string, 3>> episodes;
    std::set<std::array<std::string, 3>> watched;
  };
  yani::Result<std::optional<OfflineAnime>>
  loadOfflineAnime(std::int64_t id) const;
  yani::Result<void> removeOfflineAnime(std::int64_t id) const;
  // Serialized by Core's offline mutex, also replayed at startup.
  yani::Result<void> beginRemoval(const OfflineAnime &,
                                  const std::array<std::string, 3> &) const;
  yani::Result<void> recoverRemoval() const;
  void visitOfflineAnime(
      const std::function<void(const yani::AnimeResult &)> &visit) const;
  yani::Result<void> saveOfflineAnime(const OfflineAnime &record) const;
  const std::filesystem::path &dataDirectory() const { return data_directory_; }

  UserStorage &storage() { return storage_; }
  yani::Result<void> saveChange(aniparser::LibraryField,
                                std::int64_t id,
                                const aniparser::PersistentState &) const;

  private:
  yani::Result<aniparser::PersistentState> legacyState() const;
  static std::filesystem::path resolveDataDirectory();
  yani::Result<void> writeStorageFile(const char* filename,
                                      const nlohmann::json &document) const;
  std::filesystem::path data_directory_;
  mutable UserStorage storage_;
  mutable std::optional<yani::ApiError> load_error_;
};
