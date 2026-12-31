#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>

#include "core.hpp"
#include "video_extractor.hpp"

namespace {
using J = nlohmann::json;
using Numbers = std::set<std::string>;

std::int64_t positive(const J &v) {
  if (!v.is_number_integer() || v <= 0 ||
      (v.is_number_unsigned() && v.get<std::uint64_t>() > INT64_MAX))
    throw std::invalid_argument("Invalid episode alert identifier");
  return v.get<std::int64_t>();
}

std::string field(const J &v) {
  if (!v.is_string() || v.get_ref<const std::string &>().empty() ||
      v.get_ref<const std::string &>().size() > 4096)
    throw std::invalid_argument("Invalid episode alert field");
  return v.get<std::string>();
}

std::string canonical(std::string s) {
  s.erase(0, s.find_first_not_of(" \t\r\n"));
  s.erase(s.find_last_not_of(" \t\r\n") + 1);
  const auto dot = s.find('.');
  if (s.find_first_not_of("0123456789.") == std::string::npos &&
      dot == s.rfind('.') && !s.empty()) {
    if (dot != std::string::npos) {
      while (s.ends_with('0')) s.pop_back();
      if (s.ends_with('.')) s.pop_back();
    }
    s.erase(0, s.find_first_not_of('0'));
    if (s.empty() || s.front() == '.') s.insert(0, "0");
  }
  return s;
}

Numbers numbers(const J &rule, const yani::AnimeResult &anime) {
  Numbers result;
  for (const auto &v : anime.videos) {
    if (!yani::supportsVideo(v.iframe_url) || v.data.player.empty() ||
        v.data.dubbing.empty() || yani::isDisabledPlayer(v.data.player))
      continue;
    if (rule.contains("player") && (rule.at("player") != v.data.player ||
                                    rule.at("dub") != v.data.dubbing))
      continue;
    auto n = canonical(v.number);
    if (!n.empty()) result.insert(n);
  }
  return result;
}

double order(const std::string &s) {
  double n = 0;
  auto end = s.data() + s.size();
  auto r = std::from_chars(s.data(), end, n);
  return r.ec == std::errc{} && r.ptr == end && std::isfinite(n) ? n : INFINITY;
}

auto now() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch())
      .count();
}

J snapshot(const J &rules) {
  J list = J::array();
  for (auto rule : rules) {
    const auto &state = rule.at("state");
    for (auto key : {"latest", "time", "checked"})
      if (state.contains(key)) rule[key] = state.at(key);
    rule.erase("state");
    rule.erase("generation");
    list.push_back(std::move(rule));
  }
  std::sort(list.begin(), list.end(), [](const J &a, const J &b) {
    return a.value("checked", 0LL) < b.value("checked", 0LL);
  });
  return {{"alerts", std::move(list)}};
}
} // namespace

J Core::episodeAlerts(const J &request) {
  auto &db = save_manager_.storage();
  std::unique_lock lock(episode_alert_mutex_);
  const auto &method = request.at("method");
  if (method == "listEpisodeAlerts") return snapshot(db.episodeAlerts());
  if (method == "ackEpisodeAlert") {
    auto id = positive(request.at("anime_id"));
    auto rule = db.episodeAlerts(id).at(std::to_string(id));
    auto &state = rule.at("state");
    if (rule.at("seq") != positive(request.at("seq")) ||
        state.at("pending").at("time") != positive(request.at("time")))
      throw std::runtime_error("Stale episode alert");
    state["latest"] = state.at("pending").at("text");
    state["time"] = state.at("pending").at("time");
    state.erase("pending");
    return {{"accepted", db.updateEpisodeState(id, rule.at("seq"), state)}};
  }
  const bool importing = method == "importEpisodeAlerts";
  if (!importing && method != "setEpisodeAlert")
    throw std::invalid_argument("Invalid alert operation");
  const auto &input = request.at("rule");
  auto id = positive(input.at("id"));
  if (!input.at("enabled").get<bool>()) {
    if (importing) throw std::invalid_argument("Cannot import disabled rule");
    db.saveEpisodeAlert(id, nullptr, nullptr, false);
  } else {
    J rule = {{"title", field(input.at("title"))}};
    if (input.contains("player") || input.contains("dub")) {
      rule["player"] = field(input.at("player"));
      rule["dub"] = field(input.at("dub"));
    }
    if (rule.dump().size() > 32000)
      throw std::invalid_argument("Alert too large");
    J state = J::object();
    if (importing) {
      Numbers seen;
      if (!input.at("seen").is_array())
        throw std::invalid_argument("Invalid baseline");
      for (const auto &v : input.at("seen")) seen.insert(canonical(field(v)));
      state["seen"] = seen;
      if (input.contains("latest")) {
        state["latest"] = field(input.at("latest"));
        state["time"] = positive(input.at("time"));
      }
    } else {
      std::optional<yani::AnimeResult> anime;
      {
        std::lock_guard guard(mutex_);
        anime = anime_cache_.get(id);
      }
      if (!anime) throw std::runtime_error("Open the anime before subscribing");
      state["seen"] = numbers(rule, *anime);
    }
    db.saveEpisodeAlert(id, rule, state, importing);
  }
  auto result = snapshot(db.episodeAlerts());
  lock.unlock();
  flushSync();
  return result;
}

