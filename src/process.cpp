#include "process.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <string_view>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cstdlib>
extern char** environ;
#include <termios.h>
#endif

namespace ctt {
namespace {

bool utf8_valid(const std::uint8_t* data, std::size_t len) {
    std::size_t i = 0;
    while (i < len) {
        const std::uint8_t c = data[i];
        std::size_t need = 0;
        if ((c & 0x80) == 0) {
            ++i;
            continue;
        }
        if ((c & 0xE0) == 0xC0) {
            need = 1;
        } else if ((c & 0xF0) == 0xE0) {
            need = 2;
        } else if ((c & 0xF8) == 0xF0) {
            need = 3;
        } else {
            return false;
        }
        if (i + need >= len) {
            return false;
        }
        for (std::size_t n = 1; n <= need; ++n) {
            if ((data[i + n] & 0xC0) != 0x80) {
                return false;
            }
        }
        i += need + 1;
    }
    return true;
}

std::string lossy_utf8(const std::uint8_t* data, std::size_t len) {
    std::string out;
    out.reserve(len);
    std::size_t i = 0;
    while (i < len) {
        const std::uint8_t c = data[i];
        std::size_t need = 0;
        if ((c & 0x80) == 0) {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        if ((c & 0xE0) == 0xC0 && c >= 0xC2) {
            need = 1;
        } else if ((c & 0xF0) == 0xE0) {
            need = 2;
        } else if ((c & 0xF8) == 0xF0 && c <= 0xF4) {
            need = 3;
        } else {
            out.append("\xEF\xBF\xBD");
            ++i;
            continue;
        }
        if (i + need >= len) {
            out.append("\xEF\xBF\xBD");
            break;
        }
        bool ok = true;
        for (std::size_t n = 1; n <= need; ++n) {
            if ((data[i + n] & 0xC0) != 0x80) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            out.append("\xEF\xBF\xBD");
            ++i;
            continue;
        }
        out.append(reinterpret_cast<const char*>(data + i), need + 1);
        i += need + 1;
    }
    return out;
}

#if defined(_WIN32)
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

std::string wide_to_utf8(std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr,
                                         nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::wstring quote_windows_arg(const std::wstring& arg) {
    if (arg.empty()) {
        return L"\"\"";
    }
    if (arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out = L"\"";
    std::size_t i = 0;
    while (i < arg.size()) {
        std::size_t backslashes = 0;
        while (i < arg.size() && arg[i] == L'\\') {
            ++backslashes;
            ++i;
        }
        if (i == arg.size()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (arg[i] == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(arg[i]);
        }
        ++i;
    }
    out.push_back(L'"');
    return out;
}

std::wstring windows_command_line(const CommandSpec& spec) {
    std::wstring line = quote_windows_arg(utf8_to_wide(spec.program));
    for (const std::string& arg : spec.args) {
        line.push_back(L' ');
        line += quote_windows_arg(utf8_to_wide(arg));
    }
    if (!spec.raw_cmdline.empty()) {
        line.push_back(L' ');
        line += utf8_to_wide(spec.raw_cmdline);
    }
    return line;
}

std::wstring env_block(const CommandSpec& spec) {
    std::wstring block;
    for (const auto& [key, value] : spec.env) {
        block += utf8_to_wide(key);
        block.push_back(L'=');
        block += utf8_to_wide(value);
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

struct WinChild {
    HANDLE process = nullptr;
    HANDLE thread = nullptr;
    HANDLE stdout_read = nullptr;
    HANDLE stderr_read = nullptr;
    DWORD pid = 0;

    ~WinChild() {
        if (stdout_read != nullptr) {
            CloseHandle(stdout_read);
        }
        if (stderr_read != nullptr) {
            CloseHandle(stderr_read);
        }
        if (thread != nullptr) {
            CloseHandle(thread);
        }
        if (process != nullptr) {
            CloseHandle(process);
        }
    }

    WinChild(const WinChild&) = delete;
    WinChild& operator=(const WinChild&) = delete;
    WinChild(WinChild&& other) noexcept { *this = std::move(other); }
    WinChild& operator=(WinChild&& other) noexcept {
        if (this != &other) {
            this->~WinChild();
            process = other.process;
            thread = other.thread;
            stdout_read = other.stdout_read;
            stderr_read = other.stderr_read;
            pid = other.pid;
            other.process = nullptr;
            other.thread = nullptr;
            other.stdout_read = nullptr;
            other.stderr_read = nullptr;
            other.pid = 0;
        }
        return *this;
    }
    WinChild() = default;
};

bool make_pipe(HANDLE& read, HANDLE& write, bool inherit_write) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&read, &write, &sa, 0)) {
        return false;
    }
    SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
    if (!inherit_write) {
        SetHandleInformation(write, HANDLE_FLAG_INHERIT, 0);
    }
    return true;
}

std::optional<WinChild> spawn_windows(const CommandSpec& spec, std::string* error) {
    HANDLE out_read = nullptr;
    HANDLE out_write = nullptr;
    HANDLE err_read = nullptr;
    HANDLE err_write = nullptr;
    HANDLE in_read = nullptr;
    HANDLE in_write = nullptr;
    if (!make_pipe(out_read, out_write, true) || !make_pipe(err_read, err_write, true) ||
        !make_pipe(in_read, in_write, true)) {
        if (error != nullptr) {
            *error = "Failed to create pipes";
        }
        return std::nullopt;
    }
    CloseHandle(in_write);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_read;
    si.hStdOutput = out_write;
    si.hStdError = err_write;
    std::wstring cmdline = windows_command_line(spec);
    std::wstring env = spec.replace_env ? env_block(spec) : std::wstring{};
    std::wstring cwd = spec.cwd.empty() ? std::wstring{} : utf8_to_wide(spec.cwd.string());
    PROCESS_INFORMATION pi{};
    const DWORD flags = CREATE_NEW_PROCESS_GROUP | (spec.replace_env ? CREATE_UNICODE_ENVIRONMENT : 0);
    const BOOL ok = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, flags,
                                   spec.replace_env ? env.data() : nullptr, cwd.empty() ? nullptr : cwd.c_str(), &si,
                                   &pi);
    CloseHandle(out_write);
    CloseHandle(err_write);
    CloseHandle(in_read);
    if (!ok) {
        CloseHandle(out_read);
        CloseHandle(err_read);
        if (error != nullptr) {
            *error = "Failed to start process: " + std::to_string(GetLastError());
        }
        return std::nullopt;
    }
    WinChild child;
    child.process = pi.hProcess;
    child.thread = pi.hThread;
    child.stdout_read = out_read;
    child.stderr_read = err_read;
    child.pid = pi.dwProcessId;
    return child;
}

void terminate_windows_tree(DWORD pid, HANDLE process) {
    const std::string command = "taskkill /PID " + std::to_string(pid) + " /T /F";
    std::wstring wide = utf8_to_wide(command);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, wide.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        if (WaitForSingleObject(process, 50) == WAIT_OBJECT_0) {
            return;
        }
    }
    TerminateProcess(process, 1);
}

std::string read_handle_all(HANDLE handle) {
    std::string out;
    std::uint8_t buf[4096];
    DWORD n = 0;
    while (ReadFile(handle, buf, sizeof(buf), &n, nullptr) && n > 0) {
        out.append(reinterpret_cast<const char*>(buf), n);
    }
    return out;
}

void read_handle_lines(HANDLE handle, const std::function<void(std::string)>& on_line) {
    std::uint8_t buf[4096];
    std::vector<std::uint8_t> line;
    bool skip_lf = false;
    DWORD n = 0;
    while (ReadFile(handle, buf, sizeof(buf), &n, nullptr) && n > 0) {
        for (DWORD i = 0; i < n; ++i) {
            const std::uint8_t byte = buf[i];
            if (byte == '\r') {
                on_line(decode_command_output(line.data(), line.size()));
                line.clear();
                skip_lf = true;
            } else if (byte == '\n' && skip_lf) {
                skip_lf = false;
            } else if (byte == '\n') {
                on_line(decode_command_output(line.data(), line.size()));
                line.clear();
            } else {
                skip_lf = false;
                line.push_back(byte);
            }
        }
    }
    if (!line.empty()) {
        on_line(decode_command_output(line.data(), line.size()));
    }
}
#else
struct UnixChild {
    pid_t pid = -1;
    int stdout_fd = -1;
    int stderr_fd = -1;

    ~UnixChild() {
        if (stdout_fd >= 0) {
            ::close(stdout_fd);
        }
        if (stderr_fd >= 0) {
            ::close(stderr_fd);
        }
    }
    UnixChild() = default;
    UnixChild(const UnixChild&) = delete;
    UnixChild& operator=(const UnixChild&) = delete;
    UnixChild(UnixChild&& other) noexcept { *this = std::move(other); }
    UnixChild& operator=(UnixChild&& other) noexcept {
        if (this != &other) {
            this->~UnixChild();
            pid = other.pid;
            stdout_fd = other.stdout_fd;
            stderr_fd = other.stderr_fd;
            other.pid = -1;
            other.stdout_fd = -1;
            other.stderr_fd = -1;
        }
        return *this;
    }
};

int set_cloexec(int fd) {
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags < 0) {
        return -1;
    }
    return ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

std::optional<UnixChild> spawn_unix(const CommandSpec& spec, std::string* error) {
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
        if (error != nullptr) {
            *error = std::string("Failed to create pipes: ") + std::strerror(errno);
        }
        return std::nullopt;
    }
    const int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull < 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        if (error != nullptr) {
            *error = "Failed to open /dev/null";
        }
        return std::nullopt;
    }

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attr);
    posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, err_pipe[1], STDERR_FILENO);
    posix_spawn_file_actions_adddup2(&actions, devnull, STDIN_FILENO);
    posix_spawn_file_actions_addclose(&actions, out_pipe[0]);
    posix_spawn_file_actions_addclose(&actions, out_pipe[1]);
    posix_spawn_file_actions_addclose(&actions, err_pipe[0]);
    posix_spawn_file_actions_addclose(&actions, err_pipe[1]);
    posix_spawn_file_actions_addclose(&actions, devnull);
    if (!spec.cwd.empty()) {
#if defined(__APPLE__) && defined(__MAC_26_0) && __MAC_OS_X_VERSION_MIN_REQUIRED >= __MAC_26_0
        posix_spawn_file_actions_addchdir(&actions, spec.cwd.c_str());
#else
        // glibc before 2.41, musl and older macOS only provide the _np spelling.
        posix_spawn_file_actions_addchdir_np(&actions, spec.cwd.c_str());
#endif
    }
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);

    std::vector<std::string> storage;
    storage.push_back(spec.program);
    storage.insert(storage.end(), spec.args.begin(), spec.args.end());
    if (!spec.raw_cmdline.empty()) {
        storage.push_back(spec.raw_cmdline);
    }
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (std::string& item : storage) {
        argv.push_back(item.data());
    }
    argv.push_back(nullptr);

    std::vector<std::string> env_storage;
    std::vector<char*> envp;
    if (spec.replace_env) {
        env_storage.reserve(spec.env.size());
        for (const auto& [key, value] : spec.env) {
            env_storage.push_back(key + "=" + value);
        }
        envp.reserve(env_storage.size() + 1);
        for (std::string& item : env_storage) {
            envp.push_back(item.data());
        }
        envp.push_back(nullptr);
    }

    pid_t pid = -1;
    const int rc = ::posix_spawnp(&pid, spec.program.c_str(), &actions, &attr, argv.data(),
                                  spec.replace_env ? envp.data() : environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    ::close(devnull);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    if (rc != 0) {
        ::close(out_pipe[0]);
        ::close(err_pipe[0]);
        if (error != nullptr) {
            *error = std::string("Failed to start process: ") + std::strerror(rc);
        }
        return std::nullopt;
    }
    set_cloexec(out_pipe[0]);
    set_cloexec(err_pipe[0]);
    UnixChild child;
    child.pid = pid;
    child.stdout_fd = out_pipe[0];
    child.stderr_fd = err_pipe[0];
    return child;
}

