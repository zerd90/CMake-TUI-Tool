#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "types.hpp"

namespace ctt {

enum class TerminalControl { Text, Escape, Csi, Osc, OscEscape };

struct CommandSpec {
    std::string program;
    std::vector<std::string> args;
    std::filesystem::path cwd;
    std::vector<std::pair<std::string, std::string>> env;
    bool replace_env = false;
    // Windows only: appended to `cmd /d /c` without extra quoting.
    std::string raw_cmdline;
};

struct CapturedOutput {
    bool launched = false;
    bool success = false;
    int code = -1;
    std::string stdout_text;
    std::string stderr_text;
    std::string error;
};

struct CommandOutcome {
    RunResult result = RunResult::Failed;
    std::string error;
};

void set_terminal_title(std::string_view title);
void strip_terminal_controls(const std::uint8_t* input, std::size_t len, TerminalControl& state,
                             std::string& output);
std::string decode_command_output(const std::uint8_t* data, std::size_t len);

CapturedOutput capture_command(const CommandSpec& spec);
CommandOutcome run_command_with_cancel(const CommandSpec& spec, const std::atomic<bool>& stop,
                                       const std::function<void(std::string)>& on_line);
CommandOutcome run_pty_command_with_cancel(const std::filesystem::path& program,
                                           const std::filesystem::path& cwd, const std::atomic<bool>& stop,
                                           const std::function<void(std::string)>& on_output);
bool is_windows_gui_program(const std::filesystem::path& path);

}  // namespace ctt
