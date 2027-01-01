#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <system_error>

#include "core.hpp"
#include "download_progress.hpp"
#include "media_process.hpp"

namespace fs = std::filesystem;
namespace {
auto failure(std::string message) {
  return std::unexpected(yani::ApiError{.message = std::move(message)});
}

fs::path utf8_path(const std::string &text) {
  return std::u8string(text.begin(), text.end());
}

// Escape filename metacharacters, including the escape marker itself.
std::string component(std::string_view input) {
  constexpr char hex[] = "0123456789ABCDEF";
  std::string result;
  for (std::size_t i = 0; i < input.size(); ++i) {
    unsigned char c = input[i];
    if (c < 32 || c == 127 || std::string_view("/\\:*?\"<>|%").contains(c) ||
        ((c == '.' || c == ' ') && i + 1 == input.size())) {
      result += '%';
      result += hex[c >> 4];
      result += hex[c & 15];
    } else result += static_cast<char>(c);
  }
  std::string stem = result.substr(0, result.find('.'));
  for (auto &c : stem)
    if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
  if (stem == "CON" || stem == "NUL" || stem == "AUX" || stem == "PRN" ||
      (stem.size() == 4 &&
       (stem.starts_with("COM") || stem.starts_with("LPT")) && stem[3] >= '1' &&
       stem[3] <= '9'))
    result = "%" + result;
  return result;
}

std::string path_argument(const fs::path &path) {
  const auto utf8 = path.u8string();
  return {utf8.begin(), utf8.end()};
}

fs::path episode_path(const SaveManager &manager,
                      const std::array<std::string, 3> &selection,
                      const std::string &title) {
  const auto &[player, dubber, episode] = selection;
  auto name = component(title), p = component(player), d = component(dubber);
  return fs::absolute(manager.dataDirectory()) / "downloads" / utf8_path(name) /
         utf8_path(p) / utf8_path(d) /
         utf8_path(name + "-" + p + "-" + d + "-" + component(episode) +
                   ".mp4");
}

yani::Result<void>
remux(std::string url,
      const fs::path &target,
      const std::string &resume_key,
      const std::function<void(const fs::path &)> &track,
      const std::function<yani::Result<void>(const fs::path &)> &publish) {
  if (url.starts_with("//")) url = "https:" + url;
  if ((!url.starts_with("https://") && !url.starts_with("http://")) ||
      url.find_first_of("\"\r\n") != std::string::npos || url.contains('\0'))
    return failure("Invalid stream URL");
  // The core serializes transfers per episode. Keep yt-dlp's .part and
  // .ytdl checkpoint together across retries, even after process death.
#ifdef __ANDROID__
  const auto scratch = target.parent_path() / utf8_path(resume_key);
  fs::create_directories(scratch);
  fs::remove(scratch / "video.mp4");
  fs::remove(scratch / "media.progress");
#else
  (void)resume_key;
  auto scratch = target.parent_path() / ".download-tmp";
  for (unsigned i = 0; !fs::create_directory(scratch); ++i)
    scratch = target.parent_path() / (".download-tmp-" + std::to_string(i));
#endif
  struct Cleanup {
    fs::path path;
    const std::function<void(const fs::path &)> &track;
    bool published = false;
    ~Cleanup() {
      track({});
#ifdef __ANDROID__
      if (!published) return;
#endif
      std::error_code ec;
      fs::remove_all(path, ec);
    }
  } cleanup{scratch, track};
  track(scratch);
  auto temp = scratch / "video.mp4";
#ifdef __ANDROID__
  // Native HTTP also supports byte-range resume for direct MP4 links.
  constexpr bool staged = true;
#else
  const auto url_path =
      std::string_view(url).substr(0, url.find_first_of("?#"));
  const bool staged = url_path.ends_with(".m3u8");
#endif
  const auto progress = scratch / "media.progress";
  std::vector<std::string> args{
      "ffmpeg",  "-nostdin", "-loglevel", "info",
      "-xerror", "-nostats", "-progress", path_argument(progress)};
  fs::path input;
  const auto log = scratch / "media.log";
  if (staged) {
    // The native downloader reassembles fragments in playlist order, including
    // when an earlier fragment finishes after a later one.
    auto fetched = aniparser::runMediaTool({"yt-dlp",
                                            "--ignore-config",
                                            "--no-plugin-dirs",
                                            "--use-extractors",
                                            "generic",
                                            "--no-playlist",
                                            "--no-cache-dir",
                                            "--quiet",
                                            "--no-progress",
                                            "--continue",
                                            "--part",
                                            "--downloader",
                                            "m3u8:native",
                                            "--concurrent-fragments",
                                            "8",
                                            "--abort-on-unavailable-fragments",
                                            "--fragment-retries",
                                            "3",
                                            "--socket-timeout",
                                            "30",
                                            "--fixup",
                                            "never",
                                            "--format",
                                            "bv+ba/b",
                                            "--merge-output-format",
                                            "mkv",
                                            "--paths",
                                            path_argument(scratch),
                                            "--output",
                                            "source.%(ext)s",
                                            "--",
                                            url},
                                           log, true);
    if (!fetched) return fetched;

    for (const auto &item : fs::directory_iterator(scratch)) {
      if (item.path().stem() == "source" && item.is_regular_file()) {
        if (!input.empty()) return failure("Ambiguous HLS output");
        input = item.path();
      }
    }
    if (input.empty()) return failure("Missing assembled HLS video");
    args.insert(args.end(),
                {"-protocol_whitelist", "file", "-format_whitelist",
                 "mpegts,mov,matroska,webm", "-i", path_argument(input)});
  } else {
    args.insert(args.end(), {"-rw_timeout", "30000000", "-protocol_whitelist",
                             "http,https,tcp,tls,crypto", "-i", url});
  }
  args.insert(args.end(), {"-map", "0:v:0", "-map", "0:a:0?", "-c", "copy",
                           "-f", "mp4", path_argument(temp)});
  auto muxed = aniparser::runMediaTool(std::move(args), log, !staged);
  if (!muxed || !fs::is_regular_file(temp) || !fs::file_size(temp) ||
      aniparser::incomplete_download(scratch)) {
    // A fully assembled but damaged input would otherwise be reused by yt-dlp.
    if (staged && !aniparser::interrupted() &&
        (muxed ||
         muxed.error().message == "ffmpeg failed to process the video")) {
      std::error_code ignored;
      fs::remove(input, ignored);
    }
    if (!muxed) return muxed;
    return failure("Incomplete video");
  }
  auto result = publish(temp);
  cleanup.published = result.has_value();
  return result;
}

} // namespace