void terminate_unix_tree(pid_t pid) {
    ::kill(-pid, SIGTERM);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        int status = 0;
        const pid_t got = ::waitpid(pid, &status, WNOHANG);
        if (got == pid || (got < 0 && errno != EINTR)) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ::kill(-pid, SIGKILL);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
}

std::string read_fd_all(int fd) {
    std::string out;
    std::uint8_t buf[4096];
    while (true) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        out.append(reinterpret_cast<const char*>(buf), static_cast<std::size_t>(n));
    }
    return out;
}

void read_fd_lines(int fd, const std::function<void(std::string)>& on_line) {
    std::uint8_t buf[4096];
    std::vector<std::uint8_t> line;
    bool skip_lf = false;
    while (true) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (ssize_t i = 0; i < n; ++i) {
            const std::uint8_t byte = buf[i];
            if (byte == '\r') {
                on_line(decode_command_output(line.data(), line.size()));
                line.clear();
                skip_lf = true;
            } else if (byte == '\n' && skip_lf) {
                skip_lf = false;
            } else if (byte == '\n') {
                on_line(decode_command_output(line.data(), line.size()));
                line.clear();
            } else {
                skip_lf = false;
                line.push_back(byte);
            }
        }
    }
    if (!line.empty()) {
        on_line(decode_command_output(line.data(), line.size()));
    }
}

