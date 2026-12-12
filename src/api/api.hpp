#pragma once
#include <cpr/cpr.h>

#include <expected>
#include <future>
#include <optional>
#include <string>
#include <vector>

#include "models.hpp"
#include "types.hpp"

namespace yani {

struct ApiError {
  int status = 0;
  std::string message;
  nlohmann::json data;
  bool network_failure = false;

  bool retryableNetwork() const {
    return network_failure || status == 408 || status == 429 || status == 500 ||
           status == 502 || status == 503 || status == 504;
  }
};

ApiError requestError(const cpr::Response &response, std::string message);

const std::string BASE_URL = "https://api.yani.tv/";

template <typename T> using Result = std::expected<T, ApiError>;

Result<AnimeResult> getAnime(std::string_view alias_or_id,
                             bool need_videos = false);

Result<std::vector<SearchResult>> searchTitles(const SearchInput &input);

Result<std::vector<CatalogGenre>> getGenres();

Result<FeedResponse> getFeed();

// Resolve the AniLibria alias stored in yani.tv Anime metadata and return its
// sorted episodes with available HLS qualities.
Result<nlohmann::json> getAnilibriaVideos(std::int64_t anime_id);

Result<nlohmann::json> get(std::string_view path,
                           const cpr::Parameters &params = {});

// Asynchronous variants return immediately; call future.get() to obtain the
// same Result type as the corresponding synchronous function.
std::future<Result<nlohmann::json>> getAsync(std::string path,
                                             cpr::Parameters params = {});
std::future<Result<AnimeResult>> getAnimeAsync(std::string alias_or_id,
                                               bool need_videos = false);
std::future<Result<std::vector<SearchResult>>>
searchTitlesAsync(SearchInput input);
std::future<Result<FeedResponse>> getFeedAsync();

} // namespace yani
