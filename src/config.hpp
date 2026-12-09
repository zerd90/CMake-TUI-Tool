#pragma once

#include "types.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace ctt {

std::filesystem::path app_config_path();
std::filesystem::path toolchain_config_path();

AppConfig load_app_config();
void save_app_config(const AppConfig& cfg);
std::vector<Toolchain> load_toolchains();
void save_toolchains(const std::vector<Toolchain>& toolchains);

std::string app_config_to_json(const AppConfig& cfg);
AppConfig app_config_from_json(const std::string& text, bool* ok);
std::string toolchains_to_json(const std::vector<Toolchain>& toolchains);

}  // namespace ctt
