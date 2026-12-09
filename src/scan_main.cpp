#include "config.hpp"
#include "toolchain.hpp"
#include "util.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace {

struct KitCompilers {
    std::string c;
    std::string cxx;
    bool has_c = false;
    bool has_cxx = false;
};

struct Kit {
    std::string name;
    bool has_compilers = false;
    KitCompilers compilers;
};

const char* kDefaultKits = R"(C:\Users\56944\AppData\Local\CMakeTools\cmake-tools-kits.json)";

std::string kits_path_from_args(const std::vector<std::string>& args) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == "--kits") {
            return args[i + 1];
        }
    }
    return kDefaultKits;
}

const char* family_of_kit(const std::string& name) {
    if (name.find("Clang") != std::string::npos) {
        return "clang";
    }
    if (name.find("GCC") != std::string::npos) {
        return "gcc";
    }
    if (name.find("Visual Studio") != std::string::npos) {
        return "msvc";
    }
    return "other";
}

std::vector<Kit> load_kits(const std::string& path) {
    const std::string text = ctt::read_file(path);
    if (text.empty()) {
        std::cerr << "Failed to read kits file '" << path << "'\n";
        std::exit(2);
    }
    std::vector<Kit> kits;
    try {
        const auto json = nlohmann::json::parse(text);
        if (!json.is_array()) {
            std::cerr << "Failed to parse kits file '" << path << "'\n";
            std::exit(2);
        }
        for (const auto& item : json) {
            Kit kit;
            kit.name = item.value("name", std::string{});
            if (item.contains("compilers") && item["compilers"].is_object()) {
                kit.has_compilers = true;
                const auto& compilers = item["compilers"];
                if (compilers.contains("C") && compilers["C"].is_string()) {
                    kit.compilers.c = compilers["C"].get<std::string>();
                    kit.compilers.has_c = true;
                }
                if (compilers.contains("CXX") && compilers["CXX"].is_string()) {
                    kit.compilers.cxx = compilers["CXX"].get<std::string>();
                    kit.compilers.has_cxx = true;
                }
            }
            kits.push_back(std::move(kit));
        }
    } catch (const std::exception& error) {
        std::cerr << "Failed to parse kits file '" << path << "': " << error.what() << '\n';
        std::exit(2);
    }
    return kits;
}

void print_toolchain(const ctt::Toolchain& toolchain, bool wide) {
    std::string extra;
    if (toolchain.generator) {
        extra += "  gen=" + *toolchain.generator;
    }
    if (toolchain.arch) {
        extra += "  arch=" + *toolchain.arch;
    }
    if (toolchain.triple) {
        extra += "  triple=" + *toolchain.triple;
    }
    if (toolchain.toolset) {
        extra += "  toolset=" + *toolchain.toolset;
    }
    if (wide) {
        std::cout << "  [" << std::left << std::setw(8) << toolchain.id << "] " << std::setw(20) << toolchain.name
                  << " " << std::setw(12) << toolchain.version << " " << toolchain.path << '\n';
        if (toolchain.cxx) {
            std::cout << "            cxx: " << *toolchain.cxx << '\n';
        }
        return;
    }
    std::cout << "[" << std::left << std::setw(8) << toolchain.id << "] " << std::setw(16) << toolchain.name << " "
              << std::setw(12) << toolchain.version << " " << toolchain.path;
    if (toolchain.cxx) {
        std::cout << "  (cxx: " << *toolchain.cxx << ")";
    }
    std::cout << extra << '\n';
}

void scan(const std::vector<std::string>& args) {
    const bool json = std::find(args.begin(), args.end(), "--json") != args.end();
    const auto found = ctt::scan_toolchains([](std::string msg) { std::cerr << msg << '\n'; });
    if (json) {
        std::cout << ctt::toolchains_to_json(found) << '\n';
        return;
    }
    for (const ctt::Toolchain& toolchain : found) {
        print_toolchain(toolchain, false);
    }
    std::cout << "\n" << found.size() << " toolchain(s) found\n";
}

