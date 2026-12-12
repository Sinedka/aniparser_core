#pragma once

#include <api.hpp>

#include <filesystem>

namespace aniparser {
yani::Result<void> runMediaTool(std::vector<std::string> args,
                                const std::filesystem::path &log,
                                bool reads_network);
}
