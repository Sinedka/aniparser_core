#pragma once
#include <nlohmann/json.hpp>

namespace aniparser {
nlohmann::json queueDecision(const nlohmann::json &input);
nlohmann::json decide(const nlohmann::json &input);
} // namespace aniparser
