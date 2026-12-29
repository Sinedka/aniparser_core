#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <vector>

#include "../tui/ipc_client.hpp"
#include "ipc_server.hpp"
#include "server.hpp"

namespace {
using namespace std::chrono_literals;
using aniparser::tui::IpcClient;
using Json = nlohmann::json;

class IpcServerChecks : public testing::Test {
  protected:
  void SetUp() override {
    const auto root =
        std::filesystem::path("out/ipc-server-checks") /
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(root);
    endpoint = (root / "server.sock").string();
    ASSERT_EQ(::setenv("ANIPARSER_DATA_DIR", (root / "data").c_str(), 1), 0);
  }

  Core::ApiBackend backend() {
    Core::ApiBackend api;
    api.search = [](const yani::SearchInput &)
        -> yani::Result<std::vector<yani::SearchResult>> { return {}; };
    return api;
  }

  std::string endpoint;
};

TEST_F(IpcServerChecks, DisabledPlayersAreRejectedBeforeQueuing) {
  Core core(backend());
  Server server(core);
  IpcServer ipc(server, endpoint);
  ASSERT_TRUE(ipc.start());
  IpcClient client(2s);
  ASSERT_TRUE(client.connect_to(endpoint));

  const auto catalog = client.request("getAnilibriaVideos", {{"anime_id", 1}});
  EXPECT_EQ(catalog.at("ok"), false);
  EXPECT_EQ(catalog.at("error"), "AniLibria provider is disabled");
  const auto options = client.request(
      "getVideoOptions", {{"iframe", "https://player.aksor.tv/video/abc"}});
  EXPECT_EQ(options.at("ok"), false);
  EXPECT_EQ(options.at("error"), "No video extractor supports this iframe URL");
  for (const auto* player :
       {"AniLibria", "Aksor", "AKSOR Player", "aniLibria_player"}) {
    const auto reply =
        client.request("downloadVideos", {{"anime_id", 1},
                                          {"player", player},
                                          {"dubber", "AniLibria"},
                                          {"episodes", Json::array({"1"})}});
    EXPECT_EQ(reply.at("ok"), false) << player;
    EXPECT_FALSE(reply.contains("job_id"));
    EXPECT_EQ(reply.at("error"), "Video provider is disabled");
  }
}

Json await_favorites_change(IpcClient &client, const Json &subscription_id) {
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  do {
    for (const auto &message : client.poll_messages())
      if (message.value("event", "") == "favorites.updated" &&
          message.value("reason", "") == "favorites" &&
          message.at("id") == subscription_id)
        return message;
    std::this_thread::sleep_for(5ms);
  } while (std::chrono::steady_clock::now() < deadline);
  return nullptr;
}

TEST_F(IpcServerChecks, CatalogGenresReturnProviderDataAndErrors) {
  auto api = backend();
  std::atomic<bool> available = false;
  api.genres = [&available]() -> yani::Result<std::vector<yani::CatalogGenre>> {
    if (!available)
      return std::unexpected(
          yani::ApiError{.status = 503, .message = "Catalog unavailable"});
    return std::vector<yani::CatalogGenre>{{.title = "Музыка", .value = 12}};
  };
  Core core(api);
  Server server(core);
  IpcServer ipc(server, endpoint);
  ASSERT_TRUE(ipc.start());
  IpcClient client(2s);
  ASSERT_TRUE(client.connect_to(endpoint));

  const auto failure = client.request("getGenres");
  EXPECT_EQ(failure.at("ok"), false);
  EXPECT_EQ(failure.at("status"), 503);
  EXPECT_EQ(failure.at("error"), "Catalog unavailable");

  available = true;
  const auto result = client.request("getGenres");
  EXPECT_EQ(result.at("ok"), true);
  EXPECT_EQ(result.at("genres"),
            Json::array({{{"title", "Музыка"}, {"value", 12}}}));
}

TEST_F(IpcServerChecks, SearchExcludesLocalCollectionsAndKeepsSourceCursor) {
  auto api = backend();
  api.search = [](const yani::SearchInput &params)
      -> yani::Result<std::vector<yani::SearchResult>> {
    std::vector<yani::SearchResult> rows;
    const auto count = params.q == "default-limit" ? 30 : 7;
    for (auto i = params.offset.value_or(0);
         i < count &&
         rows.size() < static_cast<std::size_t>(params.limit.value_or(20));
         ++i) {
      yani::SearchResult row;
      row.anime_id = i + 1;
      row.title = "Fixture";
      rows.push_back(std::move(row));
    }
    return rows;
  };
  Core core(api);
  ASSERT_TRUE(core.addCompleted(1).value_or(false));
  ASSERT_TRUE(core.addWatched(2).value_or(false));
  ASSERT_TRUE(core.addPlanned(3).value_or(false));
  ASSERT_TRUE(core.addDropped(4).value_or(false));
  ASSERT_TRUE(core.addFavorite(5).value_or(false));
  ASSERT_TRUE(core.addHistory(6).value_or(false));

  Server server(core);
  IpcServer ipc(server, endpoint);
  ASSERT_TRUE(ipc.start());
  IpcClient client(2s);
  ASSERT_TRUE(client.connect_to(endpoint));

  const auto excluded = Json::array(
      {"completed", "watching", "planned", "dropped", "favorites", "history"});
  const auto search = [&](int offset, Json exclusions) {
    return client.request("subscribeSearch",
                          {{"params",
                            {{"offset", offset},
                             {"limit", 6},
                             {"exclude_collections", exclusions}}}});
  };
  const auto refreshed = [&](const Json &initial) -> Json {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    do {
      for (const auto &message : client.poll_messages())
        if (message.value("event", "") == "search.updated" &&
            message.at("id") == initial.at("id"))
          return message;
      std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return nullptr;
  };

  const auto initial = search(0, excluded);
  ASSERT_EQ(initial.at("refreshing"), true);
  EXPECT_TRUE(initial.at("next_offset").is_null());
  const auto first = refreshed(initial);
  ASSERT_TRUE(first.is_object());
  EXPECT_EQ(first.at("results"), Json::array());
  EXPECT_EQ(first.at("next_offset"), 6);

  const auto second = refreshed(search(6, excluded));
  ASSERT_TRUE(second.is_object());
  ASSERT_EQ(second.at("results").size(), 1);
  EXPECT_EQ(second.at("results").at(0).at("anime_id"), 7);
  EXPECT_TRUE(second.at("next_offset").is_null());

  const auto unfiltered = search(0, Json::array());
  EXPECT_EQ(unfiltered.at("refreshing"), false);
  EXPECT_EQ(unfiltered.at("results").size(), 6);
  ASSERT_TRUE(core.removeCompleted(1).value_or(false));
  const auto current = search(0, excluded);
  EXPECT_EQ(current.at("refreshing"), false);
  ASSERT_EQ(current.at("results").size(), 1);
  EXPECT_EQ(current.at("results").at(0).at("anime_id"), 1);
  EXPECT_EQ(search(0, Json::array({"unknown"})).at("ok"), false);
  EXPECT_EQ(search(0, Json::array({1})).at("ok"), false);
  EXPECT_EQ(search(0, "completed").at("ok"), false);

  const auto default_limit = refreshed(client.request(
      "subscribeSearch", {{"params", {{"q", "default-limit"}}}}));
  ASSERT_TRUE(default_limit.is_object());
  EXPECT_EQ(default_limit.at("limit"), 10);
  EXPECT_EQ(default_limit.at("results").size(), 10);
  EXPECT_EQ(default_limit.at("next_offset"), 10);
}

TEST_F(IpcServerChecks, RemainingClientReceivesUpdatesAfterPeerCloses) {
  Core core(backend());
  Server server(core);
  IpcServer ipc(server, endpoint);
  ASSERT_TRUE(ipc.start());

  IpcClient second(2s);
  Json subscription;
  Json added;
  const Json anime{{"anime_id", 42}};
  {
    IpcClient first(2s);
    ASSERT_TRUE(first.connect_to(endpoint));
    EXPECT_EQ(first.request("hello").at("protocol"), 4);
    ASSERT_TRUE(second.connect_to(endpoint));
    EXPECT_EQ(second.request("hello").at("protocol"), 4);
    const auto first_subscription = first.request("subscribeFavorites");
    subscription = second.request("subscribeFavorites");
    ASSERT_EQ(first_subscription.at("ok"), true);
    ASSERT_EQ(subscription.at("ok"), true);
    EXPECT_EQ(first_subscription.at("id"), subscription.at("id"));
    EXPECT_EQ(subscription.at("items"), Json::array());

    ASSERT_EQ(first.request("addFavorite", anime).at("ok"), true);
    added = await_favorites_change(second, subscription.at("id"));
    ASSERT_TRUE(added.is_object());
    ASSERT_EQ(added.at("ok"), true);
    ASSERT_EQ(added.at("items").size(), 1U);
    EXPECT_EQ(added.at("items").at(0).at("anime_id"), 42);
  }

  EXPECT_EQ(second.request("isFavorite", anime).at("value"), true);
  ASSERT_EQ(second.request("removeFavorite", anime).at("removed"), true);
  const auto removed = await_favorites_change(second, subscription.at("id"));
  ASSERT_TRUE(removed.is_object());
  EXPECT_EQ(removed.at("ok"), true);
  EXPECT_EQ(removed.at("items"), Json::array());
  EXPECT_GT(removed.at("sequence").get<int>(), added.at("sequence").get<int>());
}

TEST_F(IpcServerChecks, ReconnectReadsFavoritesAfterRestart) {
  const Json anime{{"anime_id", 42}};
  {
    Core core(backend());
    Server server(core);
    IpcServer ipc(server, endpoint);
    ASSERT_TRUE(ipc.start());
    IpcClient client(2s);
    ASSERT_TRUE(client.connect_to(endpoint));
    ASSERT_EQ(client.request("addFavorite", anime).at("ok"), true);
  }
  {
    Core core(backend());
    Server server(core);
    IpcServer ipc(server, endpoint);
    ASSERT_TRUE(ipc.start());
    IpcClient client(2s);
    ASSERT_TRUE(client.connect_to(endpoint));
    EXPECT_EQ(client.request("hello").at("protocol"), 4);
    EXPECT_EQ(client.request("isFavorite", anime).at("value"), true);
  }
}
} // namespace