bool exited_ok(int status) { return WIFEXITED(status) && WEXITSTATUS(status) == 0; }
#endif

}  // namespace

namespace {

std::mutex& title_mu() {
    static std::mutex mu;
    return mu;
}

std::string sanitize_terminal_title(std::string_view title) {
    std::string out;
    out.reserve(title.size());
    for (unsigned char ch : title) {
        if (ch == 0x07 || ch == 0x1b || ch == '\n' || ch == '\r') {
            continue;
        }
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

}  // namespace

void set_terminal_title(std::string_view title) {
    const std::string safe = sanitize_terminal_title(title);
    const std::string seq = "\x1b]0;" + safe + "\x07";
    std::lock_guard<std::mutex> lock(title_mu());
    std::fwrite(seq.data(), 1, seq.size(), stdout);
    std::fflush(stdout);
}

void strip_terminal_controls(const std::uint8_t* input, std::size_t len, TerminalControl& state, std::string& output) {
    for (std::size_t i = 0; i < len; ++i) {
        const std::uint8_t byte = input[i];
        switch (state) {
            case TerminalControl::Text:
                if (byte == 0x1b) {
                    state = TerminalControl::Escape;
                } else if (byte != '\r') {
                    output.push_back(static_cast<char>(byte));
                }
                break;
            case TerminalControl::Escape:
                if (byte == '[') {
                    state = TerminalControl::Csi;
                } else if (byte == ']') {
                    state = TerminalControl::Osc;
                } else if (byte != 0x1b) {
                    state = TerminalControl::Text;
                }
                break;
            case TerminalControl::Csi:
                if (byte >= 0x40 && byte <= 0x7e) {
                    state = TerminalControl::Text;
                }
                break;
            case TerminalControl::Osc:
                if (byte == 0x07) {
                    state = TerminalControl::Text;
                } else if (byte == 0x1b) {
                    state = TerminalControl::OscEscape;
                }
                break;
            case TerminalControl::OscEscape:
                if (byte == '\\') {
                    state = TerminalControl::Text;
                } else if (byte == 0x1b) {
                    state = TerminalControl::OscEscape;
                } else {
                    state = TerminalControl::Osc;
                }
                break;
        }
    }
}

std::string decode_command_output(const std::uint8_t* data, std::size_t len) {
    if (data == nullptr || len == 0) {
        return {};
    }
    if (utf8_valid(data, len)) {
        return std::string(reinterpret_cast<const char*>(data), len);
    }
#if defined(_WIN32)
    const int wide_size = MultiByteToWideChar(936, 0, reinterpret_cast<const char*>(data), static_cast<int>(len),
                                               nullptr, 0);
    if (wide_size > 0) {
        std::wstring wide(static_cast<std::size_t>(wide_size), L'\0');
        MultiByteToWideChar(936, 0, reinterpret_cast<const char*>(data), static_cast<int>(len), wide.data(), wide_size);
        return wide_to_utf8(wide);
    }
#endif
    return lossy_utf8(data, len);
}

CapturedOutput capture_command(const CommandSpec& spec) {
    CapturedOutput captured;
#if defined(_WIN32)
    auto child = spawn_windows(spec, &captured.error);
    if (!child) {
        return captured;
    }
    captured.launched = true;
    std::string stdout_bytes;
    std::string stderr_bytes;
    std::thread out_thread([&] { stdout_bytes = read_handle_all(child->stdout_read); });
    std::thread err_thread([&] { stderr_bytes = read_handle_all(child->stderr_read); });
    WaitForSingleObject(child->process, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(child->process, &code);
    out_thread.join();
    err_thread.join();
    captured.code = static_cast<int>(code);
    captured.success = code == 0;
    captured.stdout_text =
        decode_command_output(reinterpret_cast<const std::uint8_t*>(stdout_bytes.data()), stdout_bytes.size());
    captured.stderr_text =
        decode_command_output(reinterpret_cast<const std::uint8_t*>(stderr_bytes.data()), stderr_bytes.size());
#else
    auto child = spawn_unix(spec, &captured.error);
    if (!child) {
        return captured;
    }
    captured.launched = true;
    std::string stdout_bytes;
    std::string stderr_bytes;
    const int out_fd = child->stdout_fd;
    const int err_fd = child->stderr_fd;
    child->stdout_fd = -1;
    child->stderr_fd = -1;
    std::thread out_thread([&] { stdout_bytes = read_fd_all(out_fd); });
    std::thread err_thread([&] { stderr_bytes = read_fd_all(err_fd); });
    int status = 0;
    while (::waitpid(child->pid, &status, 0) < 0 && errno == EINTR) {
    }
    out_thread.join();
    err_thread.join();
    ::close(out_fd);
    ::close(err_fd);
    captured.success = exited_ok(status);
    captured.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    captured.stdout_text = lossy_utf8(reinterpret_cast<const std::uint8_t*>(stdout_bytes.data()), stdout_bytes.size());
    captured.stderr_text = lossy_utf8(reinterpret_cast<const std::uint8_t*>(stderr_bytes.data()), stderr_bytes.size());
#endif
    return captured;
}

CommandOutcome run_command_with_cancel(const CommandSpec& spec, const std::atomic<bool>& stop,
                                       const std::function<void(std::string)>& on_line) {
    CommandOutcome outcome;
#if defined(_WIN32)
    auto child = spawn_windows(spec, &outcome.error);
    if (!child) {
        outcome.result = RunResult::Failed;
        return outcome;
    }
    std::thread out_thread([&] { read_handle_lines(child->stdout_read, on_line); });
    std::thread err_thread([&] { read_handle_lines(child->stderr_read, on_line); });
    bool cancelled = false;
    DWORD code = 1;
    while (true) {
        if (stop.load(std::memory_order_seq_cst)) {
            cancelled = true;
            terminate_windows_tree(child->pid, child->process);
            break;
        }
        const DWORD wait = WaitForSingleObject(child->process, 50);
        if (wait == WAIT_OBJECT_0) {
            GetExitCodeProcess(child->process, &code);
            break;
        }
    }
    if (cancelled) {
        GetExitCodeProcess(child->process, &code);
    }
    out_thread.join();
    err_thread.join();
    if (cancelled) {
        outcome.result = RunResult::Cancelled;
    } else if (code == 0) {
        outcome.result = RunResult::Success;
    } else {
        outcome.result = RunResult::Failed;
    }
#else
    auto child = spawn_unix(spec, &outcome.error);
    if (!child) {
        outcome.result = RunResult::Failed;
        return outcome;
    }
    const int out_fd = child->stdout_fd;
    const int err_fd = child->stderr_fd;
    child->stdout_fd = -1;
    child->stderr_fd = -1;
    std::thread out_thread([&] { read_fd_lines(out_fd, on_line); });
    std::thread err_thread([&] { read_fd_lines(err_fd, on_line); });
    bool cancelled = false;
    int status = 0;
    bool have_status = false;
    while (true) {
        if (stop.load(std::memory_order_seq_cst)) {
            cancelled = true;
            terminate_unix_tree(child->pid);
            have_status = true;
            break;
        }
        const pid_t got = ::waitpid(child->pid, &status, WNOHANG);
        if (got == child->pid) {
            have_status = true;
            break;
        }
        if (got < 0 && errno != EINTR) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!cancelled && !have_status) {
        while (::waitpid(child->pid, &status, 0) < 0 && errno == EINTR) {
        }
        have_status = true;
    }
    out_thread.join();
    err_thread.join();
    ::close(out_fd);
    ::close(err_fd);
    if (cancelled) {
        outcome.result = RunResult::Cancelled;
    } else if (have_status && exited_ok(status)) {
        outcome.result = RunResult::Success;
    } else {
        outcome.result = RunResult::Failed;
    }
#endif
    return outcome;
}

CommandOutcome run_pty_command_with_cancel(const std::filesystem::path& program, const std::filesystem::path& cwd,
                                           const std::atomic<bool>& stop,
                                           const std::function<void(std::string)>& on_output) {
    CommandOutcome outcome;
#if defined(_WIN32)
    HANDLE in_read = nullptr;
    HANDLE in_write = nullptr;
    HANDLE out_read = nullptr;
    HANDLE out_write = nullptr;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    if (!CreatePipe(&in_read, &in_write, &sa, 0) || !CreatePipe(&out_read, &out_write, &sa, 0)) {
        outcome.error = "Failed to create ConPTY pipes";
        return outcome;
    }
    HPCON console = nullptr;
    const COORD size{120, 30};
    if (FAILED(CreatePseudoConsole(size, in_read, out_write, 0, &console))) {
        CloseHandle(in_read);
        CloseHandle(in_write);
        CloseHandle(out_read);
        CloseHandle(out_write);
        outcome.error = "Failed to create pseudo console";
        return outcome;
    }
    CloseHandle(in_read);
    CloseHandle(out_write);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    si.lpAttributeList = static_cast<PPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, attr_size));
    if (si.lpAttributeList == nullptr || !InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, console, sizeof(console),
                                   nullptr, nullptr)) {
        if (si.lpAttributeList != nullptr) {
            HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
        }
        ClosePseudoConsole(console);
        CloseHandle(in_write);
        CloseHandle(out_read);
        outcome.error = "Failed to initialize process attributes";
        return outcome;
    }

