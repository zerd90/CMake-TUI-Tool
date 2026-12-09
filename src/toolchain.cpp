#include "toolchain.hpp"

#include "process.hpp"
#include "util.hpp"

#include <algorithm>
#include <nlohmann/json.hpp>
#include <unordered_set>

namespace ctt {
namespace {

enum class Vendor { Gcc, Clang, ClangCl };

struct VsInstance {
    std::filesystem::path root;
    std::optional<std::string> generator;
};

std::optional<std::string> first_version_token(std::string_view s) {
    const auto parts = split(s, ' ');
    if (parts.empty()) {
        return std::nullopt;
    }
    std::string token = parts.front();
    while (!token.empty() && token.back() == '.') {
        token.pop_back();
    }
    if (token.empty()) {
        return std::nullopt;
    }
    return token;
}

std::optional<std::string> clang_version(std::string_view text) {
    for (const std::string& line_raw : split(text, '\n')) {
        const std::string line = trim_copy(line_raw);
        std::string_view rest;
        if (const auto pos = line.find("clang version "); pos != std::string::npos) {
            rest = std::string_view(line).substr(pos + std::string("clang version ").size());
        } else if (const auto pos = line.find("Apple LLVM version "); pos != std::string::npos) {
            rest = std::string_view(line).substr(pos + std::string("Apple LLVM version ").size());
        } else {
            continue;
        }
        if (auto version = first_version_token(rest)) {
            return version;
        }
    }
    return std::nullopt;
}

std::optional<std::string> gcc_version(std::string_view text) {
    for (const std::string& line_raw : split(text, '\n')) {
        const std::string trimmed = trim_copy(line_raw);
        std::string_view line = trimmed;
        std::string_view rest;
        if (starts_with(line, "gcc version ")) {
            rest = line.substr(std::string("gcc version ").size());
        } else if (starts_with(line, "gcc-version ")) {
            rest = line.substr(std::string("gcc-version ").size());
        } else {
            continue;
        }
        if (auto version = first_version_token(rest)) {
            return version;
        }
    }
    return std::nullopt;
}

std::optional<std::string> target_triple(std::string_view text) {
    for (const std::string& line_raw : split(text, '\n')) {
        const std::string line = trim_copy(line_raw);
        if (starts_with(line, "Target: ")) {
            const std::string triple = trim_copy(std::string_view(line).substr(std::string("Target: ").size()));
            if (!triple.empty()) {
                return triple;
            }
        }
    }
    return std::nullopt;
}

std::optional<Vendor> compiler_kind(std::string_view fname) {
    std::string stem = to_lower_copy(fname);
    if (ends_with(stem, ".exe")) {
        stem.resize(stem.size() - 4);
    }
    if (stem == "clang-cl" || starts_with(stem, "clang-cl-")) {
        return Vendor::ClangCl;
    }
    if (stem == "clang" || starts_with(stem, "clang-")) {
        return Vendor::Clang;
    }
    if (stem == "gcc" || starts_with(stem, "gcc-") || ends_with(stem, "-gcc") || contains(stem, "-gcc-")) {
        return Vendor::Gcc;
    }
    return std::nullopt;
}

std::optional<std::string> version_of(const std::filesystem::path& exe) {
    CommandSpec spec;
    spec.program = exe.string();
    spec.args = {"--version"};
    const CapturedOutput out = capture_command(spec);
    if (!out.launched) {
        return std::nullopt;
    }
    return extract_version(out.stdout_text + "\n" + out.stderr_text);
}

std::optional<std::pair<std::string, std::optional<std::string>>> detect_compiler(const std::filesystem::path& exe,
                                                                                  Vendor vendor) {
    CommandSpec spec;
    spec.program = exe.string();
    spec.args = {"-v"};
    const CapturedOutput out = capture_command(spec);
    if (!out.launched) {
        return std::nullopt;
    }
    const std::string text = out.stdout_text + "\n" + out.stderr_text;
    std::optional<std::string> version;
    if (vendor == Vendor::Gcc) {
        version = gcc_version(text);
    } else {
        version = clang_version(text);
    }
    if (!version) {
        return std::nullopt;
    }
    return std::make_pair(*version, target_triple(text));
}

std::optional<std::string> sibling_exe(const std::filesystem::path& exe, std::string_view name) {
    const auto parent = exe.parent_path();
    if (parent.empty() && exe.has_parent_path() == false && name.empty()) {
        return std::nullopt;
    }
    const auto path = (exe.parent_path().empty() ? std::filesystem::path(".") : exe.parent_path()) / std::string(name);
    if (!is_file(path)) {
        return std::nullopt;
    }
    return path.string();
}

std::optional<std::string> sibling_compiler(const std::filesystem::path& exe, std::string_view from,
                                            std::string_view to) {
    const auto fname = exe.filename().string();
    if (fname.empty()) {
        return std::nullopt;
    }
    const std::string renamed = replace_first(fname, from, to);
    if (renamed == fname) {
        return std::nullopt;
    }
    const auto parent = exe.parent_path().empty() ? std::filesystem::path(".") : exe.parent_path();
    const auto path = parent / renamed;
    if (!is_file(path)) {
        return std::nullopt;
    }
    return path.string();
}

const char* arch_label(std::string_view arch) {
    if (arch == "x64") {
        return "amd64";
    }
    if (arch == "x86") {
        return "x86";
    }
    if (arch == "arm64") {
        return "arm64";
    }
    return nullptr;
}

std::string host_label(std::string_view host) {
    std::string lower = to_lower_copy(host);
    std::string_view rest = lower;
    if (starts_with(rest, "host")) {
        rest.remove_prefix(4);
    }
    if (const char* mapped = arch_label(rest)) {
        return mapped;
    }
    return std::string(rest);
}

std::string msvc_name(std::string_view host, std::string_view target) {
    const std::string h = host_label(host);
    const std::string target_lower = to_lower_copy(target);
    const char* mapped = arch_label(target_lower);
    const std::string t = mapped != nullptr ? mapped : target_lower;
    if (h == t) {
        return "MSVC " + h;
    }
    return "MSVC " + h + "_" + t;
}

std::size_t msvc_arch_order(std::string_view name) {
    static constexpr std::string_view kOrder[] = {
        "amd64", "amd64_arm64", "amd64_x86", "x86", "x86_amd64", "x86_arm64",
    };
    std::string_view arch = name;
    if (starts_with(arch, "MSVC ")) {
        arch.remove_prefix(5);
    }
    for (std::size_t i = 0; i < std::size(kOrder); ++i) {
        if (kOrder[i] == arch) {
            return i;
        }
    }
    return std::size(kOrder);
}

std::vector<std::uint64_t> version_key(std::string_view version) {
    std::vector<std::uint64_t> parts;
    for (const std::string& part : split(version, '.')) {
        try {
            parts.push_back(static_cast<std::uint64_t>(std::stoull(part)));
        } catch (...) {
            parts.push_back(0);
        }
    }
    return parts;
}

std::uint64_t year_for_major(std::uint64_t major) {
    switch (major) {
        case 15:
            return 2017;
        case 16:
            return 2019;
        case 17:
            return 2022;
        case 18:
            return 2026;
        case 19:
            return 2029;
        default:
            return 2008 + major;
    }
}

std::optional<std::uint64_t> extract_year(std::string_view s) {
    if (s.size() < 4) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i + 3 < s.size(); ++i) {
        bool digits = true;
        for (std::size_t j = 0; j < 4; ++j) {
            if (std::isdigit(static_cast<unsigned char>(s[i + j])) == 0) {
                digits = false;
                break;
            }
        }
        if (!digits) {
            continue;
        }
        try {
            const auto year = static_cast<std::uint64_t>(std::stoull(std::string(s.substr(i, 4))));
            if (year >= 2000 && year <= 2100) {
                return year;
            }
        } catch (...) {
        }
    }
    return std::nullopt;
}

std::optional<std::string> vs_generator(std::string_view version, std::string_view display_name) {
    const auto dot = version.find('.');
    const std::string major_text(version.substr(0, dot == std::string_view::npos ? version.size() : dot));
    if (major_text.empty()) {
        return std::nullopt;
    }
    std::uint64_t major = 0;
    try {
        major = static_cast<std::uint64_t>(std::stoull(major_text));
    } catch (...) {
        return std::nullopt;
    }
    const std::uint64_t year = extract_year(display_name).value_or(year_for_major(major));
    return "Visual Studio " + std::to_string(major) + " " + std::to_string(year);
}

std::optional<std::string> generator_from_root(const std::filesystem::path& root) {
    const auto parent = root.parent_path();
    if (parent.empty()) {
        return std::nullopt;
    }
    const std::string version_dir = parent.filename().string();
    if (version_dir.size() == 4 &&
        std::all_of(version_dir.begin(), version_dir.end(),
                    [](unsigned char c) { return std::isdigit(c) != 0; })) {
        std::uint64_t year = 0;
        try {
            year = static_cast<std::uint64_t>(std::stoull(version_dir));
        } catch (...) {
            return std::nullopt;
        }
        std::uint64_t major = 0;
        switch (year) {
            case 2017:
                major = 15;
                break;
            case 2019:
                major = 16;
                break;
            case 2022:
                major = 17;
                break;
            case 2026:
                major = 18;
                break;
            case 2029:
                major = 19;
                break;
            default:
                return std::nullopt;
        }
        return "Visual Studio " + std::to_string(major) + " " + std::to_string(year);
    }
    std::uint64_t major = 0;
    try {
        major = static_cast<std::uint64_t>(std::stoull(version_dir));
    } catch (...) {
        return std::nullopt;
    }
    return "Visual Studio " + std::to_string(major) + " " + std::to_string(year_for_major(major));
}

void for_each_entry(const std::filesystem::path& dir, const std::function<void(const std::filesystem::path&)>& fn) {
    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec);
    if (ec) {
        return;
    }
    for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (ec) {
            break;
        }
        fn(it->path());
    }
}