struct Core::DownloadBatch {
  std::int64_t anime_id;
  std::string player;
  std::string dubber;
  std::vector<std::string> episodes;
  std::once_flag prepare_once;
  yani::Result<yani::AnimeResult> anime;
  std::string title;
};

yani::Result<yani::AnimeResult> Core::prepare_download(DownloadBatch &batch) {
  auto saved = save_manager_.loadOfflineAnime(batch.anime_id);
  if (!saved) return std::unexpected(saved.error());
  std::optional<yani::AnimeResult> anime;
  {
    std::lock_guard lock(mutex_);
    if (!anime_cache_.needsFullRefresh(batch.anime_id))
      anime = anime_cache_.get(batch.anime_id);
  }
  if (!anime && *saved &&
      std::ranges::all_of(batch.episodes, [&](const auto &episode) {
        return (*saved)->episodes.contains(
            {batch.player, batch.dubber, episode});
      }))
    anime = (*saved)->anime;
  if (!anime) {
    auto fresh = backend_.anime(batch.anime_id, true);
    if (fresh && fresh->anime_id != batch.anime_id)
      return failure("Anime ID mismatch");
    if (fresh) {
      anime = std::move(*fresh);
      if (*saved) {
        std::lock_guard storage(offline_mutex_);
        {
          std::lock_guard lock(mutex_);
          if (!anime_cache_.needsFullRefresh(batch.anime_id))
            anime = anime_cache_.get(batch.anime_id);
        }
        // Other episodes or jobs may have committed since the initial read.
        saved = save_manager_.loadOfflineAnime(batch.anime_id);
        if (!saved) return std::unexpected(saved.error());
        if (!*saved) return failure("Missing offline anime record");
        (*saved)->anime = *anime;
        if (auto write = save_manager_.saveOfflineAnime(**saved); !write)
          return std::unexpected(write.error());
      }
    } else if (*saved) anime = (*saved)->anime;
    else return std::unexpected(fresh.error());
  }

  if (anime->anime_id != batch.anime_id) return failure("Anime ID mismatch");
  batch.title = *saved                 ? (*saved)->download_title
                : anime->title.empty() ? std::to_string(batch.anime_id)
                                       : anime->title;
  return std::move(*anime);
}

