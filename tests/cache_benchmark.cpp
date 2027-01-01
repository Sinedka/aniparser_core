// Build twice with the same compiler, once against the original cache.
#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <iostream>
#include <random>

#include "anime_cache.hpp"

int main(int argc, char** argv) {
  if (argc != 4) return 2;
  const int count = std::stoi(argv[1]), videos = std::stoi(argv[2]);
  const bool random = std::string(argv[3]) == "random";
  if (count < 1 || videos < 0) return 2;
  std::mt19937 rng(42);
  AnimeCache cache;
  using Clock = std::chrono::steady_clock;
  for (int pass = 0; pass < 5; ++pass) {
    std::vector<long long> ns;
    ns.reserve(count);
    int hits = 0;
    for (int i = 1; i <= count; ++i) {
      auto id = random ? int(rng() % count) + 1 : i;
      const auto t = Clock::now();
      auto sub = cache.subscribe(id, {});
      if (sub.should_refresh) {
        yani::AnimeResult item;
        item.anime_id = id;
        item.title = std::string(48, 'a');
        item.description = std::string(1024, 'x');
        item.videos.resize(videos);
        for (auto &v : item.videos) v.iframe_url = std::string(96, 'b');
        cache.finishRefresh(id, std::move(item));
      } else if (sub.anime) ++hits;
      ns.push_back(
          std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t)
              .count());
    }
    std::sort(ns.begin(), ns.end());
    rusage use{};
    getrusage(RUSAGE_SELF, &use);
    std::cout << count << ' ' << videos << ' ' << argv[3] << ' ' << pass
              << " hits=" << hits << " rssKiB=" << use.ru_maxrss
              << " p50ns=" << ns[count / 2] << " p95ns=" << ns[count * 95 / 100]
              << '\n';
  }
}
