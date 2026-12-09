#include "config.hpp"

#include "util.hpp"

#include <algorithm>
#include <nlohmann/json.hpp>

namespace ctt {
namespace {

using json = nlohmann::json;

constexpr std::size_t kDefaultWorkspaceHistory = 200;

std::optional<std::string> opt_string(const json& j, const char* key) {
    if (!j.contains(key) || j[key].is_null()) {
        return std::nullopt;
    }
    if (!j[key].is_string()) {
        return std::nullopt;
    }
    return j[key].get<std::string>();
}

json toolchain_json(const Toolchain& tc) {
    json j = {{"id", tc.id}, {"name", tc.name}, {"version", tc.version}, {"path", tc.path}};
    j["cxx"] = tc.cxx ? json(*tc.cxx) : json(nullptr);
    j["generator"] = tc.generator ? json(*tc.generator) : json(nullptr);
    j["arch"] = tc.arch ? json(*tc.arch) : json(nullptr);
    j["triple"] = tc.triple ? json(*tc.triple) : json(nullptr);
    j["toolset"] = tc.toolset ? json(*tc.toolset) : json(nullptr);
    return j;
}

Toolchain toolchain_from_json(const json& j) {
    Toolchain tc;
    tc.id = j.value("id", std::string{});
    tc.name = j.value("name", std::string{});
    tc.version = j.value("version", std::string{});
    tc.path = j.value("path", std::string{});
    tc.cxx = opt_string(j, "cxx");
    tc.generator = opt_string(j, "generator");
    tc.arch = opt_string(j, "arch");
    tc.triple = opt_string(j, "triple");
    tc.toolset = opt_string(j, "toolset");
    return tc;
}

std::string workspace_key(const std::filesystem::path& workspace_dir) {
    std::string raw = workspace_dir.string();
    for (char& c : raw) {
        if (c == '\\') {
            c = '/';
        }
    }
#if defined(_WIN32)
    raw = to_lower_copy(raw);
#endif
    return raw;
}

void prune_workspace_builds(AppConfig& cfg) {
    const std::size_t limit = std::max<std::size_t>(cfg.workspace_history_limit, 1);
    while (cfg.workspace_builds.size() > limit) {
        auto oldest = cfg.workspace_builds.end();
        for (auto it = cfg.workspace_builds.begin(); it != cfg.workspace_builds.end(); ++it) {
            if (oldest == cfg.workspace_builds.end() ||
                it->second.last_used_unix_secs < oldest->second.last_used_unix_secs) {
                oldest = it;
            }
        }
        if (oldest == cfg.workspace_builds.end()) {
            break;
        }
        cfg.workspace_builds.erase(oldest);
    }
}

}  // namespace

void AppConfig::normalize() {
    if (parallel_jobs == 0) {
        parallel_jobs = host_core_count();
    }
    if (workspace_history_limit == 0) {
        workspace_history_limit = kDefaultWorkspaceHistory;
    }
    prune_workspace_builds(*this);
}

void AppConfig::remember_workspace_build(const std::filesystem::path& workspace_dir,
                                         std::string_view build_type, std::string_view target,
                                         std::string_view run_target) {
    WorkspaceBuildConfig entry;
    entry.build_type = std::string(build_type);
    entry.target = std::string(target);
    entry.run_target = std::string(run_target);
    entry.last_used_unix_secs = unix_now_secs();
    workspace_builds[workspace_key(workspace_dir)] = std::move(entry);
    prune_workspace_builds(*this);
}

const WorkspaceBuildConfig* AppConfig::workspace_build(const std::filesystem::path& workspace_dir) const {
    const auto it = workspace_builds.find(workspace_key(workspace_dir));
    if (it == workspace_builds.end()) {
        return nullptr;
    }
    return &it->second;
}

std::filesystem::path app_config_path() { return config_dir() / "config.json"; }

std::filesystem::path toolchain_config_path() { return config_dir() / "toolchain.json"; }

std::string app_config_to_json(const AppConfig& cfg) {
    json builds = json::object();
    for (const auto& [key, value] : cfg.workspace_builds) {
        builds[key] = {{"build_type", value.build_type},
                       {"target", value.target},
                       {"run_target", value.run_target},
                       {"last_used_unix_secs", value.last_used_unix_secs}};
    }
    const json j = {{"parallel_jobs", cfg.parallel_jobs},
                    {"generator", cfg.generator},
                    {"workspace_history_limit", cfg.workspace_history_limit},
                    {"workspace_builds", builds}};
    return j.dump(2);
}

AppConfig app_config_from_json(const std::string& text, bool* ok) {
    AppConfig cfg;
    cfg.parallel_jobs = host_core_count();
    cfg.workspace_history_limit = kDefaultWorkspaceHistory;
    try {
        const json j = json::parse(text);
        cfg.parallel_jobs = j.value("parallel_jobs", cfg.parallel_jobs);
        cfg.generator = j.value("generator", std::string{});
        cfg.workspace_history_limit = j.value("workspace_history_limit", kDefaultWorkspaceHistory);
        if (j.contains("workspace_builds") && j["workspace_builds"].is_object()) {
            for (auto it = j["workspace_builds"].begin(); it != j["workspace_builds"].end(); ++it) {
                const json& value = it.value();
                if (!value.is_object()) {
                    continue;
                }
                WorkspaceBuildConfig entry;
                entry.build_type = value.value("build_type", std::string{});
                entry.target = value.value("target", std::string{});
                entry.run_target = value.value("run_target", std::string{});
                entry.last_used_unix_secs = value.value("last_used_unix_secs", static_cast<std::uint64_t>(0));
                cfg.workspace_builds.emplace(it.key(), std::move(entry));
            }
        }
        if (ok != nullptr) {
            *ok = true;
        }
    } catch (...) {
        if (ok != nullptr) {
            *ok = false;
        }
        cfg = AppConfig{};
        cfg.parallel_jobs = host_core_count();
        cfg.workspace_history_limit = kDefaultWorkspaceHistory;
    }
    cfg.normalize();
    return cfg;
}

std::string toolchains_to_json(const std::vector<Toolchain>& toolchains) {
    json arr = json::array();
    for (const Toolchain& tc : toolchains) {
        arr.push_back(toolchain_json(tc));
    }
    return arr.dump(2);
}

AppConfig load_app_config() {
    const auto path = app_config_path();
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    AppConfig cfg;
    if (exists) {
        bool ok = false;
        cfg = app_config_from_json(read_file(path), &ok);
        if (!ok) {
            cfg = AppConfig{};
            cfg.parallel_jobs = host_core_count();
            cfg.normalize();
        }
    } else {
        cfg.parallel_jobs = host_core_count();
        cfg.workspace_history_limit = kDefaultWorkspaceHistory;
        cfg.normalize();
        save_app_config(cfg);
    }
    return cfg;
}

void save_app_config(const AppConfig& cfg) { write_file(app_config_path(), app_config_to_json(cfg) + "\n"); }

std::vector<Toolchain> load_toolchains() {
    const std::string text = read_file(toolchain_config_path());
    if (text.empty()) {
        return {};
    }
    try {
        const json j = json::parse(text);
        std::vector<Toolchain> out;
        if (!j.contains("toolchains") || !j["toolchains"].is_array()) {
            return {};
        }
        for (const json& item : j["toolchains"]) {
            if (item.is_object()) {
                out.push_back(toolchain_from_json(item));
            }
        }
        return out;
    } catch (...) {
        return {};
    }
}

void save_toolchains(const std::vector<Toolchain>& toolchains) {
    json j;
    j["toolchains"] = json::array();
    for (const Toolchain& tc : toolchains) {
        j["toolchains"].push_back(toolchain_json(tc));
    }
    write_file(toolchain_config_path(), j.dump(2) + "\n");
}

}  // namespace ctt