yani::Result<std::string> Core::download_episode(DownloadBatch &batch,
                                                 const std::string &episode,
                                                 const EpisodeKey &key) {
  if (aniparser::interrupted()) return failure("Download interrupted");
  std::call_once(batch.prepare_once,
                 [&] { batch.anime = prepare_download(batch); });
  if (!batch.anime) return std::unexpected(batch.anime.error());
  const auto anime_id = batch.anime_id;
  const auto &player = batch.player;
  const auto &dubber = batch.dubber;
  fs::path file;
  const auto reusable = [&](const fs::path &path) {
    if (!fs::is_regular_file(path)) return false;
#ifdef __ANDROID__
    // Earlier mobile builds could publish a truncated MP4 under this path.
    return fs::is_regular_file(path.string() + ".verified");
#else
    return true;
#endif
  };
  const std::array selection{player, dubber, episode};
  {
    std::lock_guard storage(offline_mutex_);
    auto current = save_manager_.loadOfflineAnime(anime_id);
    if (!current) return std::unexpected(current.error());
    file = episode_path(save_manager_, selection,
                        *current ? (*current)->download_title : batch.title);
    const bool known = *current && (*current)->episodes.contains(selection);
    if (known && reusable(file)) return path_argument(file);
    if (fs::exists(file) && !(known && fs::is_regular_file(file)))
      return failure("Download path already occupied: " + file.string());
  }
  std::string url, quality;
  for (const auto &video : batch.anime->videos) {
    if (video.data.player != player || video.data.dubbing != dubber ||
        video.number != episode || !yani::supportsVideo(video.iframe_url))
      continue;
    auto options = backend_.videoOptions(video.iframe_url);
    if (!options) return std::unexpected(options.error());
    if (!options->empty()) {
      url = options->front().url;
      quality = options->front().quality;
    }
    break;
  }
  if (url.empty()) return failure("No video for episode " + episode);
  if (aniparser::interrupted()) return failure("Download interrupted");
  fs::create_directories(file.parent_path());
  auto written = remux(
      url, file,
      ".download-part-" + std::to_string(anime_id) + "-" + component(episode),
      [&](const fs::path &scratch) {
        std::lock_guard lock(download_mutex_);
        auto &transfer = transfers_.at(key);
        transfer.progress_directory = scratch;
        if (!scratch.empty()) {
          for (const auto &[id, index] : transfer.listeners) {
            auto &progress = download_jobs_.at(id).episode_progress[index];
            progress["quality"] = quality;
            progress["scratch"] = path_argument(scratch);
          }
        }
      },
      [&](const fs::path &temp) -> yani::Result<void> {
        std::lock_guard storage(offline_mutex_);
        if (aniparser::interrupted()) return failure("Download interrupted");
        auto current = save_manager_.loadOfflineAnime(anime_id);
        if (!current) return std::unexpected(current.error());
        if (!*current) {
          std::lock_guard lock(mutex_);
          auto latest = anime_cache_.needsFullRefresh(anime_id)
                            ? std::nullopt
                            : anime_cache_.get(anime_id);
          current->emplace(SaveManager::OfflineAnime{
              .anime = latest ? std::move(*latest) : *batch.anime,
              .download_title = batch.title});
        }
        file =
            episode_path(save_manager_, selection, (*current)->download_title);
        fs::create_directories(file.parent_path());
        if (fs::exists(file) && (!(*current)->episodes.contains(selection) ||
                                 !fs::is_regular_file(file)))
          return failure("Download path already occupied: " + file.string());
        (*current)->episodes.insert(selection);
        auto pinned = save_manager_.saveOfflineAnime(**current);
        if (pinned || pinned.error().data.value("committed", false)) {
          std::lock_guard lock(mutex_);
          anime_cache_.restoreOffline((*current)->anime);
        }
        if (!pinned) return pinned;
        fs::rename(temp, file);
#ifdef __ANDROID__
        std::ofstream marker(file.string() + ".verified");
        marker << "1";
#endif
        return {};
      });
  if (!written) return std::unexpected(written.error());
  return path_argument(file);
}