void Core::checkEpisodeAlert(std::int64_t id, AlertReply reply) {
  auto key = std::to_string(id);
  auto &db = save_manager_.storage();
  J rule;
  {
    std::lock_guard lock(episode_alert_mutex_);
    rule = db.episodeAlerts(id).at(key);
    rule["state"]["checked"] = now();
    db.updateEpisodeState(id, rule.at("seq"), rule.at("state"));
  }
  if (rule["state"].contains("pending")) {
    reply({{"ok", true}, {"alert", rule["state"]["pending"]}});
    return;
  }
  auto refreshing = std::make_shared<bool>(false);
  subscribeAnime(
      id,
      [this, key, seq = rule.at("seq"), refreshing, reply = std::move(reply)](
          std::int64_t anime_id, std::optional<yani::AnimeResult> anime,
          bool updated, std::optional<yani::ApiError> error) {
        if (!updated && *refreshing) return;
        J result = {{"ok", true}};
        try {
          if (error || !anime) {
            result = {{"ok", false},
                      {"error", error ? error->message : "Missing anime"},
                      {"status", error ? error->status : 0}};
          } else {
            std::lock_guard lock(episode_alert_mutex_);
            auto &storage = save_manager_.storage();
            auto rules = storage.episodeAlerts(anime_id);
            if (rules.contains(key) && rules.at(key).at("seq") == seq) {
              auto &current = rules.at(key);
              auto &state = current.at("state");
              auto available = numbers(current, *anime);
              // A rule received from another device starts with a local
              // baseline.
              if (!state.contains("seen")) state["seen"] = available;
              auto known = state.at("seen").get<Numbers>();
              std::vector<std::string> fresh;
              for (auto &number : available)
                if (known.insert(number).second) fresh.push_back(number);
              if (!fresh.empty() && !state.contains("pending")) {
                std::stable_sort(
                    fresh.begin(), fresh.end(),
                    [](auto &a, auto &b) { return order(a) < order(b); });
                std::string text =
                    fresh.size() == 1 ? "Новая серия: " : "Новые серии: ";
                for (size_t i = 0; i < fresh.size(); ++i) {
                  if (i == 8) {
                    text += ", …";
                    break;
                  }
                  if (i) text += ", ";
                  text += fresh[i];
                }
                if (current.contains("dub"))
                  text += " · " + field(current.at("dub")) + " · " +
                          field(current.at("player"));
                state["seen"] = known;
                state["pending"] = {{"time", now()},
                                    {"seq", seq},
                                    {"title", current.at("title")},
                                    {"text", text},
                                    {"episodes", fresh}};
              }
              if (storage.updateEpisodeState(anime_id, seq, state) &&
                  state.contains("pending"))
                result["alert"] = state.at("pending");
            }
          }
        } catch (const std::exception &e) {
          result = {{"ok", false}, {"error", e.what()}};
        }
        reply(std::move(result));
      },
      true, refreshing.get());
}
