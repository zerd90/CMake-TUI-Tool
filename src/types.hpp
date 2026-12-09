#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ctt {

struct Toolchain {
    std::string id;
    std::string name;
    std::string version;
    std::string path;
    std::optional<std::string> cxx;
    std::optional<std::string> generator;
    std::optional<std::string> arch;
    std::optional<std::string> triple;
    std::optional<std::string> toolset;
};

struct WorkspaceBuildConfig {
    std::string build_type;
    std::string target;
    std::string run_target;
    std::uint64_t last_used_unix_secs = 0;
};

struct AppConfig {
    std::size_t parallel_jobs = 1;
    std::string generator;
    std::size_t workspace_history_limit = 200;
    std::map<std::string, WorkspaceBuildConfig> workspace_builds;

    void normalize();
    void remember_workspace_build(const std::filesystem::path& workspace_dir, std::string_view build_type,
                                  std::string_view target, std::string_view run_target);
    const WorkspaceBuildConfig* workspace_build(const std::filesystem::path& workspace_dir) const;
};

struct RunTarget {
    std::string name;
    std::string path;
    std::string build_target;
};

enum class RunResult { Success, Failed, Cancelled };

enum class RunKind { Configure, Build, Run };

struct MsvcEnvironment {
    std::vector<std::pair<std::string, std::string>> vars;
    std::optional<std::string> command;
    std::string output;
};

}  // namespace ctt
