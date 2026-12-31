#pragma once

#include <api.hpp>

#include <atomic>
#include <filesystem>

namespace aniparser {
// A pool thread executes one episode at a time. Never signal unrelated tools.
inline thread_local const std::atomic_bool* media_interrupt = nullptr;
inline bool interrupted() { return media_interrupt && media_interrupt->load(); }
yani::Result<void> runMediaTool(std::vector<std::string> args,
                                const std::filesystem::path &log,
                                bool reads_network);
}
