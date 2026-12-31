#include "policy.hpp"

#include <algorithm>
#include <numeric>
#include <string>
using Json = nlohmann::json;
namespace {
Json schedule(const Json &entries) {
  std::vector<size_t> order(entries.size());
  std::iota(order.begin(), order.end(), 0);
  std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) {
    return entries.at(a).at(0) < entries.at(b).at(0);
  });
  auto result = Json::array();
  for (auto index : order) {
    const auto &day = entries.at(index).at(1);
    if (result.empty() || result.back().at("day") != day)
      result.push_back({{"day", day}, {"indices", Json::array()}});
    result.back().at("indices").push_back(index);
  }
  return result;
}
Json alerts(const Json &p) {
  auto items = Json::array();
  for (const auto &item : p.at("items"))
    if (item.value("unread", false)) items.push_back(item);
  if (items.empty()) return {{"count", 0}, {"show", false}};
  const auto newest = items.front().at("seq").get<int64_t>();
  const bool fresh = newest > p.at("latest").get<int64_t>();
  const bool update =
      p.at("active").get<bool>() &&
      (newest != p.at("shown") || items.size() != p.at("count"));
  auto lines = Json::array();
  for (const auto &item : items) {
    const auto name = item.at("display_name").get<std::string>();
    const auto &kind = item.at("kind");
    if (kind == "request") lines.push_back("Заявка в друзья от " + name);
    else if (kind == "accepted") lines.push_back("Теперь вы друзья с " + name);
    else
      lines.push_back(
          name + (kind == "recommend" ? " советует «" : " благодарит за «") +
          item.at("title").get<std::string>() + "»");
    if (lines.size() == 4) break;
  }
  return {{"count", items.size()},
          {"show", fresh || update},
          {"fresh", fresh},
          {"newest", newest},
          {"lines", lines}};
}
} // namespace
Json aniparser::decide(const Json &p) {
  const auto op = p.at("op").get<std::string>();
  if (op == "schedule") return schedule(p.at("entries"));
  if (op == "checkAlerts") {
    const int count = p.at("count").get<int>();
    const bool foreground = !p.at("background").get<bool>();
    const bool skip =
        foreground && (count < 0 || (count == p.at("last") &&
                                     p.at("elapsed").get<int64_t>() < 25000));
    return {{"clear", foreground && count == 0}, {"fetch", !skip}};
  }
  if (op == "alerts") return alerts(p);
  if (op == "avatar") {
    const int w = p.at("width").get<int>(), h = p.at("height").get<int>();
    const int side = std::min(w, h);
    if (side <= 0) throw std::invalid_argument("image dimensions");
    return {
        {"x", (w - side) / 2}, {"y", (h - side) / 2},
        {"side", side},        {"size", 256},
        {"jpeg", 86},          {"sample", std::max(1, std::max(w, h) / 768)}};
  }
  if (op == "offline")
    return p.at("manual").get<bool>() || !p.at("online").get<bool>();
  if (op == "playback") {
    const auto &options = p.at("options");
    size_t fallback = 0;
    for (size_t i = 0; i < options.size(); ++i) {
      if (options.at(i) == p.at("preferred")) return i;
      if (p.value("source", false) && options.at(i).is_string()) {
        auto name = options.at(i).get<std::string>();
        for (auto &c : name)
          if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (name == "kodik") fallback = i;
      }
    }
    return fallback;
  }
  if (op == "autoNext")
    return p.at("enabled").get<bool>() && p.at("available").get<bool>() &&
                   !p.at("handled").get<bool>()
               ? 5
               : 0;
  if (op == "queue") return queueDecision(p);
  throw std::invalid_argument("Unknown policy");
}

#ifdef _WIN32
#define ANI_EXPORT __declspec(dllexport)
#else
#define ANI_EXPORT __attribute__((visibility("default")))
#endif
extern "C" ANI_EXPORT char* aniparser_decide(const char* input) noexcept {
  try {
    if (!input) return nullptr;
    auto output = aniparser::decide(Json::parse(input)).dump();
    auto result = new char[output.size() + 1];
    std::copy_n(output.c_str(), output.size() + 1, result);
    return result;
  } catch (...) { return nullptr; }
}
extern "C" ANI_EXPORT void aniparser_free(char* result) noexcept {
  delete[] result;
}
