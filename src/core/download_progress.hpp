#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace aniparser {

inline nlohmann::json ytdlp_progress(const std::filesystem::path &log) {
  std::ifstream input(log, std::ios::binary | std::ios::ate);
  if (!input) return nlohmann::json::object();
  const auto size = static_cast<std::streamoff>(input.tellg());
  input.seekg(std::max<std::streamoff>(0, size - 16384));
  constexpr std::string_view prefix = "ANIPARSER_PROGRESS ";
  auto latest = nlohmann::json::object();
  for (std::string line; std::getline(input, line);) {
    if (!line.starts_with(prefix)) continue;
    auto sample = nlohmann::json::parse(line.begin() + prefix.size(),
                                        line.end(), nullptr, false);
    if (sample.is_object()) latest = std::move(sample);
  }
  const auto number = [&](const char* key) {
    const auto value = latest.find(key);
    return value != latest.end() && value->is_number() ? value->get<double>()
                                                       : -1;
  };
  auto progress = nlohmann::json::object();
  const auto bytes = number("downloaded_bytes");
  auto total = number("total_bytes");
  if (total <= 0) total = number("total_bytes_estimate");
  const auto fragments = number("fragment_count");
  const auto fragment = number("fragment_index");
  const auto speed = number("speed");
  const auto eta = number("eta");
  if (bytes >= 0) progress["bytes"] = bytes;
  if (total > 0) progress["total_bytes"] = total;
  if (total > 0 && bytes >= 0)
    progress["fraction"] = std::clamp(bytes / total, 0.0, 1.0);
  else if (fragments > 0 && fragment >= 0)
    progress["fraction"] = std::clamp(fragment / fragments, 0.0, 1.0);
  if (speed > 0) progress["bytes_per_second"] = speed;
  if (eta >= 0) progress["seconds_left"] = eta;
  return progress;
}

inline double download_duration(const std::filesystem::path &log) {
  std::ifstream input(log);
  for (std::string line; std::getline(input, line);) {
    constexpr std::string_view prefix = "  Duration: ";
    if (!line.starts_with(prefix)) continue;
    auto duration = std::string_view(line).substr(prefix.size());
    const auto first = duration.find(':');
    if (first == duration.npos) return 0;
    const auto second = duration.find(':', first + 1);
    if (second == duration.npos) return 0;
    double hours{}, minutes{}, seconds{};
    const auto end = duration.data() + duration.size();
    if (std::from_chars(duration.data(), duration.data() + first, hours).ec !=
            std::errc{} ||
        std::from_chars(duration.data() + first + 1, duration.data() + second,
                        minutes)
                .ec != std::errc{} ||
        std::from_chars(duration.data() + second + 1, end, seconds).ec !=
            std::errc{})
      return 0;
    return hours * 3600 + minutes * 60 + seconds;
  }
  return 0;
}

inline nlohmann::json
download_progress(const std::filesystem::path &directory) {
  auto progress = nlohmann::json::object();
  if (directory.empty()) return progress;

  std::ifstream input(directory / "media.progress",
                      std::ios::binary | std::ios::ate);
  if (!input) return ytdlp_progress(directory / "media.log");
  const auto duration = download_duration(directory / "media.log");
  if (duration > 0) progress["duration"] = duration;
  const auto size = static_cast<std::streamoff>(input.tellg());
  input.seekg(std::max<std::streamoff>(0, size - 8192));
  if (size > 8192) {
    std::string remainder;
    std::getline(input, remainder);
  }

  auto sample = nlohmann::json::object();
  for (std::string line; std::getline(input, line);) {
    const auto separator = line.find('=');
    if (separator == line.npos) continue;
    const auto key = std::string_view(line).substr(0, separator);
    if (key == "progress") {
      if (line == "progress=end") progress["finished"] = true;
      progress.update(sample);
      sample.clear();
      continue;
    }
    auto value = std::string_view(line).substr(separator + 1);
    while (value.starts_with(' ')) value.remove_prefix(1);
    double number{};
    const auto parsed =
        std::from_chars(value.data(), value.data() + value.size(), number);
    if (parsed.ec != std::errc{} || !std::isfinite(number) || number < 0)
      continue;
    if (key == "frame") sample["frames"] = number;
    else if (key == "out_time_us") sample["position"] = number / 1'000'000;
    else if (key == "total_size") sample["bytes"] = number;
    else if (key == "speed") sample["speed"] = number;
  }
  return progress;
}

inline bool incomplete_download(const std::filesystem::path &directory) {
  const auto metrics = download_progress(directory);
  const auto duration = metrics.value("duration", 0.0);
  const auto position = metrics.value("position", 0.0);
  return !metrics.value("finished", false) ||
         metrics.value("frames", 0.0) < 1 ||
         (duration > 0 &&
          position + std::max(2.0, duration * 0.005) < duration);
}

} // namespace aniparser
