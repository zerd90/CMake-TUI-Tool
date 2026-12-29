#include "cmake_ops.hpp"

#include "process.hpp"
#include "toolchain.hpp"
#include "util.hpp"

#include <algorithm>
#include <mutex>
#include <nlohmann/json.hpp>
#include <unordered_map>
#include <unordered_set>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
extern char** environ;
#endif

namespace ctt {
namespace {

#if defined(_WIN32)
std::string wide_to_utf8(std::wstring_view text);
std::wstring utf8_to_wide(std::string_view text);
#endif

const char* kBuiltinHelp[] = {"clean",     "help",        "depend", "edit_cache", "rebuild_cache",
                              "list_install_components", "package", "package_source"};

const char* kVsEnvVars[] = {"CMAKE_GENERATOR",
                            "CMAKE_GENERATOR_INSTANCE",
                            "CMAKE_GENERATOR_PLATFORM",
                            "CMAKE_GENERATOR_TOOLSET",
                            "VCToolsInstallDir",
                            "VCToolsVersion",
                            "VCINSTALLDIR",
                            "DevEnvDir",
                            "FrameworkDir",
                            "FrameworkVersion",
                            "FrameworkVer",
                            "WindowsSdkDir",
                            "WindowsSdkVerBinPath",
                            "WindowsSdkBinPath",
                            "WindowsLibPath",
                            "UCRTVersion",
                            "UniversalCRTSdkDir",
                            "ExtensionSdkDir",
                            "INCLUDE",
                            "LIB",
                            "LIBPATH",
                            "CL",
                            "_LINK_"};

std::string slash_normalized(std::string path) {
    for (char& c : path) {
        if (c == '\\') {
            c = '/';
        }
    }
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

std::optional<std::filesystem::path> visual_studio_root_from_compiler(std::string_view compiler) {
    if (compiler.empty()) {
        return std::nullopt;
    }
    std::filesystem::path dir = std::filesystem::path(std::string(compiler)).parent_path();
    while (!dir.empty()) {
        const auto candidate = dir / "VC" / "Auxiliary" / "Build" / "vcvarsall.bat";
        if (is_file(candidate)) {
            return dir;
        }
        const auto parent = dir.parent_path();
        if (parent == dir) {
            break;
        }
        dir = parent;
    }
    return std::nullopt;
}

std::string msvc_target_token(std::string_view arch) {
    const std::string lower = to_lower_copy(arch);
    if (lower == "win32" || lower == "x86") {
        return "x86";
    }
    if (lower == "arm64") {
        return "arm64";
    }
    if (lower == "arm") {
        return "arm";
    }
    return "x64";
}

std::string msvc_host_token(const Toolchain& toolchain) {
    const std::filesystem::path compiler(toolchain.path);
    const std::string host_dir = to_lower_copy(compiler.parent_path().parent_path().filename().string());
    if (starts_with(host_dir, "host") && host_dir.size() > 4) {
        const std::string host = host_dir.substr(4);
        if (host == "x86" || host == "x64" || host == "amd64" || host == "arm64") {
            return host == "amd64" ? "x64" : host;
        }
    }
    if (toolchain.toolset && contains(to_lower_copy(*toolchain.toolset), "host=x86")) {
        return "x86";
    }
    if (toolchain.toolset && contains(to_lower_copy(*toolchain.toolset), "host=arm64")) {
        return "arm64";
    }
    return "x64";
}

bool is_builtin_help(std::string_view name) {
    for (const char* item : kBuiltinHelp) {
        if (name == item) {
            return true;
        }
    }
    return false;
}

std::optional<std::string> extract_xml_attr(std::string_view s, std::string_view name) {
    const std::string pattern = std::string(name) + "=\"";
    const auto start = s.find(pattern);
    if (start == std::string_view::npos) {
        return std::nullopt;
    }
    const auto value_start = start + pattern.size();
    const auto end = s.find('"', value_start);
    if (end == std::string_view::npos) {
        return std::nullopt;
    }
    return std::string(s.substr(value_start, end - value_start));
}

std::vector<std::string> scan_targets_from_slnx(const std::filesystem::path& build_dir) {
    std::optional<std::filesystem::path> slnx;
    std::error_code ec;
    std::filesystem::directory_iterator it(build_dir, ec);
    if (ec) {
        return {};
    }
    for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (ec) {
            break;
        }
        if (iequals(it->path().extension().string(), ".slnx")) {
            slnx = it->path();
            break;
        }
    }
    if (!slnx) {
        return {};
    }
    const std::string content = read_file(*slnx);
    if (content.empty()) {
        return {};
    }
    std::vector<std::string> targets;
    for (const std::string& raw : split(content, '\n')) {
        const std::string line = trim_copy(raw);
        if (!starts_with(line, "<Project")) {
            continue;
        }
        const auto path = extract_xml_attr(line, "Path");
        if (!path) {
            continue;
        }
        std::string name = std::filesystem::path(*path).filename().string();
        if (ends_with(name, ".vcxproj")) {
            name.resize(name.size() - std::string(".vcxproj").size());
        }
        if (name.empty() || name == "ZERO_CHECK") {
            continue;
        }
        if (name == "ALL_BUILD") {
            name = "all";
        } else if (name == "INSTALL") {
            name = "install";
        }
        if (std::find(targets.begin(), targets.end(), name) == targets.end()) {
            targets.push_back(name);
        }
    }
    return targets;
}

std::vector<std::string> scan_targets_from_cmake_help(const std::filesystem::path& build_dir) {
    CommandSpec spec;
    spec.program = "cmake";
    spec.args = {"--build", build_dir.string(), "--target", "help"};
    const CapturedOutput out = capture_command(spec);
    if (!out.launched) {
        return {};
    }
    return parse_cmake_target_help(out.stdout_text + "\n" + out.stderr_text);
}

const nlohmann::json* pointer_get(const nlohmann::json& value, const std::vector<std::string>& path) {
    const nlohmann::json* cur = &value;
    for (const std::string& key : path) {
        if (cur->is_array()) {
            try {
                const auto index = static_cast<std::size_t>(std::stoul(key));
                if (index >= cur->size()) {
                    return nullptr;
                }
                cur = &(*cur)[index];
            } catch (...) {
                return nullptr;
            }
        } else if (cur->is_object() && cur->contains(key)) {
            cur = &(*cur)[key];
        } else {
            return nullptr;
        }
    }
    return cur;
}

std::vector<RunTarget> scan_executable_targets_from_codemodel(const std::filesystem::path& build_dir) {
    const auto reply_dir = build_dir / ".cmake" / "api" / "v1" / "reply";
    std::error_code ec;
    std::filesystem::directory_iterator it(reply_dir, ec);
    if (ec) {
        return {};
    }
    std::optional<std::filesystem::path> index_file;
    for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (ec) {
            break;
        }
        const auto name = it->path().filename().string();
        if (starts_with(name, "index-") && it->path().extension() == ".json") {
            index_file = it->path();
            break;
        }
    }
    if (!index_file) {
        return {};
    }
    nlohmann::json index;
    nlohmann::json codemodel;
    try {
        index = nlohmann::json::parse(read_file(*index_file));
        const auto* file = pointer_get(index, {"reply", "codemodel-v2", "jsonFile"});
        if (file == nullptr || !file->is_string()) {
            return {};
        }
        codemodel = nlohmann::json::parse(read_file(reply_dir / file->get<std::string>()));
    } catch (...) {
        return {};
    }

