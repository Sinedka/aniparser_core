#pragma once

#include <core.hpp>
#include <nlohmann/json.hpp>

#include <functional>
#include <string_view>
#include <vector>

#include "video_extractor.hpp"

// Application facade. It exposes API models and value types to IPC clients;
// storage and refresh policy stay encapsulated in Core.
class Server {
  public:
  using AnimeCallback = Core::AnimeCallback;
  using AnimeSubscriptionId = Core::AnimeSubscriptionId;
  using SearchCallback = Core::SearchCallback;
  using SearchPageCallback = Core::SearchPageCallback;
  using ErrorCallback = Core::ErrorCallback;
  using FeedCallback = Core::FeedCallback;
  using HistoryCallback = Core::HistoryCallback;
  using HistorySubscriptionId = Core::HistorySubscriptionId;
  using HistorySnapshot = Core::HistorySnapshot;

  explicit Server(Core &core) : core_(core) {}

  nlohmann::json accountCommand(const nlohmann::json &j) {
    return core_.accountCommand(j);
  }
  nlohmann::json episodeAlerts(const nlohmann::json &request) {
    return core_.episodeAlerts(request);
  }
  void checkEpisodeAlert(std::int64_t id, Core::AlertReply reply) {
    core_.checkEpisodeAlert(id, std::move(reply));
  }
  void flushSync() { core_.flushSync(); }
  std::uint64_t subscribeSync(Core::SyncCallback cb) {
    return core_.subscribeSync(std::move(cb));
  }
  void unsubscribeSync(std::uint64_t id) { core_.unsubscribeSync(id); }
  Core::AppSettingsSnapshot getAppSettings() const {
    return core_.getAppSettings();
  }
  yani::Result<Core::AppSettingsSnapshot>
  updateAppSettings(const nlohmann::json &patch, bool ifUnset) {
    return core_.updateAppSettings(patch, ifUnset);
  }
  std::uint64_t subscribeAppSettings(Core::AppSettingsCallback callback) {
    return core_.subscribeAppSettings(std::move(callback));
  }
  void unsubscribeAppSettings(std::uint64_t id) { core_.unsubscribeAppSettings(id); }

  yani::Result<void> setDownloadWatched(std::int64_t anime_id,
                                        const std::vector<std::string> &paths,
                                        bool watched) {
    return core_.setDownloadWatched(anime_id, paths, watched);
  }
  nlohmann::json listDownloads() { return core_.listDownloads(); }
  yani::Result<void> interruptDownload(std::int64_t id) {
    return core_.interruptDownload(id);
  }
  yani::Result<void> removeDownload(std::int64_t anime_id,
                                    const std::string &path) {
    return core_.removeDownload(anime_id, path);
  }
  yani::Result<Core::DownloadStatus> getDownloadStatus(std::int64_t id) const {
    return core_.getDownloadStatus(id);
  }
  yani::Result<std::int64_t>
  downloadVideos(std::int64_t anime_id,
                 const std::string &player,
                 const std::string &dubber,
                 const std::vector<std::string> &episodes,
                 bool sequential = false) {
    return core_.downloadVideos(anime_id, player, dubber, episodes, sequential);
  }

  AnimeSubscriptionId subscribeAnime(std::int64_t anime_id,
                                     AnimeCallback callback,
                                     bool* refreshing = nullptr);
  bool unsubscribeAnime(AnimeSubscriptionId subscription_id);
  bool animeNeedsRefresh(std::int64_t anime_id) const;
  bool animeIsLoaded(std::int64_t anime_id) const;

  bool subscribeSearch(yani::SearchInput params,
                       SearchCallback callback,
                       ErrorCallback on_error = {},
                       bool* refreshing = nullptr);
  bool subscribeSearch(yani::SearchInput params,
                       std::vector<Core::SearchCollection> excluded,
                       SearchPageCallback callback,
                       ErrorCallback on_error = {},
                       bool* refreshing = nullptr);
  bool searchPageNeedsRefresh(const yani::SearchInput &params) const;
  yani::Result<std::vector<yani::CatalogGenre>> getGenres() const;
  bool subscribeFeed(FeedCallback callback,
                     ErrorCallback on_error = {},
                     bool* refreshing = nullptr);
  bool feedNeedsRefresh() const;

  yani::Result<bool> addHistory(std::int64_t anime_id);
  yani::Result<bool> removeHistory(std::int64_t anime_id);
  yani::Result<bool> updateAnimeSaveData(Core::AnimeSaveData data);
  yani::Result<bool> removeAnimeSaveData(std::int64_t anime_id);
  std::optional<Core::AnimeSaveData>
  getAnimeSaveData(std::int64_t anime_id) const;
  std::vector<Core::HistoryEntry> getHistory() const;
  HistorySnapshot getHistorySnapshot(std::size_t offset = 0,
                                     std::size_t limit = 20) const;
  std::uint64_t getHistoryRevision() const;
  HistorySubscriptionId subscribeHistory(HistoryCallback callback,
                                         std::size_t offset = 0,
                                         std::size_t limit = 20);
  void cancelHistorySubscription(HistorySubscriptionId subscription_id);

  yani::Result<bool> addFavorite(std::int64_t anime_id);
  yani::Result<bool> removeFavorite(std::int64_t anime_id);
  bool isFavorite(std::int64_t anime_id) const;
  int getStatus(std::int64_t anime_id) const;
  Core::AnimeUserState getAnimeUserState(std::int64_t anime_id) const;
  HistorySnapshot getFavoritesSnapshot(std::size_t offset = 0,
                                       std::size_t limit = 20) const;
  std::uint64_t getFavoritesRevision() const;
  HistorySubscriptionId subscribeFavorites(HistoryCallback callback,
                                           std::size_t offset = 0,
                                           std::size_t limit = 20);
  void cancelFavoritesSubscription(HistorySubscriptionId subscription_id);

#define DECLARE_ANIME_STATUS(Name)                                             \
  yani::Result<bool> add##Name(std::int64_t anime_id);                         \
  yani::Result<bool> remove##Name(std::int64_t anime_id);                      \
  bool is##Name(std::int64_t anime_id) const;                                  \
  HistorySnapshot get##Name##Snapshot(std::size_t offset = 0,                  \
                                      std::size_t limit = 20) const;           \
  std::uint64_t get##Name##Revision() const;                                   \
  HistorySubscriptionId subscribe##Name(HistoryCallback callback,              \
                                        std::size_t offset = 0,                \
                                        std::size_t limit = 20);               \
  void cancel##Name##Subscription(HistorySubscriptionId subscription_id);
  DECLARE_ANIME_STATUS(Planned)
  DECLARE_ANIME_STATUS(Watched)
  DECLARE_ANIME_STATUS(Completed)
  DECLARE_ANIME_STATUS(Dropped)
#undef DECLARE_ANIME_STATUS

  static nlohmann::json animeToJson(const yani::AnimeResult &anime);
  static nlohmann::json
  historyToJson(const std::vector<Core::HistoryItem> &history);
  static nlohmann::json animeSaveDataToJson(const Core::AnimeSaveData &data);

  yani::Result<std::string> getVideo(std::string_view iframe,
                                     std::string_view quality = "720");
  yani::Result<std::vector<yani::VideoQuality>>
  getVideoOptions(std::string_view iframe);
  yani::Result<nlohmann::json> getAnilibriaVideos(std::int64_t anime_id);

  private:
  Core &core_;
};
