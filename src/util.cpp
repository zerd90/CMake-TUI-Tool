#include "util.hpp"

#include <chrono>
#include <fstream>
#include <sstream>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace ctt {

std::size_t host_core_count() {
    const unsigned n = std::thread::hardware_concurrency();
    return n == 0 ? 1 : static_cast<std::size_t>(n);
}

std::uint64_t unix_now_secs() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(now).count());
}

int terminal_rows() {
#if defined(_WIN32)
    CONSOLE_SCREEN_BUFFER_INFO info{};
    const HANDLE handle = GetStdHandle(STD_OUTPUT_HANDLE);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return 0;
    }
    if (GetConsoleScreenBufferInfo(handle, &info) == 0) {
        return 0;
    }
    const int rows = static_cast<int>(info.srWindow.Bottom - info.srWindow.Top + 1);
    return rows > 0 ? rows : 0;
#else
    winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0) {
        return 0;
    }
    return ws.ws_row > 0 ? static_cast<int>(ws.ws_row) : 0;
#endif
}

std::string which(std::string_view name) {
    const char* path_env = std::getenv("PATH");
    if (path_env == nullptr) {
        return {};
    }
#if defined(_WIN32)
    const char delim = ';';
#else
    const char delim = ':';
#endif
    for (const std::string& dir : split(path_env, delim)) {
        if (dir.empty()) {
            continue;
        }
        const std::filesystem::path bare = std::filesystem::path(dir) / std::string(name);
        if (is_file(bare)) {
            return bare.string();
        }
        const std::filesystem::path with_exe = std::filesystem::path(dir) / (std::string(name) + ".exe");
        if (is_file(with_exe)) {
            return with_exe.string();
        }
    }
    return {};
}

std::filesystem::path config_dir() {
#if defined(_WIN32)
    if (const char* appdata = std::getenv("APPDATA"); appdata != nullptr && appdata[0] != '\0') {
        return std::filesystem::path(appdata) / "cmake-tui-tool";
    }
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        return std::filesystem::path(home) / "Library" / "Application Support" / "cmake-tui-tool";
    }
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && xdg[0] != '\0') {
        return std::filesystem::path(xdg) / "cmake-tui-tool";
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        return std::filesystem::path(home) / ".config" / "cmake-tui-tool";
    }
#endif
    std::error_code ec;
    const auto exe = std::filesystem::current_path(ec);
    const auto parent = exe.empty() ? std::filesystem::path(".") : exe;
    return parent / "config";
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool write_file(const std::filesystem::path& path, std::string_view contents) {
    if (const auto parent = path.parent_path(); !parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    return static_cast<bool>(out);
}

}  // namespace ctt