std::vector<VsInstance> discover_vs_roots() {
    std::vector<VsInstance> roots;
    const char* bases[] = {R"(C:\Program Files\Microsoft Visual Studio)",
                           R"(C:\Program Files (x86)\Microsoft Visual Studio)"};
    for (const char* base : bases) {
        for_each_entry(base, [&](const std::filesystem::path& level1) {
            if (!is_dir(level1)) {
                return;
            }
            if (is_dir(level1 / "VC" / "Tools" / "MSVC")) {
                roots.push_back(VsInstance{level1, generator_from_root(level1)});
                return;
            }
            for_each_entry(level1, [&](const std::filesystem::path& level2) {
                if (is_dir(level2 / "VC" / "Tools" / "MSVC")) {
                    roots.push_back(VsInstance{level2, generator_from_root(level2)});
                }
            });
        });
    }
    return roots;
}

std::vector<VsInstance> vs_instances() {
    const std::filesystem::path vswhere =
        std::filesystem::path(R"(C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe)");
    if (is_file(vswhere)) {
        CommandSpec spec;
        spec.program = vswhere.string();
        spec.args = {"-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-format",
                     "json"};
        const CapturedOutput out = capture_command(spec);
        if (out.launched && out.success) {
            try {
                const auto entries = nlohmann::json::parse(out.stdout_text);
                std::vector<VsInstance> instances;
                if (entries.is_array()) {
                    for (const auto& entry : entries) {
                        const std::string path = entry.value("installationPath", std::string{});
                        if (path.empty()) {
                            continue;
                        }
                        std::optional<std::string> generator;
                        const std::string version = entry.value("installationVersion", std::string{});
                        const std::string display = entry.value("displayName", std::string{});
                        if (!version.empty()) {
                            generator = vs_generator(version, display);
                        }
                        instances.push_back(VsInstance{path, generator});
                    }
                }
                if (!instances.empty()) {
                    return instances;
                }
            } catch (...) {
            }
        }
    }
    return discover_vs_roots();
}

