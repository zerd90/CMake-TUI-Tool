#pragma once

#include "types.hpp"

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ctt {

std::map<std::string, std::string> parse_cmake_cache(const std::filesystem::path& path);
bool is_multi_config(const Toolchain& toolchain);
std::string msvc_vcvars_arch(const Toolchain& toolchain);
std::vector<std::string> configure_compiler_args(const Toolchain& toolchain);
std::vector<std::string> prioritize_targets(std::vector<std::string> targets);
std::vector<std::string> parse_cmake_target_help(std::string_view output);
std::vector<std::string> scan_targets_from_build(const std::filesystem::path& build_dir);
std::vector<RunTarget> scan_executable_targets_from_build(const std::filesystem::path& build_dir);
void request_cmake_codemodel(const std::filesystem::path& build_dir);
std::string display_path(const std::filesystem::path& path);
bool broken_cache(const std::filesystem::path& build_dir);
std::optional<std::string> stale_cache_conflict(const std::filesystem::path& build_dir, const Toolchain& toolchain);
void clear_build_cache(const std::filesystem::path& build_dir);
std::string format_command(const std::vector<std::string>& args);
std::string env_diagnostics();
std::vector<std::pair<std::string, std::string>> clean_cmake_env(
    const std::vector<std::pair<std::string, std::string>>& extra);
void upsert_env(std::vector<std::pair<std::string, std::string>>& env, std::string key, std::string value);

struct EnvSetup {
    MsvcEnvironment environment;
    std::string error;
};

EnvSetup msvc_environment(const Toolchain& toolchain);
EnvSetup msvc_environment_from_cache(const std::map<std::string, std::string>& cache);
void append_msvc_environment_output(std::string& header, const MsvcEnvironment& environment);
std::string resolve_project_name(const std::filesystem::path& project_dir);

}  // namespace ctt
