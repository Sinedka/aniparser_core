#include "anime_cache.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

#include "cache_memory.hpp"
#include "json.hpp"

namespace {
bool has_value(const nlohmann::json &value) {
  if (value.is_null()) return false;
  if (value.is_string()) return !value.get_ref<const std::string &>().empty();
  if (value.is_array() || value.is_object()) return !value.empty();
  if (value.is_number_integer() &&
      value.get<std::int64_t>() == std::numeric_limits<std::int64_t>::min())
    return false;
  if (value.is_number_float() && value.get<double>() == -1.0) return false;
  if (value.is_number())
    return std::isfinite(value.get<double>()) && value.get<double>() != 0.0;
  return true;
}

void merge_json(nlohmann::json &target, const nlohmann::json &update) {
  if (target.is_object() && update.is_object()) {
    for (auto it = update.begin(); it != update.end(); ++it) {
      if (!has_value(it.value())) continue;
      if (!target.contains(it.key())) target[it.key()] = it.value();
      else merge_json(target[it.key()], it.value());
    }
  } else if (has_value(update)) {
    target = update;
  }
}
} // namespace

void AnimeCache::Entry::subscribe(SubscriptionId id, Callback callback) {
  subscribers.emplace(id, std::move(callback));
}

bool AnimeCache::Entry::unsubscribe(SubscriptionId id) {
  return subscribers.erase(id) != 0;
}

void AnimeCache::Entry::addToSearch(const std::string &search_key) {
  search_keys.insert(search_key);
}

void AnimeCache::Entry::removeFromSearch(const std::string &search_key) {
  search_keys.erase(search_key);
}

bool AnimeCache::Entry::canErase() const {
  return !offline && !updating && subscribers.empty() && search_keys.empty();
}

AnimeCache::SubscribeResult AnimeCache::subscribe(std::int64_t anime_id,
                                                  Callback callback) {
  SubscribeResult result;
  if (anime_id <= 0) return result;
  auto* entry = findOrCreate(anime_id);
  if (!entry) return result;

  if (entry->value.anime_id != 0) result.anime = entry->value;
  const auto now = Clock::now();
  const bool expired = !entry->has_full_details ||
                       entry->refreshed_at == Clock::time_point{} ||
                       now - entry->refreshed_at > kRefreshInterval;
  if (callback && (expired || entry->updating)) {
    ++next_subscription_id_;
    if (next_subscription_id_ == 0) ++next_subscription_id_;
    result.subscription_id = next_subscription_id_;
    entry->subscribe(result.subscription_id, std::move(callback));
    subscriber_index_.insert_or_assign(result.subscription_id, anime_id);
  }
  if (expired && !entry->updating) {
    entry->updating = true;
    result.should_refresh = true;
  }
  if (entry->canErase()) queueIfUnused(anime_id, *entry);
  else removeCandidate(anime_id);
  return result;
}

void AnimeCache::unpinOffline(std::int64_t id) {
  auto it = entries_.find(id);
  if (it == entries_.end() || !it->second->offline) return;
  it->second->offline = false;
  --offline_count_;
  queueIfUnused(id, *it->second);
}

void AnimeCache::restoreOffline(const yani::AnimeResult &anime) {
  auto* entry = findOrCreate(anime.anime_id);
  if (!entry->offline) {
    entry->offline = true;
    ++offline_count_;
    removeCandidate(anime.anime_id);
  }
  if (entry->has_full_details) return;
  entry->value = anime;
  weigh(*entry);
  cleanCandidates(0, budget_);
  entry->has_full_details = true;
  // No refresh timestamp: deliver the saved snapshot and revalidate online.
}

bool AnimeCache::unsubscribe(SubscriptionId subscription_id) {
  const auto subscription = subscriber_index_.find(subscription_id);
  if (subscription == subscriber_index_.end()) return false;
  const auto anime_id = subscription->second;
  subscriber_index_.erase(subscription);
  const auto found = entries_.find(anime_id);
  if (found == entries_.end()) return false;
  found->second->unsubscribe(subscription_id);
  queueIfUnused(anime_id, *found->second);
  return true;
}

bool AnimeCache::needsFullRefresh(std::int64_t anime_id) const {
  const auto found = entries_.find(anime_id);
  return found == entries_.end() || !found->second->has_full_details ||
         found->second->refreshed_at == Clock::time_point{} ||
         Clock::now() - found->second->refreshed_at > kRefreshInterval;
}

bool AnimeCache::isOffline(std::int64_t id) const {
  const auto found = entries_.find(id);
  return found != entries_.end() && found->second->offline;
}

bool AnimeCache::isLoaded(std::int64_t anime_id) const {
  const auto found = entries_.find(anime_id);
  return found != entries_.end() && found->second->value.anime_id != 0;
}

std::optional<yani::AnimeResult> AnimeCache::get(std::int64_t anime_id) const {
  const auto found = entries_.find(anime_id);
  if (found == entries_.end() || found->second->value.anime_id == 0)
    return std::nullopt;
  touch(anime_id);
  return found->second->value;
}

