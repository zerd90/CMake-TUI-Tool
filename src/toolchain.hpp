#pragma once

#include "types.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ctt {

std::optional<std::string> extract_version(std::string_view text);
std::optional<std::string> compiler_stem(std::string_view path);
std::vector<Toolchain> scan_toolchains(const std::function<void(std::string)>& progress);

}  // namespace ctt
