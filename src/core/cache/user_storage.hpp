#pragma once
#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>

#include "history.hpp"
struct sqlite3;

// All statements are scoped to the selected profile. Network I/O never runs
// inside a transaction. An in-flight operation is immutable across restarts.
class UserStorage {
  using J = nlohmann::json;
  sqlite3* db = nullptr;
  std::mutex mutex;
  std::string user = "guest";
  J query(const char*, J args = J::array());
  void transaction(const std::function<void()> &);
  bool stageSnapshot(const J &sent, const J &reply);
  void put(std::string key, const J &value);
  void write(const aniparser::PersistentState &);

  public:
  explicit UserStorage(const std::filesystem::path &);
  ~UserStorage();
  UserStorage(const UserStorage &) = delete;
  bool migrated(std::string kind);
  aniparser::PersistentState load();
  std::optional<J> settings();
  void save(const aniparser::PersistentState &);
  void saveSettings(const J &);
  void select(std::string profile, bool merge);
  void eraseInactive(const std::string &profile);
  J episodeAlerts(std::int64_t id = 0);
  void
  saveEpisodeAlert(std::int64_t id, J rule, const J &state, bool importing);
  bool updateEpisodeState(std::int64_t id, std::int64_t seq, const J &state);
  J batch(bool alerts);
  J profile();
  void cacheProfile(const J &profile);
  bool hasPending(bool alerts);
  void saveChange(aniparser::LibraryField, std::int64_t id,
                  const aniparser::PersistentState &);
  bool accept(const J &sent, const J &reply);
  long long lastSync();
};
