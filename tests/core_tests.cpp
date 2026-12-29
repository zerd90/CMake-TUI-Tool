#include "cmake_ops.hpp"
#include "config.hpp"
#include "process.hpp"
#include "toolchain.hpp"
#include "types.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

int g_failures = 0;

void check(bool condition, const char* expression, int line) {
    if (!condition) {
        std::cerr << "FAIL " << line << ": " << expression << '\n';
        ++g_failures;
    }
}

#define CHECK(cond) check(static_cast<bool>(cond), #cond, __LINE__)

}  // namespace

int main() {
    CHECK(ctt::extract_version("gcc version 13.2.0") == "13.2.0");
    CHECK(ctt::extract_version("clang version 17.0.6 (something)") == "17.0.6");
    CHECK(ctt::extract_version("only 1.2 here") == std::nullopt);
    CHECK(ctt::extract_version("1.2.3.4") == "1.2.3");
    CHECK(ctt::compiler_stem("C:/Tools/Clang.EXE") == "clang");
    CHECK(ctt::compiler_stem("/usr/bin/gcc") == "gcc");

    ctt::Toolchain gcc;
    gcc.id = "gcc";
    gcc.name = "GCC";
    gcc.version = "13.2.0";
    gcc.path = "/usr/bin/gcc";
    const auto gcc_args = ctt::configure_compiler_args(gcc);
    CHECK(gcc_args.size() == 2);
    CHECK(gcc_args[0] == "-DCMAKE_C_COMPILER=/usr/bin/gcc");
    CHECK(gcc_args[1] == "-DCMAKE_CXX_COMPILER=g++");
    CHECK(!ctt::is_multi_config(gcc));

    ctt::Toolchain vs;
    vs.generator = "Visual Studio 17 2022";
    vs.arch = "x64";
    vs.toolset = "host=x86";
    vs.path = "cl.exe";
    const auto vs_args = ctt::configure_compiler_args(vs);
    CHECK(vs_args.size() == 6);
    CHECK(vs_args[0] == "-G");
    CHECK(vs_args[1] == "Visual Studio 17 2022");
    CHECK(vs_args[2] == "-A");
    CHECK(vs_args[3] == "x64");
    CHECK(vs_args[4] == "-T");
    CHECK(vs_args[5] == "host=x86");
    CHECK(ctt::is_multi_config(vs));
    CHECK(ctt::msvc_vcvars_arch(vs) == "x86_amd64");

    ctt::Toolchain win32;
    win32.arch = "Win32";
    win32.path = "C:/VS/VC/Tools/MSVC/14.44/bin/Hostx64/x86/cl.exe";
    CHECK(ctt::msvc_vcvars_arch(win32) == "amd64_x86");

    ctt::Toolchain arm64;
    arm64.arch = "ARM64";
    arm64.path = "C:/VS/VC/Tools/MSVC/14.44/bin/Hostx64/arm64/cl.exe";
    CHECK(ctt::msvc_vcvars_arch(arm64) == "amd64_arm64");

    ctt::Toolchain native;
    native.arch = "x64";
    native.path = "C:/VS/VC/Tools/MSVC/14.44/bin/Hostx64/x64/cl.exe";
    CHECK(ctt::msvc_vcvars_arch(native) == "x64");

    ctt::Toolchain cache_win32;
    cache_win32.arch = "Win32";
    cache_win32.path = "cl.exe";
    CHECK(ctt::msvc_vcvars_arch(cache_win32) == "amd64_x86");

    const auto vs_root = std::filesystem::temp_directory_path() / "ctt-vs-root";
    const auto cl_path = vs_root / "VC" / "Tools" / "MSVC" / "14.44" / "bin" / "Hostx64" / "x64" / "cl.exe";
    std::filesystem::create_directories(cl_path.parent_path());
    std::filesystem::create_directories(vs_root / "VC" / "Auxiliary" / "Build");
    {
        std::ofstream bat(vs_root / "VC" / "Auxiliary" / "Build" / "vcvarsall.bat");
        bat << "@echo off\n";
    }
    ctt::Toolchain inst = native;
    inst.generator = "Visual Studio 17 2022";
    inst.path = cl_path.string();
    const auto inst_args = ctt::configure_compiler_args(inst);
    CHECK(inst_args.size() == 5);
    CHECK(inst_args[4] == "-DCMAKE_GENERATOR_INSTANCE=" + vs_root.string());
    std::filesystem::remove_all(vs_root);

    auto ordered = ctt::prioritize_targets({"app", "install", "lib", "all"});
    CHECK(ordered.size() == 4);
    CHECK(ordered[0] == "all");
    CHECK(ordered[1] == "install");

    const auto help = ctt::parse_cmake_target_help("all: phony\n... mylib\nclean: phony\nfoo/bar: phony\n");
    CHECK(help.size() == 2);
    CHECK(help[0] == "all");
    CHECK(help[1] == "mylib");

    ctt::TerminalControl state = ctt::TerminalControl::Text;
    std::string stripped;
    const std::string raw = std::string("A") + "\x1b[31m" + "B\rC";
    ctt::strip_terminal_controls(reinterpret_cast<const std::uint8_t*>(raw.data()), raw.size(), state, stripped);
    CHECK(stripped == "ABC");

    const auto cache_path = std::filesystem::temp_directory_path() / "ctt-cache-test.txt";
    {
        std::ofstream out(cache_path);
        out << "# comment\nCMAKE_BUILD_TYPE:STRING=Debug\nCMAKE_C_COMPILER:FILEPATH=/usr/bin/clang\n";
    }
    const auto cache = ctt::parse_cmake_cache(cache_path);
    CHECK(cache.at("CMAKE_BUILD_TYPE") == "Debug");
    CHECK(cache.at("CMAKE_C_COMPILER") == "/usr/bin/clang");
    std::filesystem::remove(cache_path);

    ctt::AppConfig cfg;
    cfg.parallel_jobs = 4;
    cfg.generator = "Ninja";
    cfg.workspace_history_limit = 2;
    cfg.workspace_builds["/a"] = ctt::WorkspaceBuildConfig{"debug", "all", "", 1};
    cfg.workspace_builds["/b"] = ctt::WorkspaceBuildConfig{"release", "app", "app", 2};
    cfg.workspace_builds["/c"] = ctt::WorkspaceBuildConfig{"release", "app", "app", 3};
    cfg.normalize();
    CHECK(cfg.workspace_builds.size() == 2);
    CHECK(cfg.workspace_builds.find("/a") == cfg.workspace_builds.end());
    CHECK(cfg.workspace_builds.at("/c").build_type == "release");

    bool ok = false;
    const auto loaded = ctt::app_config_from_json(ctt::app_config_to_json(cfg), &ok);
    CHECK(ok);
    CHECK(loaded.parallel_jobs == 4);
    CHECK(loaded.generator == "Ninja");
    CHECK(loaded.workspace_history_limit == 2);
    CHECK(loaded.workspace_builds.size() == 2);
    CHECK(loaded.workspace_builds.at("/b").target == "app");

    ctt::Toolchain saved = gcc;
    saved.cxx = "/usr/bin/g++";
    const std::string json = ctt::toolchains_to_json({saved});
    CHECK(json.find("\"id\"") != std::string::npos);
    CHECK(json.find("/usr/bin/gcc") != std::string::npos);
    CHECK(json.find("/usr/bin/g++") != std::string::npos);

    if (g_failures != 0) {
        std::cerr << g_failures << " test(s) failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}
