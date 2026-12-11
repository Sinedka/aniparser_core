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

yani::Result<void>
remux(std::string url,
      const fs::path &target,
      const std::function<yani::Result<void>()> &before_publish) {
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
      fs::remove(path / "video.mp4", ec);
      fs::remove(path, ec);
    }
  } cleanup{scratch};
  auto temp = scratch / "video.mp4";
  std::vector<std::string> args{"ffmpeg",
                                "-nostdin",
                                "-loglevel",
                                "error",
                                "-xerror",
                                "-rw_timeout",
                                "30000000",
                                "-protocol_whitelist",
                                "http,https,tcp,tls,crypto",
                                "-i",
                                url,
                                "-map",
                                "0:v:0",
                                "-map",
                                "0:a:0?",
                                "-c",
                                "copy",
                                "-f",
                                "mp4"};
#ifdef _WIN32
  std::vector<std::wstring> wide;
  for (const auto &arg : args)
    wide.push_back(L"\"" + utf8_path(arg).wstring() + L"\"");
  wide.push_back(L"\"" + temp.wstring() + L"\"");
  std::vector<const wchar_t*> argv;
  for (const auto &arg : wide) argv.push_back(arg.c_str());
  argv.push_back(nullptr);
  if (_wspawnvp(_P_WAIT, L"ffmpeg", argv.data()) != 0)
    return failure("ffmpeg failed to download the video");
#else
  args.push_back(temp.string());
  std::vector<char*> argv;
  for (auto &arg : args) argv.push_back(arg.data());
  argv.push_back(nullptr);
  pid_t pid;
  const int err =
      posix_spawnp(&pid, "ffmpeg", nullptr, nullptr, argv.data(), environ);
  if (err)
    return failure("Cannot start ffmpeg: " +
                   std::generic_category().message(err));
  int status;
  pid_t waited;
  do {
    waited = waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  if (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
    return failure("ffmpeg failed to download the video");
#endif
  auto recorded = before_publish();
  if (!recorded) return recorded;
  fs::rename(temp, target);
  return {};
}
} // namespace

yani::Result<std::vector<std::string>>
Core::downloadVideos(std::int64_t anime_id,
                     const std::string &player,
                     const std::string &dubber,
                     const std::vector<std::string> &episodes) try {
  if (anime_id <= 0 || player.empty() || dubber.empty() || episodes.empty() ||
      std::ranges::any_of(episodes, &std::string::empty))
    return failure("Expected anime ID, player, dubber and episode numbers");
  if (save_manager_.dataDirectory().empty())
    return failure("No data directory configured");

  std::lock_guard transfer(download_mutex_);
  auto saved = save_manager_.loadOfflineAnime(anime_id);
  if (!saved) return std::unexpected(saved.error());
  std::optional<yani::AnimeResult> anime;
  {
    std::lock_guard lock(mutex_);
    if (!anime_cache_.needsFullRefresh(anime_id))
      anime = anime_cache_.get(anime_id);
  }
  if (!anime && *saved &&
      std::ranges::all_of(episodes, [&](const auto &episode) {
        return (*saved)->episodes.contains({player, dubber, episode});
      }))
    anime = (*saved)->anime;
  if (!anime) {
    auto fresh = backend_.anime(anime_id, true);
    if (fresh && fresh->anime_id != anime_id)
      return failure("Anime ID mismatch");
    if (fresh) {
      anime = std::move(*fresh);
      if (*saved) {
        std::lock_guard storage(offline_mutex_);
        {
          std::lock_guard lock(mutex_);
          if (!anime_cache_.needsFullRefresh(anime_id))
            anime = anime_cache_.get(anime_id);
        }
        (*saved)->anime = *anime;
        if (auto write = save_manager_.saveOfflineAnime(**saved); !write)
          return std::unexpected(write.error());
      }
    } else if (*saved) anime = (*saved)->anime;
    else return std::unexpected(fresh.error());
  }
  if (anime->anime_id != anime_id) return failure("Anime ID mismatch");
  const auto title = *saved                 ? (*saved)->download_title
                     : anime->title.empty() ? std::to_string(anime_id)
                                            : anime->title;
  auto name = component(title);
  auto p = component(player), d = component(dubber);
  auto dir = fs::absolute(save_manager_.dataDirectory()) / "downloads" /
             utf8_path(name) / utf8_path(p) / utf8_path(d);
  const bool libria = player == "AniLibria" && dubber == "AniLibria";
  nlohmann::json catalog;
  std::vector<std::string> files;
  for (const auto &episode : episodes) {
    auto file = dir / utf8_path(name + "-" + p + "-" + d + "-" +
                                component(episode) + ".mp4");
    const std::array key{player, dubber, episode};
    if (!fs::is_regular_file(file) || !*saved ||
        !(*saved)->episodes.contains(key)) {
      if (fs::exists(file))
        return failure("Download path already occupied: " + file.string());
      std::string url;
      if (libria) {
        if (catalog.is_null()) {
          auto release = yani::getAnilibriaVideos(anime_id);
          if (!release) return std::unexpected(release.error());
          catalog = std::move(release->at("episodes"));
        }
        for (const auto &item : catalog)
          if (item.contains("ordinal") &&
              item.at("ordinal").dump() == episode &&
              !item.at("qualities").empty()) {
            url = item.at("qualities").front().at("url").get<std::string>();
            break;
          }
      } else {
        for (const auto &video : anime->videos) {
          if (video.data.player != player || video.data.dubbing != dubber ||
              video.number != episode || !yani::supportsVideo(video.iframe_url))
            continue;
          auto options = backend_.videoOptions(video.iframe_url);
          if (!options) return std::unexpected(options.error());
          // All registered extractors return qualities in descending order.
          if (!options->empty()) url = options->front().url;
          break;
        }
      }
      if (url.empty()) return failure("No video for episode " + episode);
      fs::create_directories(dir);
      auto written = remux(url, file, [&]() -> yani::Result<void> {
        std::lock_guard storage(offline_mutex_);
        auto current = save_manager_.loadOfflineAnime(anime_id);
        if (!current) return std::unexpected(current.error());
        if (!*current) {
          std::lock_guard lock(mutex_);
          auto latest = anime_cache_.needsFullRefresh(anime_id)
                            ? std::nullopt
                            : anime_cache_.get(anime_id);
          current->emplace(SaveManager::OfflineAnime{
              .anime = latest ? std::move(*latest) : *anime,
              .download_title = title});
        }
        (*current)->episodes.insert(key);
        auto pinned = save_manager_.saveOfflineAnime(**current);
        if (pinned || pinned.error().data.value("committed", false)) {
          std::lock_guard lock(mutex_);
          anime_cache_.restoreOffline((*current)->anime);
        }
        if (!pinned) return pinned;
        saved = std::move(current);
        return {};
      });
      if (!written) return std::unexpected(written.error());
    }
    auto path = file.u8string();
    files.emplace_back(path.begin(), path.end());
  }
  return files;
} catch (const std::exception &e) { return failure(e.what()); }