const char* cmake_arch(std::string_view target) {
    const std::string lower = to_lower_copy(target);
    if (lower == "x64") {
        return "x64";
    }
    if (lower == "x86") {
        return "Win32";
    }
    if (lower == "arm64") {
        return "ARM64";
    }
    return nullptr;
}

std::optional<std::string> host_toolset(std::string_view host) {
    if (contains(to_lower_copy(host), "x86")) {
        return std::string("host=x86");
    }
    return std::nullopt;
}

std::vector<Toolchain> probe_mingw() {
    const char* roots[] = {R"(D:\mingw64)", R"(C:\mingw64)", R"(C:\msys64\mingw64)", R"(C:\msys64\ucrt64)",
                           R"(C:\msys64\clang64)"};
    std::vector<Toolchain> found;
    for (const char* root : roots) {
        const auto gcc = std::filesystem::path(root) / "bin" / "gcc.exe";
        if (!is_file(gcc)) {
            continue;
        }
        if (auto version = version_of(gcc)) {
            Toolchain tc;
            tc.id = "gcc";
            tc.name = "GCC";
            tc.version = *version;
            tc.cxx = sibling_exe(gcc, "g++.exe");
            tc.generator = "MinGW Makefiles";
            tc.path = gcc.string();
            found.push_back(std::move(tc));
        }
    }
    return found;
}