    std::vector<RunTarget> targets;
    std::unordered_set<std::string> seen;
    if (!codemodel.contains("configurations") || !codemodel["configurations"].is_array()) {
        return {};
    }
    for (const auto& configuration : codemodel["configurations"]) {
        if (!configuration.contains("targets") || !configuration["targets"].is_array()) {
            continue;
        }
        for (const auto& target_ref : configuration["targets"]) {
            if (!target_ref.contains("jsonFile") || !target_ref["jsonFile"].is_string()) {
                continue;
            }
            nlohmann::json target;
            try {
                target = nlohmann::json::parse(read_file(reply_dir / target_ref["jsonFile"].get<std::string>()));
            } catch (...) {
                continue;
            }
            if (target.value("type", std::string{}) != "EXECUTABLE") {
                continue;
            }
            const std::string name = target.value("name", std::string{});
            const auto* artifact_value = pointer_get(target, {"artifacts", "0", "path"});
            if (name.empty() || artifact_value == nullptr || !artifact_value->is_string()) {
                continue;
            }
            const std::filesystem::path artifact(artifact_value->get<std::string>());
            const std::filesystem::path build_path = artifact.is_absolute() ? artifact : build_dir / artifact;
            if (seen.insert(name).second) {
                targets.push_back(RunTarget{name, display_path(build_path), name});
            }
            const auto* prefix = pointer_get(target, {"install", "prefix", "path"});
            const auto* destinations = pointer_get(target, {"install", "destinations"});
            if (prefix == nullptr || !prefix->is_string() || destinations == nullptr || !destinations->is_array()) {
                continue;
            }
            const auto file_name = build_path.filename();
            if (file_name.empty()) {
                continue;
            }
            for (const auto& destination : *destinations) {
                if (!destination.contains("path") || !destination["path"].is_string()) {
                    continue;
                }
                const std::filesystem::path dest(destination["path"].get<std::string>());
                const std::filesystem::path install_path =
                    dest.is_absolute() ? dest / file_name
                                       : std::filesystem::path(prefix->get<std::string>()) / dest / file_name;
                const std::string install_name = name + " (install)";
                if (seen.insert(install_name).second) {
                    targets.push_back(RunTarget{install_name, display_path(install_path), "install"});
                }
            }
        }
    }
    return targets;
}

bool is_vs_env_var(std::string_view key) {
    for (const char* name : kVsEnvVars) {
        if (key == name) {
            return true;
        }
    }
    return false;
}

std::vector<std::pair<std::string, std::string>> current_environment() {
    std::vector<std::pair<std::string, std::string>> vars;
#if defined(_WIN32)
    wchar_t* block = GetEnvironmentStringsW();
    if (block == nullptr) {
        return vars;
    }
    for (wchar_t* cur = block; *cur != L'\0';) {
        const std::wstring entry = cur;
        cur += entry.size() + 1;
        if (starts_with(wide_to_utf8(entry), "=")) {
            continue;
        }
        const auto pos = entry.find(L'=');
        if (pos == std::wstring::npos || pos == 0) {
            continue;
        }
        vars.emplace_back(wide_to_utf8(entry.substr(0, pos)), wide_to_utf8(entry.substr(pos + 1)));
    }
    FreeEnvironmentStringsW(block);
#else
    if (environ == nullptr) {
        return vars;
    }
    for (char** cur = environ; *cur != nullptr; ++cur) {
        const std::string entry = *cur;
        const auto pos = entry.find('=');
        if (pos == std::string::npos || pos == 0) {
            continue;
        }
        vars.emplace_back(entry.substr(0, pos), entry.substr(pos + 1));
    }
#endif
    return vars;
}

#if defined(_WIN32)
std::string wide_to_utf8(std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    const int size =
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

bool is_msvc_toolchain(const Toolchain& toolchain) {
    const std::string compiler_path = to_lower_copy([&] {
        std::string path = toolchain.path;
        for (char& c : path) {
            if (c == '/') {
                c = '\\';
            }
        }
        return path;
    }());
    const auto stem = compiler_stem(toolchain.path).value_or("");
    return toolchain.id == "msvc" || stem == "cl" || stem == "clang-cl" || contains(compiler_path, "\\vc\\tools\\llvm\\") ||
           (stem == "clang" && toolchain.generator && starts_with(*toolchain.generator, "Visual Studio")) ||
           (toolchain.generator && starts_with(*toolchain.generator, "Visual Studio"));
}

std::optional<std::filesystem::path> vcvarsall_from_compiler(std::string_view compiler) {
    if (const auto root = visual_studio_root_from_compiler(compiler)) {
        return *root / "VC" / "Auxiliary" / "Build" / "vcvarsall.bat";
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> vcvarsall_from_vswhere() {
    std::vector<std::filesystem::path> candidates;
    if (const char* program_files = std::getenv("ProgramFiles(x86)"); program_files != nullptr) {
        candidates.push_back(std::filesystem::path(program_files) / "Microsoft Visual Studio" / "Installer" /
                             "vswhere.exe");
    }
    candidates.emplace_back("vswhere.exe");
    for (const auto& vswhere : candidates) {
        CommandSpec spec;
        spec.program = vswhere.string();
        spec.args = {"-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                     "-property", "installationPath"};
        const CapturedOutput out = capture_command(spec);
        if (!out.launched || !out.success) {
            continue;
        }
        const std::string root = trim_copy(out.stdout_text);
        const auto candidate =
            std::filesystem::path(root) / "VC" / "Auxiliary" / "Build" / "vcvarsall.bat";
        if (is_file(candidate)) {
            return candidate;
        }
    }
    return std::nullopt;
}

EnvSetup msvc_environment_uncached(const Toolchain& toolchain) {
    EnvSetup setup;
    if (!is_msvc_toolchain(toolchain)) {
        return setup;
    }
    auto vcvarsall = vcvarsall_from_compiler(toolchain.path);
    if (!vcvarsall) {
        vcvarsall = vcvarsall_from_vswhere();
    }
    if (!vcvarsall) {
        setup.error = "Could not find Visual Studio vcvarsall.bat";
        return setup;
    }
    const std::string target_arch = msvc_vcvars_arch(toolchain);
    const std::string display = "call \"" + vcvarsall->string() + "\" " + target_arch;
    CommandSpec spec;
    spec.program = "cmd.exe";
    spec.args = {"/d", "/c"};
    spec.raw_cmdline = display + " && set";
    const CapturedOutput out = capture_command(spec);
    if (!out.launched) {
        setup.error = "Failed to run vcvarsall.bat: " + out.error;
        return setup;
    }
    if (!out.success) {
        setup.error = "vcvarsall.bat failed for " + target_arch + ": " + trim_copy(out.stderr_text);
        return setup;
    }
    for (const std::string& line : split(out.stdout_text, '\n')) {
        const auto pos = line.find('=');
        if (pos == std::string::npos || pos == 0) {
            continue;
        }
        std::string key = line.substr(0, pos);
        if (!key.empty() && key.back() == '\r') {
            key.pop_back();
        }
        std::string value = line.substr(pos + 1);
        if (!value.empty() && value.back() == '\r') {
            value.pop_back();
        }
        if (!key.empty()) {
            setup.environment.vars.emplace_back(std::move(key), std::move(value));
        }
    }
    std::string banner;
    for (const std::string& line_raw : split(out.stdout_text, '\n')) {
        std::string line = line_raw;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.find('=') == std::string::npos) {
            if (!banner.empty()) {
                banner.push_back('\n');
            }
            banner += line;
        }
    }
    setup.environment.command = display;
    setup.environment.output = banner;
    return setup;
}

std::mutex g_msvc_mu;
std::unordered_map<std::string, MsvcEnvironment> g_msvc_cache;

std::string msvc_key(const Toolchain& toolchain) {
    return to_lower_copy(toolchain.path) + "|" + to_lower_copy(msvc_vcvars_arch(toolchain));
}
#endif

}  // namespace

std::map<std::string, std::string> parse_cmake_cache(const std::filesystem::path& path) {
    std::map<std::string, std::string> map;
    const std::string content = read_file(path);
    if (content.empty()) {
        return map;
    }
    for (const std::string& raw : split(content, '\n')) {
        const std::string line = trim_copy(raw);
        if (line.empty() || starts_with(line, "#")) {
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key_part = line.substr(0, eq);
        const std::string value = line.substr(eq + 1);
        const auto colon = key_part.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        map[trim_copy(key_part.substr(0, colon))] = value;
    }
    return map;
}

bool is_multi_config(const Toolchain& toolchain) {
    return toolchain.generator && starts_with(*toolchain.generator, "Visual Studio");
}

std::string msvc_vcvars_arch(const Toolchain& toolchain) {
    std::string target = "x64";
    const std::filesystem::path compiler(toolchain.path);
    const std::string path_target = to_lower_copy(compiler.parent_path().filename().string());
    if (path_target == "x86" || path_target == "x64" || path_target == "amd64" || path_target == "arm64" ||
        path_target == "arm") {
        target = msvc_target_token(path_target);
    } else if (toolchain.arch) {
        target = msvc_target_token(*toolchain.arch);
    }
    const std::string host = msvc_host_token(toolchain);
    if (host == target || (host == "x64" && target == "x64")) {
        return target == "x64" ? "x64" : target;
    }
    const std::string host_token = host == "x64" ? "amd64" : host;
    const std::string target_token = target == "x64" ? "amd64" : target;
    return host_token + "_" + target_token;
}

std::vector<std::string> configure_compiler_args(const Toolchain& toolchain) {
    std::vector<std::string> args;
    const bool vs = toolchain.generator && starts_with(*toolchain.generator, "Visual Studio");
    if (toolchain.generator) {
        args.push_back("-G");
        args.push_back(*toolchain.generator);
    }
    if (vs) {
        if (toolchain.arch) {
            args.push_back("-A");
            args.push_back(*toolchain.arch);
        }
        if (toolchain.toolset) {
            args.push_back("-T");
            args.push_back(*toolchain.toolset);
        }
        if (const auto root = visual_studio_root_from_compiler(toolchain.path)) {
            args.push_back("-DCMAKE_GENERATOR_INSTANCE=" + root->string());
        }
        return args;
    }
    args.push_back("-DCMAKE_C_COMPILER=" + toolchain.path);
    std::string cxx;
    if (toolchain.cxx) {
        cxx = *toolchain.cxx;
    } else {
        const auto stem = compiler_stem(toolchain.path).value_or("");
        if (stem == "gcc") {
            cxx = "g++";
        } else if (stem == "cl") {
            cxx = toolchain.path;
        } else {
            cxx = "clang++";
        }
    }
    args.push_back("-DCMAKE_CXX_COMPILER=" + cxx);
    return args;
}

std::vector<std::string> prioritize_targets(std::vector<std::string> targets) {
    std::optional<std::string> all;
    std::optional<std::string> install;
    std::vector<std::string> rest;
    for (std::string& target : targets) {
        if (target == "all" && !all) {
            all = std::move(target);
        } else if (target == "install" && !install) {
            install = std::move(target);
        } else {
            rest.push_back(std::move(target));
        }
    }
    std::vector<std::string> ordered;
    if (all) {
        ordered.push_back(*all);
    }
    if (install) {
        ordered.push_back(*install);
    }
    ordered.insert(ordered.end(), rest.begin(), rest.end());
    return ordered;
}

std::vector<std::string> parse_cmake_target_help(std::string_view output) {
    std::vector<std::string> targets;
    for (const std::string& raw : split(output, '\n')) {
        const std::string line = trim_copy(raw);
        std::string name;
        if (ends_with(line, ": phony")) {
            name = trim_copy(std::string_view(line).substr(0, line.size() - std::string(": phony").size()));
        } else if (starts_with(line, "... ")) {
            name = trim_copy(std::string_view(line).substr(4));
        } else {
            continue;
        }
        const std::string suffix = " (the default if no target is provided)";
        if (ends_with(name, suffix)) {
            name.resize(name.size() - suffix.size());
        }
        if (is_builtin_help(name) || contains(name, "/") || contains(name, "\\") || contains(name, ".")) {
            continue;
        }
        if (std::find(targets.begin(), targets.end(), name) == targets.end()) {
            targets.push_back(name);
        }
    }
    return targets;
}

std::vector<std::string> scan_targets_from_build(const std::filesystem::path& build_dir) {
    const auto cache = parse_cmake_cache(build_dir / "CMakeCache.txt");
    const auto gen = cache.find("CMAKE_GENERATOR");
    const std::string generator = gen == cache.end() ? std::string{} : gen->second;
    if (contains(generator, "Visual Studio")) {
        return scan_targets_from_slnx(build_dir);
    }
    return scan_targets_from_cmake_help(build_dir);
}

std::vector<RunTarget> scan_executable_targets_from_build(const std::filesystem::path& build_dir) {
    return scan_executable_targets_from_codemodel(build_dir);
}

void request_cmake_codemodel(const std::filesystem::path& build_dir) {
    const auto query = build_dir / ".cmake" / "api" / "v1" / "query";
    std::error_code ec;
    std::filesystem::create_directories(query, ec);
    if (!ec) {
        write_file(query / "codemodel-v2", "");
    }
}

std::string display_path(const std::filesystem::path& path) {
    std::string text = path.string();
    for (char& c : text) {
        if (c == '\\') {
            c = '/';
        }
    }
    return text;
}

bool broken_cache(const std::filesystem::path& build_dir) {
    const auto cache = parse_cmake_cache(build_dir / "CMakeCache.txt");
    if (cache.empty()) {
        return false;
    }
    auto not_found = [&](const char* key) {
        const auto it = cache.find(key);
        return it != cache.end() && contains(it->second, "NOTFOUND");
    };
    return not_found("CMAKE_C_COMPILER") || not_found("CMAKE_CXX_COMPILER") || not_found("CMAKE_LINKER") ||
           not_found("CMAKE_AR");
}

std::optional<std::string> stale_cache_conflict(const std::filesystem::path& build_dir, const Toolchain& toolchain) {
    const auto cache = parse_cmake_cache(build_dir / "CMakeCache.txt");
    if (cache.empty() || !toolchain.generator) {
        return std::nullopt;
    }
    const auto generator = cache.find("CMAKE_GENERATOR");
    if (generator != cache.end() && generator->second != *toolchain.generator) {
        return "generator: " + generator->second + " -> " + *toolchain.generator;
    }
    if (toolchain.arch) {
        const auto platform = cache.find("CMAKE_GENERATOR_PLATFORM");
        if (platform != cache.end() && platform->second != *toolchain.arch) {
            return "platform: " + platform->second + " -> " + *toolchain.arch;
        }
    }
    if (toolchain.toolset) {
        const auto toolset = cache.find("CMAKE_GENERATOR_TOOLSET");
        if (toolset != cache.end() && toolset->second != *toolchain.toolset) {
            return "toolset: " + toolset->second + " -> " + *toolchain.toolset;
        }
    }
    if (toolchain.generator && starts_with(*toolchain.generator, "Visual Studio")) {
        if (const auto root = visual_studio_root_from_compiler(toolchain.path)) {
            const auto instance = cache.find("CMAKE_GENERATOR_INSTANCE");
            if (instance != cache.end() && !instance->second.empty() &&
                to_lower_copy(slash_normalized(instance->second)) !=
                    to_lower_copy(slash_normalized(root->string()))) {
                return "instance: " + instance->second + " -> " + root->string();
            }
        }
    }
    return std::nullopt;
}

void clear_build_cache(const std::filesystem::path& build_dir) {
    std::error_code ec;
    std::filesystem::remove(build_dir / "CMakeCache.txt", ec);
    std::filesystem::remove_all(build_dir / "CMakeFiles", ec);
}

std::string format_command(const std::vector<std::string>& args) {
    std::string text = "cmake";
    for (const std::string& arg : args) {
        text.push_back(' ');
        if (std::any_of(arg.begin(), arg.end(), [](unsigned char c) { return std::isspace(c) != 0; })) {
            text.push_back('"');
            text += arg;
            text.push_back('"');
        } else {
            text += arg;
        }
    }
    return text;
}

std::string env_diagnostics() {
    std::string text = "cmake: ";
    const std::string cmake = which("cmake");
    text += cmake.empty() ? "NOT FOUND" : cmake;
    for (const auto& [key, value] : current_environment()) {
        if (!is_vs_env_var(key)) {
            continue;
        }
        std::string shown = value;
        if (shown.size() > 120) {
            shown = shown.substr(0, 120) + "...";
        }
        text.push_back('\n');
        text += "env " + key + "=" + shown;
    }
    return text;
}

std::vector<std::pair<std::string, std::string>> clean_cmake_env(
    const std::vector<std::pair<std::string, std::string>>& extra) {
    std::unordered_set<std::string> seen;
    std::vector<std::pair<std::string, std::string>> filtered;
    for (const auto& [key, value] : current_environment()) {
        if (!seen.insert(to_lower_copy(key)).second) {
            continue;
        }
        if (is_vs_env_var(key)) {
            continue;
        }
        bool replaced = false;
        for (const auto& [extra_key, extra_value] : extra) {
            (void)extra_value;
            if (iequals(extra_key, key)) {
                replaced = true;
                break;
            }
        }
        if (replaced) {
            continue;
        }
        filtered.emplace_back(key, value);
    }
    filtered.insert(filtered.end(), extra.begin(), extra.end());
    return filtered;
}

void upsert_env(std::vector<std::pair<std::string, std::string>>& env, std::string key, std::string value) {
    for (auto& [existing, existing_value] : env) {
        if (iequals(existing, key)) {
            existing_value = std::move(value);
            return;
        }
    }
    env.emplace_back(std::move(key), std::move(value));
}

EnvSetup msvc_environment(const Toolchain& toolchain) {
#if !defined(_WIN32)
    (void)toolchain;
    return {};
#else
    if (!is_msvc_toolchain(toolchain)) {
        return msvc_environment_uncached(toolchain);
    }
    const std::string key = msvc_key(toolchain);
    {
        std::lock_guard lock(g_msvc_mu);
        const auto it = g_msvc_cache.find(key);
        if (it != g_msvc_cache.end()) {
            EnvSetup setup;
            setup.environment = it->second;
            return setup;
        }
    }
    EnvSetup setup = msvc_environment_uncached(toolchain);
    if (setup.error.empty()) {
        std::lock_guard lock(g_msvc_mu);
        g_msvc_cache.insert_or_assign(key, setup.environment);
    }
    return setup;
#endif
}

EnvSetup msvc_environment_from_cache(const std::map<std::string, std::string>& cache) {
    Toolchain toolchain;
    if (const auto it = cache.find("CMAKE_C_COMPILER"); it != cache.end()) {
        toolchain.path = it->second;
    }
    if (const auto it = cache.find("CMAKE_GENERATOR"); it != cache.end()) {
        toolchain.generator = it->second;
    }
    if (const auto it = cache.find("CMAKE_GENERATOR_PLATFORM"); it != cache.end()) {
        toolchain.arch = it->second;
    }
    if (const auto it = cache.find("CMAKE_GENERATOR_TOOLSET"); it != cache.end() && !it->second.empty()) {
        toolchain.toolset = it->second;
    }
    if (toolchain.path.empty()) {
        if (const auto it = cache.find("CMAKE_GENERATOR_INSTANCE"); it != cache.end() && !it->second.empty()) {
            toolchain.path = (std::filesystem::path(it->second) / "VC" / "Tools" / "MSVC").string();
        }
    }
    return msvc_environment(toolchain);
}

void append_msvc_environment_output(std::string& header, const MsvcEnvironment& environment) {
    if (!environment.command) {
        return;
    }
    header += "\n$ ";
    header += *environment.command;
    if (!environment.output.empty()) {
        header.push_back('\n');
        header += environment.output;
    }
    header += "\nMSVC developer environment initialized";
}

std::string resolve_project_name(const std::filesystem::path& project_dir) {
    const auto cache = parse_cmake_cache(project_dir / "build" / "CMakeCache.txt");
    const auto it = cache.find("CMAKE_PROJECT_NAME");
    if (it != cache.end()) {
        const std::string name = trim_copy(it->second);
        if (!name.empty()) {
            return name;
        }
    }
    const std::string leaf = project_dir.filename().string();
    return leaf.empty() ? "workspace" : leaf;
}

}  // namespace ctt
