#include <gtest/gtest.h>

#include <random>

#include "anime_cache.hpp"

namespace {
bool accessCard(AnimeCache &cache, int id, int videos = 0) {
  auto s = cache.subscribe(id, {});
  if (!s.should_refresh) return s.anime.has_value();
  yani::AnimeResult item;
  item.anime_id = id;
  item.videos.resize(videos);
  for (auto &v : item.videos) v.iframe_url.assign(96, 'a');
  cache.finishRefresh(id, std::move(item));
  return false;
}

TEST(AdaptiveCache, CyclesAndColdScans) {
  for (int size : {1024, 1025, 2048, 4096, 8192}) {
    AnimeCache cache;
    for (int pass = 0; pass < 5; ++pass) {
      int hits = 0;
      for (int id = 1; id <= size; ++id) hits += accessCard(cache, id);
      if (!pass) EXPECT_EQ(cache.capacity(), 1024u);
      if (pass == 4) EXPECT_EQ(hits, size) << size;
    }
  }
  AnimeCache cold;
  for (int id = 1; id <= 20000; ++id) accessCard(cold, id);
  EXPECT_EQ(cold.capacity(), 1024u);
  EXPECT_EQ(cold.size(), 1024u);
}
TEST(AdaptiveCache, GrowthNeedsTwoConsecutiveWindows) {
  AnimeCache probe;
  for (int id = 1; id <= 1024; ++id) accessCard(probe, id);
  const auto full = probe.estimatedBytes();
  for (auto budget : {full * 2, full * 7 / 4}) {
    AnimeCache cache(budget);
    for (int id = 1; id <= 2048; ++id) accessCard(cache, id);
    for (int id = 1; id <= 128; ++id) accessCard(cache, id);
    EXPECT_EQ(cache.capacity(), 1024u);
    for (int i = 0; i < 128; ++i) EXPECT_TRUE(accessCard(cache, 128));
    for (int id = 129; id <= 383; ++id) accessCard(cache, id);
    EXPECT_EQ(cache.capacity(), 1024u);
    accessCard(cache, 384);
    EXPECT_EQ(cache.capacity(), budget == full * 2 ? 2048u : 1536u);
    cache.trimMemory(false);
    EXPECT_LE(cache.size(), cache.capacity());
    EXPECT_LE(cache.estimatedBytes(), budget / 2);
    EXPECT_FALSE(cache.needsFullRefresh(384));
  }
}

TEST(AdaptiveCache, RandomAndLru) {
  AnimeCache cache;
  for (int i = 1; i <= 1024; ++i) accessCard(cache, i);
  ASSERT_TRUE(cache.get(1));
  accessCard(cache, 1025);
  EXPECT_TRUE(cache.isLoaded(1));
  EXPECT_FALSE(cache.isLoaded(2));
  std::mt19937 rng(42);
  for (int i = 0; i < 20000; ++i) accessCard(cache, 1 + rng() % 2048);
  EXPECT_GE(cache.capacity(), 2048u);
  int hits = 0;
  for (int i = 0; i < 2048; ++i) hits += accessCard(cache, 1 + rng() % 2048);
  EXPECT_GT(hits, 2000);
}
TEST(AdaptiveCache, PressureDoesNotInvalidatePinsOrSubscribers) {
  AnimeCache cache;
  yani::AnimeResult saved;
  saved.anime_id = 1;
  cache.restoreOffline(saved);
  auto a = cache.subscribe(1, [](auto...) {});
  EXPECT_TRUE(a.anime);
  EXPECT_TRUE(a.should_refresh);
  auto b = cache.subscribe(1, [](auto...) {});
  EXPECT_FALSE(b.should_refresh);
  ASSERT_TRUE(b.subscription_id);
  auto loading = cache.subscribe(2, [](auto...) {});
  EXPECT_TRUE(loading.should_refresh);
  for (int id = 3; id < 1100; ++id) accessCard(cache, id);
  cache.addToSearch("pin", 1099);
  cache.trimMemory(true);
  EXPECT_EQ(cache.capacity(), 256u);
  EXPECT_TRUE(cache.isOffline(1));
  EXPECT_TRUE(cache.isLoaded(1099));
  EXPECT_FALSE(cache.subscribe(2, {}).should_refresh);
  EXPECT_EQ(cache.finishRefresh(2, std::nullopt).size(), 1u);
  EXPECT_EQ(cache.finishRefresh(1, saved).size(), 2u);
  EXPECT_FALSE(cache.needsFullRefresh(1));
  cache.removeFromSearch("pin", 1099);
  for (int n = 0; n < 4; ++n)
    for (int id = 3; id <= 2048; ++id) accessCard(cache, id);
  EXPECT_EQ(cache.capacity(), 256u);
  EXPECT_TRUE(cache.isLoaded(1));
  EXPECT_LE(cache.size(), 257u);
  cache.unpinOffline(1);
  EXPECT_LE(cache.size(), 256u);
}
TEST(AdaptiveCache, WeightedBudgetAndOversizedResponses) {
  constexpr auto budget = 1024u * 1024;
  AnimeCache cache(budget);
  for (int i = 1; i <= 512; ++i) accessCard(cache, i, 80);
  EXPECT_LT(cache.size(), 64u);
  EXPECT_LE(cache.estimatedBytes(), budget);
  const auto sub = cache.subscribe(1000, [](auto...) {});
  ASSERT_TRUE(sub.subscription_id);
  yani::AnimeResult item;
  item.anime_id = 1000;
  item.description.assign(budget + 1, 'a');
  EXPECT_EQ(cache.finishRefresh(1000, item).size(), 1u);
  EXPECT_LE(cache.estimatedBytes(), budget);
  cache.restoreOffline(item);
  EXPECT_TRUE(cache.isOffline(1000));
  cache.trimMemory(true);
  EXPECT_TRUE(cache.isLoaded(1000));
  cache.unpinOffline(1000);
  EXPECT_LE(cache.estimatedBytes(), budget);
}
} // namespace