std::vector<AnimeCache::PendingCallback>
AnimeCache::finishRefresh(std::int64_t anime_id,
                          std::optional<yani::AnimeResult> anime) {
  std::vector<PendingCallback> callbacks;
  const auto found = entries_.find(anime_id);
  if (found == entries_.end()) return callbacks;
  auto &entry = *found->second;
  entry.updating = false;
  if (anime) {
    entry.value = std::move(*anime);
    weigh(entry);
    entry.refreshed_at = Clock::now();
    entry.card_refreshed_at = entry.refreshed_at;
    entry.has_full_details = true;
    checked_ids_.erase(anime_id);
  }
  callbacks.reserve(entry.subscribers.size());
  for (auto &[id, callback] : entry.subscribers) {
    subscriber_index_.erase(id);
    callbacks.push_back({id, std::move(callback)});
  }
  entry.subscribers.clear();
  queueIfUnused(anime_id, entry);
  return callbacks;
}

void AnimeCache::storeSearchResults(
    const std::string &search_key,
    const std::vector<yani::SearchResult> &results) {
  const auto refreshed_at = Clock::now();
  for (const auto &result : results) {
    if (result.anime_id <= 0) continue;
    checked_ids_.erase(result.anime_id);
    auto* entry = findOrCreate(result.anime_id);
    if (!entry) continue;
    {
      yani::AnimeResult partial;
      partial.anime_id = result.anime_id;
      partial.anime_status = result.anime_status;
      partial.anime_url = result.anime_url;
      partial.description = result.description;
      partial.min_age = result.min_age;
      partial.poster = result.poster;
      partial.rating = result.rating;
      partial.remote_ids = result.remote_ids;
      partial.season = result.season;
      partial.title = result.title;
      partial.top = result.top;
      partial.type = result.type;
      partial.views = result.views;
      partial.year = result.year;
      merge(entry->value, partial);
      weigh(*entry);
    }
    entry->card_refreshed_at = refreshed_at;
    entry->addToSearch(search_key);
    removeCandidate(result.anime_id);
    queueIfUnused(result.anime_id, *entry);
  }
}

void AnimeCache::mergePartial(std::int64_t anime_id,
                              const yani::AnimeResult &partial) {
  if (anime_id <= 0) return;
  auto* entry = findOrCreate(anime_id);
  if (!entry) return;
  checked_ids_.erase(anime_id);
  merge(entry->value, partial);
  weigh(*entry);
  entry->card_refreshed_at = Clock::now();
  queueIfUnused(anime_id, *entry);
}

std::vector<yani::SearchResult>
AnimeCache::searchResults(const std::vector<std::int64_t> &anime_ids) const {
  std::vector<yani::SearchResult> results;
  results.reserve(anime_ids.size());
  for (const auto anime_id : anime_ids) {
    const auto anime = get(anime_id);
    if (anime) results.push_back(toSearchResult(*anime));
  }
  return results;
}

void AnimeCache::addToSearch(const std::string &search_key,
                             std::int64_t anime_id) {
  const auto found = entries_.find(anime_id);
  if (found == entries_.end()) return;
  found->second->addToSearch(search_key);
  removeCandidate(anime_id);
}

void AnimeCache::removeFromSearch(const std::string &search_key,
                                  std::int64_t anime_id) {
  const auto found = entries_.find(anime_id);
  if (found == entries_.end()) return;
  found->second->removeFromSearch(search_key);
  queueIfUnused(anime_id, *found->second);
}

bool AnimeCache::cardNeedsRefresh(std::int64_t anime_id) const {
  const auto checked = checked_ids_.find(anime_id);
  if (checked != checked_ids_.end() &&
      Clock::now() - checked->second < kRefreshInterval)
    return false;
  const auto found = entries_.find(anime_id);
  return found == entries_.end() ||
         found->second->card_refreshed_at == Clock::time_point{} ||
         Clock::now() - found->second->card_refreshed_at >= kRefreshInterval;
}

void AnimeCache::markCardChecked(std::int64_t anime_id) {
  if (anime_id <= 0) return;
  const auto now = Clock::now();
  for (auto it = checked_ids_.begin(); it != checked_ids_.end();) {
    if (now - it->second >= kRefreshInterval) it = checked_ids_.erase(it);
    else ++it;
  }
  if (!checked_ids_.contains(anime_id) &&
      checked_ids_.size() >= kCheckedIdCapacity) {
    const auto oldest =
        std::min_element(checked_ids_.begin(), checked_ids_.end(),
                         [](const auto &left, const auto &right) {
                           return left.second < right.second;
                         });
    if (oldest != checked_ids_.end()) checked_ids_.erase(oldest);
  }
  checked_ids_.insert_or_assign(anime_id, now);
}

void AnimeCache::touch(std::int64_t id) const {
  const auto found = cleanup_candidate_index_.find(id);
  if (found != cleanup_candidate_index_.end())
    cleanup_candidates_.splice(cleanup_candidates_.end(), cleanup_candidates_,
                               found->second);
}

