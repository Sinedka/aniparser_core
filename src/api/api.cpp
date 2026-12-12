#include "api.hpp"
// IWYU pragma: begin_exports
#include "json.hpp"
// IWYU pragma: end_exports

#include <array>
#include <charconv>
#include <chrono>
#include <exception>
#include <limits>
#include <memory>
#include <type_traits>

namespace yani {

ApiError requestError(const cpr::Response &response, std::string message) {
  ApiError error{.status = static_cast<int>(response.status_code),
                 .message = std::move(message)};
  using enum cpr::ErrorCode;
  switch (response.error.code) {
  case COULDNT_RESOLVE_PROXY:
  case COULDNT_RESOLVE_HOST:
  case COULDNT_CONNECT:
  case OPERATION_TIMEDOUT:
  case PARTIAL_FILE:
  case GOT_NOTHING:
  case SEND_ERROR:
  case RECV_ERROR:
  case SSL_CONNECT_ERROR:
  case PEER_FAILED_VERIFICATION:
  case HTTP2:
  case HTTP2_STREAM:
  case HTTP3:
  case QUIC_CONNECT_ERROR:
    error.network_failure = true;
    break;
  default:
    break;
  }
  return error;
}

namespace {

std::string join(const std::vector<std::string> &values) {
  std::string result;

  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0) result += ',';

    result += values[i];
  }

  return result;
}

template <typename T> std::string queryValue(const T &value) {
  if constexpr (std::is_same_v<T, bool>) {

    return value ? "true" : "false";

  } else if constexpr (std::is_floating_point_v<T>) {

    std::array<char, 128> buffer{};
    const auto result = std::to_chars(
        buffer.data(), buffer.data() + buffer.size(), value,
        std::chars_format::general, std::numeric_limits<T>::max_digits10);
    if (result.ec != std::errc{})
      throw std::runtime_error("Failed to format floating-point query value");
    return {buffer.data(), result.ptr};

  } else if constexpr (std::is_arithmetic_v<T>) {

    return std::to_string(value);

  } else if constexpr (std::is_same_v<T, std::string>) {

    return value;

  } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {

    return join(value);

  } else if constexpr (std::is_same_v<T, std::vector<std::int64_t>>) {

    std::vector<std::string> values;

    values.reserve(value.size());

    for (const auto item : value) values.push_back(std::to_string(item));

    return join(values);

  } else {

    static_assert(std::is_same_v<T, void>, "Unsupported query parameter type");
  }
}

template <typename T>
void addParameter(cpr::Parameters &params,
                  std::string_view name,
                  const std::optional<T> &value) {
  if (!value) return;

  params.Add({std::string(name), queryValue(*value)});
}

Result<nlohmann::json> parse_response(const cpr::Response &response) {
  if (response.error.code != cpr::ErrorCode::OK) {
    return std::unexpected(requestError(response, response.error.message));
  }

  nlohmann::json data;
  try {
    data = nlohmann::json::parse(response.text);
  } catch (const std::exception &e) {
    return std::unexpected(
        ApiError{.status = static_cast<int>(response.status_code),
                 .message = e.what(),
                 .data = {}});
  }

  if (response.status_code < 200 || response.status_code >= 300) {
    std::string message = "HTTP error";
    if (data.contains("error")) {
      message = data["error"].is_string() ? data["error"].get<std::string>()
                                          : data["error"].dump();
    }
    return std::unexpected(
        ApiError{.status = static_cast<int>(response.status_code),
                 .message = std::move(message),
                 .data = std::move(data)});
  }
  return data;
}

template <typename T, typename Convert>
std::future<Result<T>>
request_async(std::string path, cpr::Parameters params, Convert convert) {
  auto promise = std::make_shared<std::promise<Result<T>>>();
  auto future = promise->get_future();
  try {
    [[maybe_unused]] auto request = cpr::GetCallback(
        [promise, convert = std::move(convert)](cpr::Response response) {
          nlohmann::json document;
          try {
            auto raw = parse_response(response);
            if (!raw) promise->set_value(std::unexpected(raw.error()));
            else {
              document = std::move(*raw);
              promise->set_value(convert(document));
            }
          } catch (...) {
            const auto failure = std::current_exception();
            try {
              try {
                std::rethrow_exception(failure);
              } catch (const std::exception &error) {
                promise->set_value(std::unexpected(
                    ApiError{.status = static_cast<int>(response.status_code),
                             .message = error.what(),
                             .data = std::move(document)}));
              } catch (...) {
                promise->set_value(std::unexpected(
                    ApiError{.status = static_cast<int>(response.status_code),
                             .message = "Unknown API callback exception",
                             .data = std::move(document)}));
              }
            } catch (...) { promise->set_exception(failure); }
          }
        },
        cpr::Url{BASE_URL + path}, std::move(params),
        cpr::Header{{"Lang", "ru"}},
        cpr::ConnectTimeout{std::chrono::seconds(15)},
        cpr::Timeout{std::chrono::seconds(30)});
  } catch (const std::exception &e) {
    promise->set_value(std::unexpected(
        ApiError{.status = 0, .message = e.what(), .data = {}}));
  }
  return future;
}