yani::Result<std::int64_t>
Core::downloadVideos(std::int64_t anime_id,
                     const std::string &player,
                     const std::string &dubber,
                     const std::vector<std::string> &episodes,
                     bool sequential) {
  if (anime_id <= 0 || player.empty() || dubber.empty() || episodes.empty() ||
      episodes.size() > 1000 ||
      std::ranges::any_of(episodes, &std::string::empty))
    return failure(
        "Expected anime ID, player, dubber and 1 to 1000 episode numbers");
  if (yani::isDisabledPlayer(player)) return failure("Video provider is disabled");
  if (save_manager_.dataDirectory().empty())
    return failure("No data directory configured");

  auto batch = std::make_shared<DownloadBatch>();
  batch->anime_id = anime_id;
  batch->player = player;
  batch->dubber = dubber;
  batch->episodes = episodes;
  std::map<EpisodeKey, std::vector<std::size_t>> positions;
  for (std::size_t i = 0; i < episodes.size(); ++i)
    positions[{anime_id, player, dubber, episodes[i]}].push_back(i);

  std::lock_guard lock(download_mutex_);
  if (download_jobs_.size() - finished_downloads_.size() >= 128)
    return failure("Too many active download jobs");
  const auto id = ++next_download_id_;
  DownloadStatus status;
  status.remaining = episodes.size();
  status.files.resize(episodes.size());
  status.episode_progress.resize(episodes.size(), {{"state", "queued"}});
  std::list<std::function<void()>> work;
  // Schedule new transfers in request order. Existing transfers serve every
  // listener, even if a different client owns the original request.
  for (std::size_t i = 0; i < episodes.size(); ++i) {
    EpisodeKey key{anime_id, player, dubber, episodes[i]};
    if (positions.at(key).front() == i && !transfers_.contains(key))
      work.emplace_back(
          [this, key = std::move(key), batch] { run_download(key, *batch); });
  }
  // Publish listeners and the job together. The queue lock also prevents a
  // worker from reporting a result until the entire request is registered.
  const auto undo = [&] {
    for (const auto &[key, indices] : positions) {
      auto transfer = transfers_.find(key);
      if (transfer == transfers_.end()) continue;
      auto &listeners = transfer->second.listeners;
      while (!listeners.empty() && listeners.back().first == id)
        listeners.pop_back();
      if (listeners.empty()) transfers_.erase(transfer);
    }
    download_jobs_.erase(id);
  };
  try {
    for (const auto &[key, indices] : positions) {
      auto &transfer = transfers_[key];
      if (transfer.running) status.state = "running";
      for (auto index : indices) {
        transfer.listeners.emplace_back(id, index);
        if (transfer.running)
          status.episode_progress[index]["state"] = "running";
      }
    }
    download_jobs_.emplace(id, std::move(status));
    auto &workers = sequential ? sequential_downloads_ : download_workers_;
    if (!workers.submitBatch(std::move(work))) {
      undo();
      return failure("Download queue is full or stopping");
    }
  } catch (...) {
    undo();
    throw;
  }
  return id;
}

