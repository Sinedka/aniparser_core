#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <system_error>

#include "core.hpp"

#ifdef _WIN32
#include <process.h>
#else
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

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

yani::Result<void> run_media_tool(std::vector<std::string> args) {
#ifdef _WIN32
  std::vector<std::wstring> wide;
  for (const auto &arg : args)
    wide.push_back(L"\"" + utf8_path(arg).wstring() + L"\"");
  std::vector<const wchar_t*> argv;
  for (const auto &arg : wide) argv.push_back(arg.c_str());
  argv.push_back(nullptr);
  if (_wspawnvp(_P_WAIT, utf8_path(args.front()).c_str(), argv.data()) != 0)
    return failure(args.front() + " failed to process the video");
#else
  std::vector<char*> argv;
  for (auto &arg : args) argv.push_back(arg.data());
  argv.push_back(nullptr);
  pid_t pid;
  const int err = posix_spawnp(&pid, args.front().c_str(), nullptr, nullptr,
                               argv.data(), environ);
  if (err)
    return failure("Cannot start " + args.front() + ": " +
                   std::generic_category().message(err));
  int status;
  pid_t waited;
  do {
    waited = waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  if (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
    return failure(args.front() + " failed to process the video");
#endif
  return {};
}

std::string path_argument(const fs::path &path) {
  const auto utf8 = path.u8string();
  return {utf8.begin(), utf8.end()};
}

yani::Result<void>
remux(std::string url,
      const fs::path &target,
      const std::function<yani::Result<void>(const fs::path &)> &publish) {
  if (url.starts_with("//")) url = "https:" + url;
  if ((!url.starts_with("https://") && !url.starts_with("http://")) ||
      url.find_first_of("\"\r\n") != std::string::npos || url.contains('\0'))
    return failure("Invalid stream URL");
  // Exclusive scratch directory on the destination filesystem. A reader can
  // only see the final MP4 after ffmpeg has closed it successfully.
  auto scratch = target.parent_path() / ".download-tmp";
  for (unsigned i = 0; !fs::create_directory(scratch); ++i)
    scratch = target.parent_path() / (".download-tmp-" + std::to_string(i));
  struct Cleanup {
    fs::path path;
    ~Cleanup() {
      std::error_code ec;
      fs::remove_all(path, ec);
    }
  } cleanup{scratch};
  auto temp = scratch / "video.mp4";
  const auto url_path =
      std::string_view(url).substr(0, url.find_first_of("?#"));
  std::vector<std::string> args{"ffmpeg", "-nostdin", "-loglevel", "error"};
  if (url_path.ends_with(".m3u8")) {
    // The native downloader reassembles fragments in playlist order, including
    // when an earlier fragment finishes after a later one.
    auto fetched = run_media_tool({"yt-dlp",
                                   "--ignore-config",
                                   "--no-plugin-dirs",
                                   "--use-extractors",
                                   "generic",
                                   "--no-playlist",
                                   "--no-cache-dir",
                                   "--quiet",
                                   "--no-progress",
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
                                   url});
    if (!fetched) return fetched;
    fs::path input;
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
    args.insert(args.end(),
                {"-xerror", "-rw_timeout", "30000000", "-protocol_whitelist",
                 "http,https,tcp,tls,crypto", "-i", url});
  }
  args.insert(args.end(), {"-map", "0:v:0", "-map", "0:a:0?", "-c", "copy",
                           "-f", "mp4", path_argument(temp)});
  auto muxed = run_media_tool(std::move(args));
  if (!muxed) return muxed;
  return publish(temp);
}

} // namespace

struct Core::DownloadBatch {
  std::int64_t anime_id;
  std::string player;
  std::string dubber;
  std::vector<std::string> episodes;
  std::once_flag prepare_once, catalog_once;
  yani::Result<yani::AnimeResult> anime;
  yani::Result<nlohmann::json> catalog;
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
                                                 const std::string &episode) {
  std::call_once(batch.prepare_once,
                 [&] { batch.anime = prepare_download(batch); });
  if (!batch.anime) return std::unexpected(batch.anime.error());
  const auto anime_id = batch.anime_id;
  const auto &player = batch.player;
  const auto &dubber = batch.dubber;
  const auto path_for = [&](const std::string &title) {
    auto name = component(title), p = component(player), d = component(dubber);
    return fs::absolute(save_manager_.dataDirectory()) / "downloads" /
           utf8_path(name) / utf8_path(p) / utf8_path(d) /
           utf8_path(name + "-" + p + "-" + d + "-" + component(episode) +
                     ".mp4");
  };
  fs::path file;
  const std::array selection{player, dubber, episode};
  {
    std::lock_guard storage(offline_mutex_);
    auto current = save_manager_.loadOfflineAnime(anime_id);
    if (!current) return std::unexpected(current.error());
    file = path_for(*current ? (*current)->download_title : batch.title);
    if (*current && (*current)->episodes.contains(selection) &&
        fs::is_regular_file(file))
      return path_argument(file);
    if (fs::exists(file))
      return failure("Download path already occupied: " + file.string());
  }
  std::string url;
  if (player == "AniLibria" && dubber == "AniLibria") {
    std::call_once(batch.catalog_once,
                   [&] { batch.catalog = yani::getAnilibriaVideos(anime_id); });
    if (!batch.catalog) return std::unexpected(batch.catalog.error());
    for (const auto &item : std::as_const(*batch.catalog).at("episodes"))
      if (item.contains("ordinal") && item.at("ordinal").dump() == episode &&
          !item.at("qualities").empty()) {
        url = item.at("qualities").front().at("url").get<std::string>();
        break;
      }
  } else {
    for (const auto &video : batch.anime->videos) {
      if (video.data.player != player || video.data.dubbing != dubber ||
          video.number != episode || !yani::supportsVideo(video.iframe_url))
        continue;
      auto options = backend_.videoOptions(video.iframe_url);
      if (!options) return std::unexpected(options.error());
      if (!options->empty()) url = options->front().url;
      break;
    }
  }
  if (url.empty()) return failure("No video for episode " + episode);
  fs::create_directories(file.parent_path());
  auto written =
      remux(url, file, [&](const fs::path &temp) -> yani::Result<void> {
        std::lock_guard storage(offline_mutex_);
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
        file = path_for((*current)->download_title);
        fs::create_directories(file.parent_path());
        if (fs::exists(file))
          return failure("Download path already occupied: " + file.string());
        (*current)->episodes.insert(selection);
        auto pinned = save_manager_.saveOfflineAnime(**current);
        if (pinned || pinned.error().data.value("committed", false)) {
          std::lock_guard lock(mutex_);
          anime_cache_.restoreOffline((*current)->anime);
        }
        if (!pinned) return pinned;
        fs::rename(temp, file);
        return {};
      });
  if (!written) return std::unexpected(written.error());
  return path_argument(file);
}

yani::Result<std::int64_t>
Core::downloadVideos(std::int64_t anime_id,
                     const std::string &player,
                     const std::string &dubber,
                     const std::vector<std::string> &episodes) {
  if (anime_id <= 0 || player.empty() || dubber.empty() || episodes.empty() ||
      episodes.size() > 1000 ||
      std::ranges::any_of(episodes, &std::string::empty))
    return failure(
        "Expected anime ID, player, dubber and 1 to 1000 episode numbers");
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
      for (auto index : indices) transfer.listeners.emplace_back(id, index);
    }
    download_jobs_.emplace(id, std::move(status));
    if (!download_workers_.submitBatch(std::move(work))) {
      undo();
      return failure("Download queue is full or stopping");
    }
  } catch (...) {
    undo();
    throw;
  }
  return id;
}

void Core::run_download(const EpisodeKey &key, DownloadBatch &batch) {
  {
    std::lock_guard lock(download_mutex_);
    auto &transfer = transfers_.at(key);
    transfer.running = true;
    for (const auto &listener : transfer.listeners)
      download_jobs_.at(listener.first).state = "running";
  }
  yani::Result<std::string> result;
  try {
    result = download_episode(batch, std::get<3>(key));
  } catch (const std::exception &e) {
    result = failure(e.what());
  } catch (...) { result = failure("Unknown episode download failure"); }

  std::lock_guard lock(download_mutex_);
  for (const auto &[id, index] : transfers_.at(key).listeners) {
    auto &job = download_jobs_.at(id);
    if (result) job.files[index] = *result;
    else if (!job.error) job.error = result.error();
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
  std::lock_guard lock(download_mutex_);
  auto it = download_jobs_.find(id);
  if (it == download_jobs_.end()) return failure("Unknown download job ID");
  return it->second;
}