AnimeResult decode_anime(const nlohmann::json &raw) {
  auto result = raw.at("response").get<AnimeResult>();
  if (result.anime_id <= 0)
    throw std::runtime_error("Anime response has no positive ID");
  return result;
}
std::vector<SearchResult> decode_search(const nlohmann::json &raw) {
  auto results = raw.at("response").get<std::vector<SearchResult>>();
  for (const auto &result : results)
    if (result.anime_id <= 0)
      throw std::runtime_error("Search result has no positive ID");
  return results;
}

cpr::Parameters search_parameters(const SearchInput &input) {
  cpr::Parameters params;
  addParameter(params, "studio_ids", input.studio_ids);
  addParameter(params, "q", input.q);
  addParameter(params, "director_ids", input.director_ids);
  addParameter(params, "worldart_ids", input.worldart_ids);
  addParameter(params, "mal_ids", input.mal_ids);
  addParameter(params, "kp_ids", input.kp_ids);
  addParameter(params, "shikimori_ids", input.shikimori_ids);
  addParameter(params, "min_age", input.min_age);
  addParameter(params, "max_rating_counters", input.max_rating_counters);
  addParameter(params, "min_rating_counters", input.min_rating_counters);
  addParameter(params, "ids", input.ids);
  addParameter(params, "season", input.season);
  addParameter(params, "status", input.status);
  addParameter(params, "types", input.types);
  addParameter(params, "exclude_genres", input.exclude_genres);
  addParameter(params, "genres", input.genres);
  addParameter(params, "max_rating", input.max_rating);
  addParameter(params, "min_rating", input.min_rating);
  addParameter(params, "ep_to", input.ep_to);
  addParameter(params, "ep_from", input.ep_from);
  addParameter(params, "to_year", input.to_year);
  addParameter(params, "sort_forward", input.sort_forward);
  addParameter(params, "sort", input.sort);
  addParameter(params, "offset", input.offset);
  addParameter(params, "limit", input.limit);
  return params;
}

} // namespace
Result<nlohmann::json> get(std::string_view path,
                           const cpr::Parameters &params) {
  const auto response = cpr::Get(cpr::Url{BASE_URL + std::string(path)}, params,
                                 cpr::Header{{"Lang", "ru"}},
                                 cpr::ConnectTimeout{std::chrono::seconds(15)},
                                 cpr::Timeout{std::chrono::seconds(30)});
  return parse_response(response);
}

std::future<Result<nlohmann::json>> getAsync(std::string path,
                                             cpr::Parameters params) {
  return request_async<nlohmann::json>(std::move(path), std::move(params),
                                       [](nlohmann::json raw) { return raw; });
}

Result<AnimeResult> getAnime(std::string_view alias_or_id, bool need_videos) {
  cpr::Parameters params;

  params.Add({"need_videos", need_videos ? "true" : "false"});

  auto response = get("anime/" + std::string(alias_or_id), params);

  if (!response) return std::unexpected(response.error());

  try {

    return decode_anime(*response);

  } catch (const std::exception &e) {

    return std::unexpected(
        ApiError{.status = 200, .message = e.what(), .data = *response});
  }
}

std::future<Result<AnimeResult>> getAnimeAsync(std::string alias_or_id,
                                               bool need_videos) {
  cpr::Parameters params;
  params.Add({"need_videos", need_videos ? "true" : "false"});
  return request_async<AnimeResult>(
      "anime/" + alias_or_id, std::move(params),
      [](const nlohmann::json &raw) { return decode_anime(raw); });
}

// ============================================================
// searchTitles
// ============================================================

Result<std::vector<SearchResult>> searchTitles(const SearchInput &input) {
  auto response = get("anime", search_parameters(input));

  if (!response) return std::unexpected(response.error());

  try {

    return decode_search(*response);

  } catch (const std::exception &e) {

    return std::unexpected(
        ApiError{.status = 200, .message = e.what(), .data = *response});
  }
}

std::future<Result<std::vector<SearchResult>>>
searchTitlesAsync(SearchInput input) {
  return request_async<std::vector<SearchResult>>(
      "anime", search_parameters(input),
      [](const nlohmann::json &raw) { return decode_search(raw); });
}

Result<std::vector<CatalogGenre>> getGenres() {
  auto response = get("anime/genres");
  if (!response) return std::unexpected(std::move(response.error()));

  try {
    auto genres =
        response->at("response").at("genres").get<std::vector<CatalogGenre>>();
    for (const auto &genre : genres)
      if (genre.value <= 0 || genre.title.empty())
        throw std::runtime_error("Genre response has an invalid ID or title");
    return genres;
  } catch (const std::exception &e) {
    return std::unexpected(ApiError{
        .status = 200, .message = e.what(), .data = std::move(*response)});
  }
}

// ============================================================
// getFeed
// ============================================================

Result<FeedResponse> getFeed() {
  auto response = get("feed");

  if (!response) return std::unexpected(response.error());

  try {

    return response->at("response").get<FeedResponse>();

  } catch (const std::exception &e) {

    return std::unexpected(
        ApiError{.status = 200, .message = e.what(), .data = *response});
  }
}

std::future<Result<FeedResponse>> getFeedAsync() {
  return request_async<FeedResponse>("feed", {}, [](const nlohmann::json &raw) {
    return raw.at("response").get<FeedResponse>();
  });
}

} // namespace yani