yani::Result<void> Core::interruptDownload(std::int64_t id) {
  std::lock_guard lock(download_mutex_);
  if (!download_jobs_.contains(id)) return failure("Unknown download job ID");
  for (auto &[key, transfer] : transfers_) {
    auto &listeners = transfer.listeners;
    if (std::ranges::all_of(
            listeners, [id](const auto &entry) { return entry.first == id; })) {
      transfer.interrupted->store(true);
      continue;
    }
    // A shared transfer continues for its other listeners.
    auto &job = download_jobs_.at(id);
    std::erase_if(listeners, [&](const auto &entry) {
      if (entry.first != id) return false;
      job.episode_progress[entry.second] = {{"state", "failed"}};
      job.error = yani::ApiError{.message = "Download interrupted"};
      if (--job.remaining == 0) {
        job.state = "failed";
        finished_downloads_.push_back(id);
        if (finished_downloads_.size() > 128) {
          download_jobs_.erase(finished_downloads_.front());
          finished_downloads_.pop_front();
        }
      }
      return true;
    });
  }
  download_retry_cv_.notify_all();
  return {};
}

nlohmann::json Core::listDownloads() {
  std::lock_guard storage(offline_mutex_);
  auto files = nlohmann::json::array();
  save_manager_.visitOfflineAnime([&](const auto &anime) {
    auto record = save_manager_.loadOfflineAnime(anime.anime_id);
    if (!record || !*record) return;
    for (const auto &selection : (*record)->episodes) {
      const auto &[player, dubber, episode] = selection;
      const auto file =
          episode_path(save_manager_, selection, (*record)->download_title);
      std::error_code ec;
      if (!fs::is_regular_file(file, ec)) {
        // Process death between the reversible rename and metadata commit.
        const auto staged = file.string() + ".deleting";
        if (!fs::is_regular_file(staged, ec)) continue;
        fs::rename(staged, file, ec);
        if (ec) continue;
      }
      files.push_back({{"anime_id", anime.anime_id},
                       {"title", anime.title},
                       {"player", player},
                       {"dubber", dubber},
                       {"episode", episode},
                       {"watched", (*record)->watched.contains(selection)},
                       {"path", path_argument(file)}});
    }
  });
  return files;
}

yani::Result<void>
Core::setDownloadWatched(std::int64_t anime_id,
                         const std::vector<std::string> &paths,
                         bool watched) {
  if (paths.empty() || paths.size() > 1000)
    return failure("Expected 1 to 1000 paths");
  std::lock_guard storage(offline_mutex_);
  auto current = save_manager_.loadOfflineAnime(anime_id);
  if (!current) return std::unexpected(current.error());
  if (!*current) return failure("Missing offline anime record");
  auto &record = **current;
  std::unordered_set<std::string> pending(paths.begin(), paths.end());
  for (const auto &selection : record.episodes) {
    auto path = episode_path(save_manager_, selection, record.download_title);
    if (!pending.erase(path_argument(path))) continue;
    if (watched) record.watched.insert(selection);
    else record.watched.erase(selection);
  }
  if (!pending.empty()) return failure("Unknown offline file");
  return save_manager_.saveOfflineAnime(record);
}

namespace {
constexpr auto removal_journal = "offline-removal.json";

// A journal describes an episode, never a path. Reject symlinks in the
// download tree before acting on a recovered intent.
bool safe_parent(const SaveManager &manager, const fs::path &file) {
  auto dir = file.parent_path();
  const auto root = fs::absolute(manager.dataDirectory()).lexically_normal();
  for (int i = 0; i < 4; ++i) {
    if (fs::is_symlink(fs::symlink_status(dir))) return false;
    dir = dir.parent_path();
  }
  return dir.lexically_normal() == root;
}
} // namespace