void benchmark(const std::vector<std::string>& args) {
    const std::string kits_path = kits_path_from_args(args);
    const auto kits = load_kits(kits_path);
    const auto found = ctt::scan_toolchains([](std::string msg) { std::cerr << msg << '\n'; });

    std::set<std::string> ref_paths;
    for (const Kit& kit : kits) {
        if (!kit.has_compilers) {
            continue;
        }
        if (kit.compilers.has_c) {
            ref_paths.insert(ctt::to_lower_copy(kit.compilers.c));
        }
        if (kit.compilers.has_cxx) {
            ref_paths.insert(ctt::to_lower_copy(kit.compilers.cxx));
        }
    }
    std::set<std::string> scan_paths;
    for (const ctt::Toolchain& toolchain : found) {
        scan_paths.insert(ctt::to_lower_copy(toolchain.path));
        if (toolchain.cxx) {
            scan_paths.insert(ctt::to_lower_copy(*toolchain.cxx));
        }
    }

    std::vector<std::string> matched;
    std::vector<std::string> missing;
    std::vector<std::string> extra;
    for (const std::string& path : ref_paths) {
        if (scan_paths.contains(path)) {
            matched.push_back(path);
        } else {
            missing.push_back(path);
        }
    }
    for (const std::string& path : scan_paths) {
        if (!ref_paths.contains(path)) {
            extra.push_back(path);
        }
    }

    std::set<std::string> ref_msvc;
    for (const Kit& kit : kits) {
        if (std::string(family_of_kit(kit.name)) != "msvc") {
            continue;
        }
        const auto pos = kit.name.find(" - ");
        if (pos != std::string::npos) {
            ref_msvc.insert(kit.name.substr(pos + 3));
        }
    }
    std::set<std::string> scan_msvc;
    for (const ctt::Toolchain& toolchain : found) {
        if (toolchain.id == "msvc" && toolchain.name.rfind("MSVC ", 0) == 0) {
            scan_msvc.insert(toolchain.name.substr(5));
        }
    }

    std::cout << "\n=== Toolchain scan results ===\n";
    for (const ctt::Toolchain& toolchain : found) {
        print_toolchain(toolchain, true);
    }

    const auto count_family = [&](const char* family) {
        return std::count_if(kits.begin(), kits.end(), [&](const Kit& kit) { return std::string(family_of_kit(kit.name)) == family; });
    };
    std::cout << "\n=== Benchmark vs " << kits_path << " ===\n";
    std::cout << "reference kits: " << kits.size() << " (gcc=" << count_family("gcc")
              << ", clang=" << count_family("clang") << ", msvc=" << count_family("msvc") << ")\n";
    std::cout << "\n[compiler paths] reference=" << ref_paths.size() << " scanned=" << scan_paths.size() << '\n';
    std::cout << "  matched: " << matched.size() << '\n';
    for (const std::string& path : matched) {
        std::cout << "    OK   " << path << '\n';
    }
    if (!missing.empty()) {
        std::cout << "  missing: " << missing.size() << '\n';
        for (const std::string& path : missing) {
            std::cout << "    MISS " << path << '\n';
        }
    }
    if (!extra.empty()) {
        std::cout << "  extra (not in reference): " << extra.size() << '\n';
        for (const std::string& path : extra) {
            std::cout << "    EXTRA " << path << '\n';
        }
        std::cout << "    note: clang++.exe is used as the C++ driver for the GNU-CLI clang\n";
        std::cout << "          (CMake Tools lists clang.exe for both C and CXX); MSVC cl.exe\n";
        std::cout << "          paths are implicit in the reference VS kits, so they appear extra.\n";
    }

    std::size_t ms_match = 0;
    for (const std::string& combo : ref_msvc) {
        if (scan_msvc.contains(combo)) {
            ++ms_match;
        }
    }
    std::cout << "\n[MSVC host/target combos] reference=" << ref_msvc.size() << " scanned=" << scan_msvc.size()
              << '\n';
    std::cout << "  matched combos: " << ms_match << '\n';
    if (!ref_msvc.empty()) {
        for (const std::string& combo : ref_msvc) {
            std::cout << "    " << (scan_msvc.contains(combo) ? "OK  " : "MISS") << " " << combo << '\n';
        }
    }
    if (!ref_paths.empty()) {
        std::cout << "\n=== Coverage: " << matched.size() << "/" << ref_paths.size()
                  << " unique reference compiler paths ===\n";
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    const std::string mode = args.empty() ? "scan" : args.front();
    if (mode == "benchmark" || mode == "bench") {
        benchmark(args);
    } else {
        scan(args);
    }
    return 0;
}
