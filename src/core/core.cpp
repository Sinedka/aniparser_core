#include "core.hpp"
#include "sync_engine.hpp"

#include <algorithm>
#include <iostream>

Core::Core() : Core(ApiBackend{}) {}

yani::Result<std::vector<yani::CatalogGenre>> Core::getGenres() const {
  return backend_.genres();
}

Core::Core(ApiBackend backend) : backend_(std::move(backend)) {
  if (auto result = save_manager_.recoverRemoval(); !result)
    std::cerr << "[offline cache] pending removal needs retry: "
              << result.error().message << '\n';
  save_manager_.visitOfflineAnime([this](const yani::AnimeResult &anime) {
    anime_cache_.restoreOffline(anime);
  });
  load_app_settings();
  auto loaded = save_manager_.loadState();
  if (!loaded)
    std::cerr << "[core] storage is read-only: " << loaded.error().message
              << '\n';
  auto saved_state = loaded.value_or(aniparser::PersistentState{});
  history_.load(saved_state.history, kHistoryLimit);
  favorites_.load(saved_state.favorites, kHistoryLimit);
  std::unordered_set<std::int64_t> state_ids;
  for (std::size_t index = 0; index < anime_states_.size(); ++index) {
    auto &ids = saved_state.anime_states[index];
    std::vector<std::int64_t> valid_ids;
    valid_ids.reserve(std::min(ids.size(), kHistoryLimit));
    for (const auto id : ids) {
      if (id <= 0 || valid_ids.size() >= kHistoryLimit ||
          !state_ids.insert(id).second)
        continue;
      valid_ids.push_back(id);
    }
    ids = std::move(valid_ids);
    anime_states_[index].load(ids, kHistoryLimit);
  }
  for (auto &data : saved_state.save_data)
    if (data.anime_id > 0 && !data.player.empty() && !data.dubber.empty() &&
        data.time >= 0)
      anime_save_data_.insert_or_assign(data.anime_id, std::move(data));
  std::cerr << "[core] created instance=" << this
            << " history=" << history_.size()
            << " favorites=" << favorites_.size()
            << " states=" << state_ids.size() << '\n';
  if (loaded && !settings_load_error_) {
    try {
      sync_ = std::make_unique<SyncEngine>(*this);
    } catch (...) { std::cerr << "[core] account unavailable\n"; }
  }
}
Core::~Core() {
  sync_.reset();
  std::cerr << "[core] destroying instance=" << this << '\n';
  {
    std::lock_guard lock(download_mutex_);
    stopping_downloads_ = true;
  }
  download_retry_cv_.notify_all();
  sequential_downloads_.shutdown(true);
  download_workers_.shutdown(true);
  tasks_.shutdown(true);
}