yani::Result<void>
SaveManager::beginRemoval(const OfflineAnime &record,
                          const std::array<std::string, 3> &selection) const {
  try {
    const auto file = episode_path(*this, selection, record.download_title);
    if (!safe_parent(*this, file)) return failure("Invalid download directory");
    const auto staged = file.string() + ".deleting";
    if (fs::exists(fs::symlink_status(staged)))
      return failure("Pending file already exists");
    const auto status = fs::symlink_status(file);
    if (fs::exists(status) && !fs::is_regular_file(status))
      return failure("Download is not a regular file");
    auto saved =
        writeStorageFile(removal_journal, {{"version", 1},
                                           {"anime_id", record.anime.anime_id},
                                           {"title", record.download_title},
                                           {"selection", selection}});
    if (!saved) return saved;
    if (fs::is_regular_file(status)) fs::rename(file, staged);
    return {};
  } catch (const std::exception &e) { return failure(e.what()); }
}

yani::Result<void> SaveManager::recoverRemoval() const {
  if (dataDirectory().empty()) return {};
  try {
    const auto journal = dataDirectory() / removal_journal;
    const auto status = fs::symlink_status(journal);
    if (!fs::exists(status)) return {};
    if (!fs::is_regular_file(status)) return failure("Invalid removal journal");
    std::ifstream input(journal);
    const auto doc = nlohmann::json::parse(input);
    input.close();
    if (doc.at("version") != 1 || !doc.at("anime_id").is_number_integer() ||
        doc.at("anime_id") <= 0 || doc.at("anime_id") > INT64_MAX ||
        !doc.at("selection").is_array() || doc.at("selection").size() != 3)
      return failure("Invalid removal journal");
    const auto id = doc.at("anime_id").get<std::int64_t>();
    const auto title = doc.at("title").get<std::string>();
    const auto selection =
        doc.at("selection").get<std::array<std::string, 3>>();
    const auto file = episode_path(*this, selection, title);
    if (!safe_parent(*this, file)) return failure("Invalid download directory");
    const auto staged = file.string() + ".deleting";
    const auto pending = fs::symlink_status(staged);
    if (fs::exists(pending) && !fs::is_regular_file(pending))
      return failure("Invalid staged file");
    auto record = loadOfflineAnime(id);
    if (!record) return std::unexpected(record.error());
    if (*record && (*record)->download_title == title &&
        (*record)->episodes.contains(selection)) {
      if (fs::exists(pending)) {
        if (fs::exists(fs::symlink_status(file)))
          return failure("Cannot restore over an existing download");
        fs::rename(staged, file);
      }
    } else {
      if (fs::exists(pending)) fs::remove(staged);
      if (!fs::exists(fs::symlink_status(file))) {
        const auto verified = file.string() + ".verified";
        if (fs::is_regular_file(fs::symlink_status(verified)))
          fs::remove(verified);
      }
    }
    fs::remove(journal);
    return {};
  } catch (const std::exception &e) { return failure(e.what()); }
}

