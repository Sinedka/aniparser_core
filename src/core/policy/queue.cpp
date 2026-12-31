#include <algorithm>
#include <numeric>
#include <set>

#include "policy.hpp"
using Json = nlohmann::json;
namespace {
const Json &fields(const Json &job, const char* name) {
  static const Json empty = Json::object();
  return job.contains(name) ? job.at(name) : empty;
}
void remove(Json &job, const char* name, const std::string &key) {
  if (job.contains(name)) job.at(name).erase(key);
}
bool pending(const Json &job, size_t i) {
  const auto k = std::to_string(i);
  return job.at("files").at(i).is_null() &&
         !fields(job, "paused").contains(k) &&
         !fields(job, "cancelled").contains(k) &&
         !fields(job, "episode_errors").contains(k);
}
Json command(Json job, const Json &cmd) {
  const auto &action = cmd.at("action");
  const auto index = cmd.value("index", -1);
  const auto indices = cmd.value("indices", std::set<int>{});
  for (int i = 0; i < static_cast<int>(job.at("files").size()); ++i) {
    auto k = std::to_string(i);
    if ((cmd.contains("indices") && !indices.contains(i)) ||
        (index != -1 && index != i) || !job.at("files").at(i).is_null() ||
        fields(job, "cancelled").contains(k))
      continue;
    if (action == "cancel" || action == "pause") remove(job, "priority", k);
    if (action == "cancel") {
      job["cancelled"][k] = true;
      remove(job, "paused", k);
      remove(job, "episode_errors", k);
    } else if (action == "pause") {
      if (!fields(job, "episode_errors").contains(k)) job["paused"][k] = true;
    } else if (action == "resume" || action == "next") {
      for (auto name :
           {"paused", "episode_errors", "attempts_by_episode", "retry_times"})
        remove(job, name, k);
      if (action == "next") job["priority"][k] = cmd.at("order");
    } else throw std::invalid_argument("Unknown queue command");
  }
  for (auto name : {"offline_since", "error", "status"}) job.erase(name);
  job["state"] = "queued";
  return job;
}
Json summary(const Json &job, bool online, int64_t now) {
  bool queued = false;
  for (size_t i = 0; i < job.at("files").size(); ++i)
    if (pending(job, i)) {
      queued = true;
      break;
    }
  const auto &errors = fields(job, "episode_errors");
  Json result = Json::object();
  if (!fields(job, "live_ids").empty()) result["state"] = "running";
  else if (queued && !online) {
    auto since = job.value("offline_since", now);
    result["offline_since"] = since;
    result["state"] = "waiting";
    if (now > since && now - since > 900000) {
      result["state"] = "failed";
      result["error"] = "Нет соединения. Продолжите, когда появится сеть.";
    }
  } else if (queued) result["state"] = "queued";
  else if (!fields(job, "paused").empty()) result["state"] = "paused";
  else if (!errors.empty()) result = errors.front();
  else
    result["state"] =
        fields(job, "cancelled").empty() ? "completed" : "cancelled";
  return result;
}
Json plan(const Json &jobs, int64_t now, int active) {
  // Stable order breaks priority ties by journal timestamp, then episode.
  int orderedSlots = 3;
  std::vector<std::pair<int64_t, size_t>> order;
  for (size_t i = 0; i < jobs.size(); ++i) {
    const auto &j = jobs.at(i);
    if (j.value("sequential", false)) orderedSlots -= j.value("running", 0);
    if (j.value("unavailable", false)) continue;
    int64_t rank = 0;
    for (const auto &v : fields(j, "priority"))
      rank = std::max(rank, v.get<int64_t>());
    order.emplace_back(rank, i);
  }
  const auto higher = [](const auto &a, const auto &b) {
    return a.first > b.first;
  };
  std::stable_sort(order.begin(), order.end(), higher);
  auto groups = Json::array();
  for (auto [rank, index] : order) {
    const auto &j = jobs.at(index);
    std::vector<std::pair<int64_t, size_t>> candidates;
    for (size_t i = 0; i < j.at("files").size(); ++i) {
      auto k = std::to_string(i);
      if (pending(j, i) && !fields(j, "live_ids").contains(k) &&
          fields(j, "retry_times").value(k, int64_t{}) <= now)
        candidates.emplace_back(fields(j, "priority").value(k, int64_t{}), i);
    }
    std::stable_sort(candidates.begin(), candidates.end(), higher);
    auto indices = Json::array();
    for (auto [priority, i] : candidates) indices.push_back(i);
    if (!indices.empty())
      groups.push_back({{"index", index}, {"indices", indices}});
  }
  return {{"slots", std::max(0, 8 - active)},
          {"ordered", std::max(0, orderedSlots)},
          {"groups", groups}};
}
// Use aggregate throughput, estimating an unknown size from the other
// episodes. With no byte samples, fall back to playback-time progress.
Json eta(const Json &samples) {
  if (samples.empty()) return nullptr;
  if (samples.size() == 1) return samples.front().at("seconds");
  double bytes = 0, rate = 0, perSecond = 0, left = 0, knownLeft = 0,
         unknownLeft = 0;
  size_t count = 0;
  for (const auto &sample : samples) {
    const double size = sample.at("size").get<double>();
    const double fraction = 1 - sample.at("fraction").get<double>();
    const auto &seconds = sample.at("seconds");
    if (size > 0) {
      bytes += size;
      ++count;
      knownLeft += size * fraction;
    } else unknownLeft += fraction;
    left += fraction;
    rate += sample.at("rate").get<double>();
    if (seconds.is_number() && seconds.get<double>() > 0)
      perSecond += fraction / seconds.get<double>();
  }
  if (count && rate > 0)
    return (knownLeft + unknownLeft * bytes / count) / rate;
  if (perSecond > 0) return left / perSecond;
  return nullptr;
}
} // namespace
Json aniparser::queueDecision(const Json &p) {
  const auto &action = p.at("action");
  const auto now = p.value("now", int64_t{});
  if (action == "eta") return eta(p.at("samples"));
  if (action == "plan")
    return plan(p.at("jobs"), now, p.at("active").get<int>());
  if (action == "command") return command(p.at("job"), p.at("command"));
  if (action == "summary")
    return summary(p.at("job"), p.at("online").get<bool>(), now);
  if (action == "failure") {
    const auto count = p.at("count").get<int>();
    if (!p.at("online").get<bool>()) return Json::object();
    if (p.at("retryable").get<bool>() && count >= 0 && count < 3)
      return {{"count", count + 1}, {"retry", now + (5000LL << count)}};
    return {{"failed", true}};
  }
  if (action == "lead") {
    const auto &job = p.at("job");
    int best = -1;
    for (auto &value : p.at("running")) {
      int i = value.get<int>();
      if (i < 0 || !pending(job, i)) continue;
      if (job.value("lead", -1) == i) return {{"lead", i}};
      const auto &rank = fields(job, "priority");
      if (best < 0 || rank.value(std::to_string(i), int64_t{}) >
                          rank.value(std::to_string(best), int64_t{}))
        best = i;
    }
    return {{"lead", best}};
  }
  throw std::invalid_argument("Unknown queue operation");
}