std::vector<Toolchain> probe_llvm() {
    std::vector<Toolchain> found;
    for (const VsInstance& vs : vs_instances()) {
        const auto bin = vs.root / "VC" / "Tools" / "Llvm" / "x64" / "bin";
        const auto clang = bin / "clang.exe";
        const auto clang_cl = bin / "clang-cl.exe";
        if (is_file(clang)) {
            if (auto version = version_of(clang)) {
                Toolchain tc;
                tc.id = "clang";
                tc.name = "Clang";
                tc.version = *version;
                tc.cxx = sibling_exe(clang, "clang++.exe");
                tc.generator = "MinGW Makefiles";
                tc.path = clang.string();
                found.push_back(std::move(tc));
            }
        }
        if (is_file(clang_cl)) {
            if (auto version = version_of(clang_cl)) {
                Toolchain tc;
                tc.id = "clang-cl";
                tc.name = "Clang (MSVC CLI)";
                tc.version = *version;
                tc.cxx = clang_cl.string();
                tc.generator = vs.generator;
                tc.arch = "x64";
                tc.toolset = "ClangCL";
                tc.path = clang_cl.string();
                found.push_back(std::move(tc));
            }
        }
    }
    return found;
}

std::vector<Toolchain> probe_msvc() {
    std::vector<Toolchain> found;
    for (const VsInstance& vs : vs_instances()) {
        const auto msvc = vs.root / "VC" / "Tools" / "MSVC";
        std::vector<std::filesystem::path> versions;
        for_each_entry(msvc, [&](const std::filesystem::path& path) {
            if (!is_dir(path)) {
                return;
            }
            const std::string name = path.filename().string();
            if (!name.empty() && std::isdigit(static_cast<unsigned char>(name.front())) != 0) {
                versions.push_back(path);
            }
        });
        std::sort(versions.begin(), versions.end(), [](const std::filesystem::path& a, const std::filesystem::path& b) {
            return version_key(a.filename().string()) < version_key(b.filename().string());
        });
        if (versions.empty()) {
            continue;
        }
        const auto& latest = versions.back();
        const std::string version = latest.filename().string();
        for_each_entry(latest / "bin", [&](const std::filesystem::path& host_path) {
            if (!is_dir(host_path)) {
                return;
            }
            const std::string host_name = host_path.filename().string();
            for_each_entry(host_path, [&](const std::filesystem::path& target_path) {
                if (!is_dir(target_path)) {
                    return;
                }
                const auto cl = target_path / "cl.exe";
                if (!is_file(cl)) {
                    return;
                }
                const std::string target_name = target_path.filename().string();
                Toolchain tc;
                tc.id = "msvc";
                tc.name = msvc_name(host_name, target_name);
                tc.version = version;
                tc.generator = vs.generator;
                if (const char* arch = cmake_arch(target_name)) {
                    tc.arch = arch;
                } else {
                    tc.arch = target_name;
                }
                tc.toolset = host_toolset(host_name);
                tc.path = cl.string();
                found.push_back(std::move(tc));
            });
        });
    }
    std::stable_sort(found.begin(), found.end(), [](const Toolchain& a, const Toolchain& b) {
        return msvc_arch_order(a.name) < msvc_arch_order(b.name);
    });
    return found;
}