void AnimeCache::observe(std::int64_t id, bool miss) {
  // Keep only IDs of capacity victims. Cold scans and TTL refreshes cannot
  // grow the cache. Require two hot windows, then discard the old evidence.
  if (miss && ghosts_.erase(id)) ++reused_;
  if (++observations_ < 128) return;
  const bool scanning = reused_ >= 112;
  hot_windows_ = reused_ >= 24 ? hot_windows_ + 1 : 0;
  observations_ = reused_ = 0;
  if (hot_windows_ < 2 || Clock::now() < resume_growth_) return;
  hot_windows_ = 0;
  if (bytes_ > budget_ * 2 / 3 || capacity_ >= kMaxCapacity) {
    // At saturation a cyclic scan larger than RAM defeats pure LRU.
    // Recycle recently scanned entries for one window of cache capacity.
    if (scanning) scan_remaining_ = capacity_;
    return;
  }
  capacity_ =
      std::min(kMaxCapacity, bytes_ <= budget_ / 2 ? capacity_ * 2
                                                   : capacity_ + capacity_ / 2);
  ghosts_.clear();
  victims_.clear();
}

void AnimeCache::weigh(Entry &entry) {
  bytes_ -= entry.bytes;
  // Hash and LRU nodes, bucket slots and allocator headers.
  entry.bytes = sizeof(Entry) + 192 +
                cache_memory::Heap<yani::AnimeResult>::bytes(entry.value);
  bytes_ += entry.bytes;
}

void AnimeCache::trimMemory(bool critical) {
  scan_remaining_ = 0;
  capacity_ = std::min(capacity_,
                       std::max<std::size_t>(critical ? 128 : 256,
                                             capacity_ / (critical ? 4 : 2)));
  resume_growth_ = Clock::now() + std::chrono::minutes(2);
  ghosts_.clear();
  victims_.clear();
  observations_ = hot_windows_ = reused_ = 0;
  cleanCandidates(0, critical ? budget_ / 4 : budget_ / 2);
}

AnimeCache::Entry* AnimeCache::findOrCreate(std::int64_t anime_id) {
  if (scan_remaining_) --scan_remaining_;
  const auto found = entries_.find(anime_id);
  observe(anime_id, found == entries_.end());
  if (found != entries_.end()) {
    touch(anime_id);
    return found->second.get();
  }
  cleanCandidates(1, budget_);
  auto entry = std::make_unique<Entry>();
  auto* result = entry.get();
  entries_.emplace(anime_id, std::move(entry));
  weigh(*result);
  return result;
}

void AnimeCache::queueIfUnused(std::int64_t anime_id, const Entry &entry) {
  if (entry.canErase() && !cleanup_candidate_index_.contains(anime_id)) {
    cleanup_candidates_.push_back(anime_id);
    cleanup_candidate_index_.emplace(anime_id,
                                     std::prev(cleanup_candidates_.end()));
  }
  cleanCandidates(0, budget_);
}

void AnimeCache::removeCandidate(std::int64_t anime_id) {
  const auto candidate = cleanup_candidate_index_.find(anime_id);
  if (candidate == cleanup_candidate_index_.end()) return;
  cleanup_candidates_.erase(candidate->second);
  cleanup_candidate_index_.erase(candidate);
}

void AnimeCache::cleanCandidates(std::size_t incoming, std::size_t limit) {
  while (!cleanup_candidates_.empty() &&
         (entries_.size() - offline_count_ + incoming > capacity_ ||
          bytes_ > limit)) {
    auto victim = cleanup_candidates_.begin();
    if (scan_remaining_ && cleanup_candidates_.size() > 1)
      victim = std::prev(cleanup_candidates_.end(), incoming ? 1 : 2);
    const auto id = *victim;
    removeCandidate(id);
    const auto it = entries_.find(id);
    if (it == entries_.end() || !it->second->canErase()) continue;
    if (limit == budget_ && Clock::now() >= resume_growth_) {
      // A serial disambiguates a victim evicted twice within the ring.
      const auto serial = ++victim_index_;
      victims_.emplace_back(id, serial);
      ghosts_[id] = serial;
      if (victims_.size() > kMaxCapacity) {
        auto [old, generation] = victims_.front();
        victims_.pop_front();
        auto prev = ghosts_.find(old);
        if (prev != ghosts_.end() && prev->second == generation)
          ghosts_.erase(prev);
      }
    }
    bytes_ -= it->second->bytes;
    entries_.erase(it);
  }
}

yani::SearchResult AnimeCache::toSearchResult(const yani::AnimeResult &anime) {
  return yani::SearchResult{
      .anime_id = anime.anime_id,
      .anime_status = anime.anime_status,
      .anime_url = anime.anime_url,
      .description = anime.description,
      .min_age = anime.min_age,
      .poster = anime.poster,
      .rating = anime.rating,
      .remote_ids = anime.remote_ids,
      .season = anime.season,
      .title = anime.title,
      .top = anime.top,
      .type = anime.type,
      .views = anime.views,
      .year = anime.year,
  };
}

void AnimeCache::merge(yani::AnimeResult &target,
                       const yani::AnimeResult &partial) {
  nlohmann::json merged = target;
  merge_json(merged, nlohmann::json(partial));
  target = merged.get<yani::AnimeResult>();
}
