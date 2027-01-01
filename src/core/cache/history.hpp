#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace aniparser {
struct AnimeSaveData {
  std::int64_t anime_id = 0;
  std::string player;
  std::string dubber;
  std::string episode;
  std::int64_t time = 0;
  bool operator==(const AnimeSaveData &) const = default;
};

// One collection operation owns exactly one persistent key. Cropping a
// collection to the visible window must never issue an implicit remove.
enum class LibraryField { History, Favorite, Status, Progress };
struct PersistentState {
  std::vector<std::int64_t> history;
  std::vector<std::int64_t> favorites;
  std::array<std::vector<std::int64_t>, 4> anime_states;
  std::vector<AnimeSaveData> save_data;
};
} // namespace aniparser