std::vector<Toolchain> probe_path() {
    std::vector<Toolchain> found;
    const char* path_env = std::getenv("PATH");
    if (path_env == nullptr) {
        return found;
    }
#if defined(_WIN32)
    const char delim = ';';
#else
    const char delim = ':';
#endif
    for (const std::string& dir_text : split(path_env, delim)) {
        if (dir_text.empty()) {
            continue;
        }
        const std::string dir_lower = to_lower_copy(dir_text);
        if (contains(dir_lower, ".vscode") || contains(dir_lower, "extensions")) {
            continue;
        }
        for_each_entry(dir_text, [&](const std::filesystem::path& path) {
            if (!is_file(path)) {
                return;
            }
            const std::string fname = path.filename().string();
            const auto vendor = compiler_kind(fname);
            if (!vendor) {
                return;
            }
            const auto detected = detect_compiler(path, *vendor);
            if (!detected) {
                return;
            }
            Toolchain tc;
            tc.version = detected->first;
            tc.triple = detected->second;
            tc.path = path.string();
            switch (*vendor) {
                case Vendor::Gcc:
                    tc.id = "gcc";
                    tc.name = "GCC";
                    tc.cxx = sibling_compiler(path, "gcc", "g++");
                    break;
                case Vendor::Clang:
                    tc.id = "clang";
                    tc.name = "Clang";
                    tc.cxx = sibling_compiler(path, "clang", "clang++");
                    break;
                case Vendor::ClangCl:
                    tc.id = "clang-cl";
                    tc.name = "Clang-cl";
                    tc.cxx = path.string();
                    break;
            }
#if defined(_WIN32)
            const std::string lowered = to_lower_copy(path.string());
            const bool mingw_family = *vendor == Vendor::Gcc || *vendor == Vendor::Clang;
            const auto parent = path.parent_path();
            if (mingw_family && (contains(lowered, "mingw") || contains(lowered, "msys")) &&
                is_file(parent / "mingw32-make.exe")) {
                tc.generator = "MinGW Makefiles";
            }
#endif
            found.push_back(std::move(tc));
        });
    }
    return found;
}

void dedup_toolchains(std::vector<Toolchain>& list) {
    std::unordered_set<std::string> seen;
    std::vector<Toolchain> kept;
    kept.reserve(list.size());
    for (Toolchain& tc : list) {
        if (seen.insert(to_lower_copy(tc.path)).second) {
            kept.push_back(std::move(tc));
        }
    }
    list = std::move(kept);
}

}  // namespace

std::optional<std::string> extract_version(std::string_view text) {
    std::size_t i = 0;
    while (i < text.size()) {
        if (std::isdigit(static_cast<unsigned char>(text[i])) != 0) {
            const std::size_t start = i;
            while (i < text.size() && (std::isdigit(static_cast<unsigned char>(text[i])) != 0 || text[i] == '.')) {
                ++i;
            }
            std::string_view cand = text.substr(start, i - start);
            while (!cand.empty() && cand.back() == '.') {
                cand.remove_suffix(1);
            }
            const auto parts = split(cand, '.');
            if (parts.size() >= 3) {
                bool all_digits = true;
                for (std::size_t n = 0; n < 3; ++n) {
                    if (parts[n].empty() ||
                        !std::all_of(parts[n].begin(), parts[n].end(),
                                     [](unsigned char c) { return std::isdigit(c) != 0; })) {
                        all_digits = false;
                        break;
                    }
                }
                if (all_digits) {
                    return parts[0] + "." + parts[1] + "." + parts[2];
                }
            }
        } else {
            ++i;
        }
    }
    return std::nullopt;
}

std::optional<std::string> compiler_stem(std::string_view path) {
    const auto slash = path.find_last_of("/\\");
    std::string file = to_lower_copy(slash == std::string_view::npos ? path : path.substr(slash + 1));
    if (file.empty()) {
        return std::nullopt;
    }
    while (ends_with(file, ".exe")) {
        file.resize(file.size() - 4);
    }
    return file;
}

std::vector<Toolchain> scan_toolchains(const std::function<void(std::string)>& progress) {
    std::vector<Toolchain> found;
#if !defined(_WIN32)
    (void)probe_mingw;
    (void)probe_llvm;
    (void)probe_msvc;
#endif
#if defined(_WIN32)
    progress("Scanning toolchains: MinGW GCC...");
    {
        auto part = probe_mingw();
        found.insert(found.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
    }
    progress("Scanning toolchains: LLVM/Clang...");
    {
        auto part = probe_llvm();
        found.insert(found.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
    }
    progress("Scanning toolchains: MSVC...");
    {
        auto part = probe_msvc();
        found.insert(found.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
    }
#endif
    progress("Scanning toolchains: PATH fallback...");
    {
        auto part = probe_path();
        found.insert(found.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
    }
    dedup_toolchains(found);
    progress("Toolchain scan done: " + std::to_string(found.size()) + " found");
    return found;
}

}  // namespace ctt