    std::wstring cmdline = quote_windows_arg(utf8_to_wide(program.string()));
    std::wstring cwd_wide = cwd.empty() ? std::wstring{} : utf8_to_wide(cwd.string());
    PROCESS_INFORMATION pi{};
    const BOOL created =
        CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE,
                       EXTENDED_STARTUPINFO_PRESENT | CREATE_NEW_PROCESS_GROUP, nullptr,
                       cwd_wide.empty() ? nullptr : cwd_wide.c_str(), &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
    if (!created) {
        ClosePseudoConsole(console);
        CloseHandle(in_write);
        CloseHandle(out_read);
        outcome.error = "Failed to start program: " + std::to_string(GetLastError());
        return outcome;
    }

    std::thread reader([&] {
        std::uint8_t buf[4096];
        TerminalControl state = TerminalControl::Text;
        DWORD n = 0;
        while (ReadFile(out_read, buf, sizeof(buf), &n, nullptr) && n > 0) {
            std::string text;
            strip_terminal_controls(buf, n, state, text);
            if (!text.empty()) {
                on_output(decode_command_output(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
            }
        }
    });

    bool cancelled = false;
    DWORD code = 1;
    while (true) {
        if (stop.load(std::memory_order_seq_cst)) {
            cancelled = true;
            terminate_windows_tree(pi.dwProcessId, pi.hProcess);
            break;
        }
        if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) {
            GetExitCodeProcess(pi.hProcess, &code);
            break;
        }
    }
    CloseHandle(in_write);
    ClosePseudoConsole(console);
    CloseHandle(out_read);
    reader.join();
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (cancelled) {
        outcome.result = RunResult::Cancelled;
    } else if (code == 0) {
        outcome.result = RunResult::Success;
    } else {
        outcome.result = RunResult::Failed;
    }
#else
    const int master = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || ::grantpt(master) != 0 || ::unlockpt(master) != 0) {
        if (master >= 0) {
            ::close(master);
        }
        outcome.error = std::string("Failed to open pty: ") + std::strerror(errno);
        return outcome;
    }
    const char* slave_name = ::ptsname(master);
    if (slave_name == nullptr) {
        ::close(master);
        outcome.error = "Failed to resolve pty slave";
        return outcome;
    }
    winsize size{};
    size.ws_row = 30;
    size.ws_col = 120;
    ::ioctl(master, TIOCSWINSZ, &size);

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(master);
        outcome.error = std::string("Failed to fork: ") + std::strerror(errno);
        return outcome;
    }
    if (pid == 0) {
        ::setsid();
        const int slave = ::open(slave_name, O_RDWR);
        if (slave >= 0) {
            ::ioctl(slave, TIOCSCTTY, 0);
            ::dup2(slave, STDIN_FILENO);
            ::dup2(slave, STDOUT_FILENO);
            ::dup2(slave, STDERR_FILENO);
            if (slave > STDERR_FILENO) {
                ::close(slave);
            }
        }
        ::close(master);
        ::setpgid(0, 0);
        if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) {
            _exit(127);
        }
        const std::string program_text = program.string();
        char* argv[] = {const_cast<char*>(program_text.c_str()), nullptr};
        ::execvp(program_text.c_str(), argv);
        _exit(127);
    }
    ::setpgid(pid, pid);

    std::thread reader([&] {
        std::uint8_t buf[4096];
        TerminalControl state = TerminalControl::Text;
        while (true) {
            const ssize_t n = ::read(master, buf, sizeof(buf));
            if (n == 0) {
                break;
            }
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            std::string text;
            strip_terminal_controls(buf, static_cast<std::size_t>(n), state, text);
            if (!text.empty()) {
                on_output(decode_command_output(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
            }
        }
    });

    bool cancelled = false;
    int status = 0;
    bool have_status = false;
    while (true) {
        if (stop.load(std::memory_order_seq_cst)) {
            cancelled = true;
            terminate_unix_tree(pid);
            have_status = true;
            break;
        }
        const pid_t got = ::waitpid(pid, &status, WNOHANG);
        if (got == pid) {
            have_status = true;
            break;
        }
        if (got < 0 && errno != EINTR) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ::close(master);
    reader.join();
    if (cancelled) {
        outcome.result = RunResult::Cancelled;
    } else if (have_status && exited_ok(status)) {
        outcome.result = RunResult::Success;
    } else {
        outcome.result = RunResult::Failed;
    }
#endif
    return outcome;
}

bool is_windows_gui_program(const std::filesystem::path& path) {
#if !defined(_WIN32)
    (void)path;
    return false;
#else
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::vector<unsigned char> bytes(4096);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    bytes.resize(static_cast<std::size_t>(in.gcount()));
    auto ensure = [&](std::size_t n) {
        if (bytes.size() >= n) {
            return true;
        }
        const auto old = bytes.size();
        bytes.resize(n);
        in.clear();
        in.seekg(static_cast<std::streamoff>(old));
        in.read(reinterpret_cast<char*>(bytes.data() + old), static_cast<std::streamsize>(n - old));
        bytes.resize(old + static_cast<std::size_t>(in.gcount()));
        return bytes.size() >= n;
    };
    if (bytes.size() < 0x40 || bytes[0] != 'M' || bytes[1] != 'Z') {
        return false;
    }
    const auto pe_offset = static_cast<std::size_t>(bytes[0x3c] | (bytes[0x3d] << 8) | (bytes[0x3e] << 16) |
                                                    (bytes[0x3f] << 24));
    if (!ensure(pe_offset + 26)) {
        return false;
    }
    if (!(bytes[pe_offset] == 'P' && bytes[pe_offset + 1] == 'E' && bytes[pe_offset + 2] == 0 &&
          bytes[pe_offset + 3] == 0)) {
        return false;
    }
    const std::size_t optional = pe_offset + 24;
    const unsigned magic = bytes[optional] | (bytes[optional + 1] << 8);
    if (magic != 0x10b && magic != 0x20b) {
        return false;
    }
    const std::size_t subsystem = optional + 68;
    if (!ensure(subsystem + 2)) {
        return false;
    }
    const unsigned value = bytes[subsystem] | (bytes[subsystem + 1] << 8);
    return value == 2;
#endif
}

}  // namespace ctt