// Resolve against the stored episode selection. A client cannot supply an
// arbitrary path to unlink, even inside the service data directory.
yani::Result<void> Core::removeDownload(std::int64_t anime_id,
                                        const std::string &path) {
  std::lock_guard lock(download_mutex_);
  std::lock_guard storage(offline_mutex_);
  if (auto pending = save_manager_.recoverRemoval(); !pending) return pending;
  auto current = save_manager_.loadOfflineAnime(anime_id);
  if (!current) return std::unexpected(current.error());
  if (!*current) return failure("Missing offline anime record");
  for (const auto &selection : (*current)->episodes) {
    const auto &[player, dubber, episode] = selection;
    const auto file =
        episode_path(save_manager_, selection, (*current)->download_title);
    if (path_argument(file) != path) continue;
    if (transfers_.contains({anime_id, player, dubber, episode}))
      return failure("Episode is downloading");
    auto intent = save_manager_.beginRemoval(**current, selection);
    if (!intent) return intent;
    (*current)->watched.erase(selection);
    (*current)->episodes.erase(selection);
    const bool last = (*current)->episodes.empty();
    auto result = last ? save_manager_.removeOfflineAnime(anime_id)
                       : save_manager_.saveOfflineAnime(**current);
    auto cleanup = save_manager_.recoverRemoval();
    if (!result && !(result.error().data.is_object() &&
                     result.error().data.value("committed", false)))
      return result;
    if (last) {
      std::lock_guard cache(mutex_);
      anime_cache_.unpinOffline(anime_id);
    }
    if (!cleanup) {
      cleanup.error().data = {{"committed", true}};
      return cleanup;
    }
    return result;
  }
  return failure("Unknown offline file");
}

void Core::run_download(const EpisodeKey &key, DownloadBatch &batch) {
  {
    std::lock_guard lock(download_mutex_);
    auto &transfer = transfers_.at(key);
    transfer.running = true;
    aniparser::media_interrupt = transfer.interrupted.get();
    for (const auto &[id, index] : transfer.listeners) {
      auto &job = download_jobs_.at(id);
      job.state = "running";
      job.episode_progress[index]["state"] = "running";
    }
  }
  yani::Result<std::string> result;
  try {
    const auto &episode = std::get<3>(key);
    result = download_episode(batch, episode, key);
    for (unsigned retry = 0;
         retry < 3 && !result && result.error().retryableNetwork(); ++retry) {
      {
        std::unique_lock lock(download_mutex_);
        if (download_retry_cv_.wait_for(
                lock, std::chrono::seconds(1 << retry), [this] {
                  return stopping_downloads_ || aniparser::interrupted();
                }))
          break;
      }
      // A shared batch may have cached a failed metadata request.
      DownloadBatch attempt{.anime_id = batch.anime_id,
                            .player = batch.player,
                            .dubber = batch.dubber,
                            .episodes = {episode}};
      result = download_episode(attempt, episode, key);
    }
  } catch (const std::exception &e) {
    result = failure(e.what());
  } catch (...) { result = failure("Unknown episode download failure"); }

  aniparser::media_interrupt = nullptr;
  std::lock_guard lock(download_mutex_);
  for (const auto &[id, index] : transfers_.at(key).listeners) {
    auto &job = download_jobs_.at(id);
    auto &episode = job.episode_progress[index];
    if (result) {
      episode.erase("scratch");
      job.files[index] = *result;
      episode["state"] = "completed";
    } else {
      episode["state"] = "failed";
      episode["error"] = result.error().message;
      episode["status"] = result.error().status;
      if (!job.error) job.error = result.error();
    }
    if (--job.remaining == 0) {
      job.state = job.error ? "failed" : "completed";
      finished_downloads_.push_back(id);
      if (finished_downloads_.size() > 128) {
        download_jobs_.erase(finished_downloads_.front());
        finished_downloads_.pop_front();
      }
    }
  }
  transfers_.erase(key);
}

yani::Result<Core::DownloadStatus>
Core::getDownloadStatus(std::int64_t id) const {
  DownloadStatus status;
  std::vector<std::pair<std::size_t, fs::path>> active;
  {
    std::lock_guard lock(download_mutex_);
    auto it = download_jobs_.find(id);
    if (it == download_jobs_.end()) return failure("Unknown download job ID");
    status = it->second;
    for (const auto &[key, transfer] : transfers_) {
      if (transfer.progress_directory.empty()) continue;
      for (const auto &[listener, index] : transfer.listeners)
        if (listener == id)
          active.emplace_back(index, transfer.progress_directory);
    }
  }
  for (const auto &[index, directory] : active)
    status.episode_progress[index].update(
        aniparser::download_progress(directory));
  return status;
}
