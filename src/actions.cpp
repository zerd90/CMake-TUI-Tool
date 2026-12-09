#include "app.hpp"

#include "cmake_ops.hpp"
#include "config.hpp"
#include "process.hpp"
#include "util.hpp"

#include <chrono>
#include <iomanip>
#include <mutex>
#include <sstream>

namespace ctt {
namespace {

constexpr std::size_t kOutputBatchBytes = 32 * 1024;

std::string seconds_text(std::chrono::steady_clock::time_point started) {
    const float secs = std::chrono::duration<float>(std::chrono::steady_clock::now() - started).count();
    std::ostringstream out;
    out << std::fixed << std::setprecision(2) << secs;
    return out.str();
}

std::string kind_name(RunKind kind) {
    switch (kind) {
        case RunKind::Configure:
            return "configure";
        case RunKind::Build:
            return "build";
        case RunKind::Run:
            return "run";
    }
    return "task";
}

class OutputSink {
public:
    explicit OutputSink(App* app) : app_(app), last_(std::chrono::steady_clock::now()) {}

    void push_line(std::string line) {
        line.push_back('\n');
        push_text(std::move(line));
    }

    void push_text(std::string text) {
        std::string batch;
        {
            std::lock_guard lock(mu_);
            buffer_ += text;
            const auto now = std::chrono::steady_clock::now();
            if (buffer_.size() < kOutputBatchBytes && now - last_ < std::chrono::milliseconds(100)) {
                return;
            }
            last_ = now;
            batch.swap(buffer_);
        }
        send(std::move(batch));
    }

    void flush() {
        std::string batch;
        {
            std::lock_guard lock(mu_);
            if (buffer_.empty()) {
                return;
            }
            last_ = std::chrono::steady_clock::now();
            batch.swap(buffer_);
        }
        send(std::move(batch));
    }

private:
    void send(std::string text) {
        app_->post([app = app_, text = std::move(text)] { app->append_output_text(text); });
    }

    App* app_;
    std::mutex mu_;
    std::string buffer_;
    std::chrono::steady_clock::time_point last_;
};

RunResult run_cmake(App* app, CommandSpec spec, const std::string& header,
                    const std::shared_ptr<std::atomic<bool>>& stop) {
    if (!header.empty()) {
        app->post([app, header] { app->append_output_line(header); });
    }
    OutputSink sink(app);
    const CommandOutcome outcome =
        run_command_with_cancel(spec, *stop, [&](std::string line) { sink.push_line(std::move(line)); });
    sink.flush();
    if (!outcome.error.empty()) {
        app->post([app, message = "Failed to start cmake: " + outcome.error] { app->set_status(message); });
        return RunResult::Failed;
    }
    return outcome.result;
}

RunResult run_program(App* app, const std::filesystem::path& program, const std::filesystem::path& cwd,
                      const std::string& header, const std::shared_ptr<std::atomic<bool>>& stop) {
    if (!header.empty()) {
        app->post([app, header] { app->append_output_line(header); });
    }
#if defined(__APPLE__)
    if (!is_file(program)) {
        const auto bundle = std::filesystem::path(program.string() + ".app");
        if (is_dir(bundle)) {
            CommandSpec spec;
            spec.program = "open";
            spec.args = {bundle.string()};
            spec.cwd = cwd;
            OutputSink sink(app);
            const CommandOutcome outcome =
                run_command_with_cancel(spec, *stop, [&](std::string line) { sink.push_line(std::move(line)); });
            sink.flush();
            if (!outcome.error.empty()) {
                app->post([app, message = "Failed to open app bundle: " + outcome.error] { app->set_status(message); });
                return RunResult::Failed;
            }
            return outcome.result;
        }
    }
#endif
    if (is_windows_gui_program(program)) {
        CommandSpec spec;
        spec.program = program.string();
        spec.cwd = cwd;
        OutputSink sink(app);
        const CommandOutcome outcome =
            run_command_with_cancel(spec, *stop, [&](std::string line) { sink.push_line(std::move(line)); });
        sink.flush();
        if (!outcome.error.empty()) {
            app->post([app, message = "Failed to start program: " + outcome.error] { app->set_status(message); });
            return RunResult::Failed;
        }
        return outcome.result;
    }
    OutputSink sink(app);
    const CommandOutcome outcome = run_pty_command_with_cancel(
        program, cwd, *stop, [&](std::string text) { sink.push_text(std::move(text)); });
    sink.flush();
    if (!outcome.error.empty()) {
        app->post([app, message = "Failed to start program: " + outcome.error] { app->set_status(message); });
        return RunResult::Failed;
    }
    return outcome.result;
}

CommandSpec cmake_spec(std::vector<std::string> args, std::vector<std::pair<std::string, std::string>> env) {
    CommandSpec spec;
    spec.program = "cmake";
    spec.args = std::move(args);
    spec.env = std::move(env);
    spec.replace_env = true;
    return spec;
}

std::string vs_build_target(bool is_vs, const std::string& target) {
    if (!is_vs) {
        return target;
    }
    if (target == "all") {
        return "ALL_BUILD";
    }
    if (target == "install") {
        return "INSTALL";
    }
    return target;
}

void start_configure_flow(App* app, bool delete_build_dir_first) {
    std::error_code path_ec;
    const auto project_dir = std::filesystem::current_path(path_ec);
    if (path_ec) {
        app->set_status("Cannot determine workspace directory");
        return;
    }
    const std::string build_type = app->selector_value("build_type");
    const auto target_it = app->selectors.find("target");
    const bool had_targets_before = target_it != app->selectors.end() && !target_it->second.items.empty();
    const std::string selected_target_before = target_it == app->selectors.end() ? std::string{} : target_it->second.value;
    auto selected = app->selected_toolchain();
    if (!selected) {
        app->set_status("No toolchain selected");
        return;
    }
    const Toolchain toolchain = app->configured_toolchain(*selected);
    const std::string toolchain_label = toolchain.name + " (" + toolchain.version + ")";
    const auto stop = app->start_running(RunKind::Configure);
    app->clear_output();
    if (delete_build_dir_first) {
        app->set_status("Delete and configure: toolchain=" + toolchain_label + " build_type=" + build_type);
    } else {
        app->set_status("Configuring: toolchain=" + toolchain_label + " build_type=" + build_type);
    }

    app->spawn([=] {
        const auto started = std::chrono::steady_clock::now();
        const auto build_dir = project_dir / "build";
        std::vector<std::string> notes;
        if (delete_build_dir_first) {
            notes.emplace_back("Delete and configure: removing build directory");
            std::error_code ec;
            std::filesystem::remove_all(build_dir, ec);
            if (ec && ec != std::errc::no_such_file_or_directory) {
                notes.push_back("Failed to remove build directory: " + ec.message());
            }
        }
        std::vector<std::string> args = {"-S", project_dir.string(), "-B", build_dir.string()};
        request_cmake_codemodel(build_dir);
        if (!is_multi_config(toolchain)) {
            args.push_back("-DCMAKE_BUILD_TYPE=" + build_type);
        }
        args.emplace_back("-DCMAKE_EXPORT_COMPILE_COMMANDS:BOOL=TRUE");
        const auto compiler_args = configure_compiler_args(toolchain);
        args.insert(args.end(), compiler_args.begin(), compiler_args.end());
        if (const auto conflict = stale_cache_conflict(build_dir, toolchain)) {
            notes.push_back("Toolchain changed (" + *conflict + "), clearing build cache");
            clear_build_cache(build_dir);
        } else if (broken_cache(build_dir)) {
            notes.emplace_back("Broken build cache detected (compiler/linker NOTFOUND), clearing it");
            clear_build_cache(build_dir);
        }
        const EnvSetup msvc = msvc_environment(toolchain);
        if (!msvc.error.empty()) {
            app->post([app, error = msvc.error] {
                app->append_output_line("MSVC environment setup failed: " + error);
                app->set_status("Configure skipped: MSVC environment setup failed");
                app->finish_running();
            });
            return;
        }
        std::string header = env_diagnostics() + "\n$ " + format_command(args);
        for (const std::string& note : notes) {
            header.push_back('\n');
            header += note;
        }
        append_msvc_environment_output(header, msvc.environment);
        const RunResult result =
            run_cmake(app, cmake_spec(args, clean_cmake_env(msvc.environment.vars)), header, stop);
        if (result == RunResult::Success) {
            auto targets = scan_targets_from_build(build_dir);
            auto executable_targets = scan_executable_targets_from_build(build_dir);
            const auto target_count = targets.size();
            const auto executable_count = executable_targets.size();
            const std::string secs = seconds_text(started);
            const std::string keep = had_targets_before ? selected_target_before : std::string{};
            app->post([=] {
                app->populate_targets_preserve(targets, keep);
                app->populate_run_targets(executable_targets);
                app->refresh_project_name();
                app->append_output_line("Configure finished in " + secs + "s");
                app->set_status("Configure succeeded: " + std::to_string(target_count) + " target(s), " +
                                std::to_string(executable_count) + " executable(s) in " + secs + "s");
                app->finish_running();
            });
        } else if (result == RunResult::Cancelled) {
            const std::string secs = seconds_text(started);
            app->post([app, secs] {
                app->append_output_line("Configure stopped after " + secs + "s");
                app->set_status("Configure stopped after " + secs + "s");
                app->finish_running();
            });
        } else {
            const std::string secs = seconds_text(started);
            app->post([app, secs] {
                app->append_output_line("Configure failed after " + secs + "s");
                app->set_status("Configure failed after " + secs + "s");
                app->finish_running();
            });
        }
    });
}

void start_build_flow(App* app, bool clean_first) {
    std::error_code path_ec;
    const auto project_dir = std::filesystem::current_path(path_ec);
    if (path_ec) {
        app->set_status("Cannot determine workspace directory");
        return;
    }
    const auto build_dir = project_dir / "build";
    const bool needs_configure = !is_dir(build_dir);
    const std::string target = app->selector_value("target");
    const std::string build_type = app->selector_value("build_type");
    std::optional<Toolchain> toolchain;
    if (needs_configure) {
        auto selected = app->selected_toolchain();
        if (!selected) {
            app->set_status("No build folder and no toolchain selected");
            return;
        }
        toolchain = app->configured_toolchain(*selected);
    }
    const std::size_t parallel_jobs = app->current_parallel_jobs();
    app->remember_workspace(build_type, target, app->run_target);
    const auto stop = app->start_running(RunKind::Build);
    const std::string label = target.empty() ? "all" : target;
    app->clear_output();
    if (clean_first) {
        app->set_status("Cleaning and building '" + label + "'...");
    } else {
        app->set_status("Building '" + label + "'...");
    }

    app->spawn([=] {
        const auto started = std::chrono::steady_clock::now();
        if (needs_configure) {
            const Toolchain& selected = *toolchain;
            std::vector<std::string> args = {"-S", project_dir.string(), "-B", build_dir.string()};
            if (!is_multi_config(selected)) {
                args.push_back("-DCMAKE_BUILD_TYPE=" + build_type);
            }
            args.emplace_back("-DCMAKE_EXPORT_COMPILE_COMMANDS:BOOL=TRUE");
            request_cmake_codemodel(build_dir);
            const auto compiler_args = configure_compiler_args(selected);
            args.insert(args.end(), compiler_args.begin(), compiler_args.end());
            const EnvSetup msvc = msvc_environment(selected);
            if (!msvc.error.empty()) {
                app->post([app, error = msvc.error] {
                    app->append_output_line("MSVC environment setup failed: " + error);
                    app->set_status("Build skipped: MSVC environment setup failed");
                    app->finish_running();
                });
                return;
            }
            std::string header = env_diagnostics() +
                                 "\nNo build folder found, auto-running configure before build\n$ " +
                                 format_command(args);
            append_msvc_environment_output(header, msvc.environment);
            const RunResult configure_result =
                run_cmake(app, cmake_spec(args, clean_cmake_env(msvc.environment.vars)), header, stop);
            if (configure_result == RunResult::Success) {
                auto targets = scan_targets_from_build(build_dir);
                auto executable_targets = scan_executable_targets_from_build(build_dir);
                app->post([app, targets = std::move(targets), executable_targets = std::move(executable_targets)]() mutable {
                    if (!targets.empty()) {
                        app->populate_targets(std::move(targets));
                    }
                    app->populate_run_targets(std::move(executable_targets));
                    app->set_status("Auto configure succeeded; starting build...");
                });
            } else if (configure_result == RunResult::Cancelled) {
                app->post([app] {
                    app->set_status("Build stopped during auto configure");
                    app->finish_running();
                });
                return;
            } else {
                app->post([app] {
                    app->set_status("Auto configure failed; build skipped");
                    app->finish_running();
                });
                return;
            }
        }

        const auto cache = parse_cmake_cache(build_dir / "CMakeCache.txt");
        const auto generator = cache.find("CMAKE_GENERATOR");
        const bool is_vs = generator != cache.end() && contains(generator->second, "Visual Studio");
        const EnvSetup msvc = msvc_environment_from_cache(cache);
        if (!msvc.error.empty()) {
            app->post([app, error = msvc.error] {
                app->append_output_line("MSVC environment setup failed: " + error);
                app->set_status("Build skipped: MSVC environment setup failed");
                app->finish_running();
            });
            return;
        }
        if (clean_first) {
            std::vector<std::string> clean_args = {"--build", build_dir.string(), "--target", "clean"};
            std::string clean_header = "$ cmake --build " + build_dir.string() + " --target clean";
            if (is_vs) {
                clean_args.push_back("--config");
                clean_args.push_back(build_type);
                clean_header += " --config " + build_type;
            }
            append_msvc_environment_output(clean_header, msvc.environment);
            const RunResult clean_result =
                run_cmake(app, cmake_spec(clean_args, clean_cmake_env(msvc.environment.vars)), clean_header, stop);
            if (clean_result == RunResult::Success) {
                app->post([app] { app->set_status("Clean succeeded; starting build..."); });
            } else if (clean_result == RunResult::Cancelled) {
                app->post([app] {
                    app->set_status("Build stopped during clean");
                    app->finish_running();
                });
                return;
            } else {
                app->post([app] {
                    app->set_status("Clean failed; build skipped");
                    app->finish_running();
                });
                return;
            }
        }

        std::vector<std::string> args = {"--build", build_dir.string()};
        std::string header = "$ cmake --build " + build_dir.string();
        if (!target.empty()) {
            const std::string build_target = vs_build_target(is_vs, target);
            args.push_back("--target");
            args.push_back(build_target);
            header += " --target " + build_target;
        }
        if (is_vs) {
            args.push_back("--config");
            args.push_back(build_type);
            header += " --config " + build_type;
        }
        args.push_back("--parallel");
        args.push_back(std::to_string(parallel_jobs));
        header += " --parallel " + std::to_string(parallel_jobs);
        header += "  # CMAKE_BUILD_PARALLEL_LEVEL=" + std::to_string(parallel_jobs);
        append_msvc_environment_output(header, msvc.environment);
        auto env = clean_cmake_env(msvc.environment.vars);
        upsert_env(env, "CMAKE_BUILD_PARALLEL_LEVEL", std::to_string(parallel_jobs));
        const RunResult result = run_cmake(app, cmake_spec(args, std::move(env)), header, stop);
        const std::string secs = seconds_text(started);
        app->post([=] {
            if (result == RunResult::Success) {
                app->append_output_line("Build finished in " + secs + "s");
                app->set_status("Build succeeded: " + label + " in " + secs + "s");
            } else if (result == RunResult::Cancelled) {
                app->append_output_line("Build stopped after " + secs + "s");
                app->set_status("Build stopped: " + label + " after " + secs + "s");
            } else {
                app->append_output_line("Build failed after " + secs + "s");
                app->set_status("Build failed: " + label + " after " + secs + "s");
            }
            app->finish_running();
        });
    });
}

void start_run_flow(App* app) {
    std::error_code path_ec;
    const auto project_dir = std::filesystem::current_path(path_ec);
    if (path_ec) {
        app->set_status("Cannot determine workspace directory");
        return;
    }
    const auto build_dir = project_dir / "build";
    std::optional<RunTarget> selected;
    for (const RunTarget& target : app->run_targets) {
        if (target.name == app->run_target) {
            selected = target;
            break;
        }
    }
    if (!selected) {
        app->set_status("No run target selected");
        return;
    }
    if (!is_file(build_dir / "CMakeCache.txt")) {
        app->set_status("No configured build folder (run Configure first)");
        return;
    }
    const std::string build_type = app->selector_value("build_type");
    const std::size_t parallel_jobs = app->current_parallel_jobs();
    const RunTarget run_target = *selected;
    const auto stop = app->start_running(RunKind::Run);
    app->set_status("Building run target '" + run_target.name + "'...");
    app->clear_output();

    app->spawn([=] {
        const auto started = std::chrono::steady_clock::now();
        const auto cache = parse_cmake_cache(build_dir / "CMakeCache.txt");
        const auto generator = cache.find("CMAKE_GENERATOR");
        const bool is_vs = generator != cache.end() && contains(generator->second, "Visual Studio");
        const EnvSetup msvc = msvc_environment_from_cache(cache);
        if (!msvc.error.empty()) {
            app->post([app, error = msvc.error] {
                app->append_output_line("MSVC environment setup failed: " + error);
                app->set_status("Run skipped: MSVC environment setup failed");
                app->finish_running();
            });
            return;
        }
        const std::string target =
            (is_vs && run_target.build_target == "install") ? "INSTALL" : run_target.build_target;
        std::vector<std::string> args = {"--build", build_dir.string(), "--target", target};
        std::string header = "$ cmake --build " + build_dir.string() + " --target " + target;
        if (is_vs) {
            args.push_back("--config");
            args.push_back(build_type);
            header += " --config " + build_type;
        }
        args.push_back("--parallel");
        args.push_back(std::to_string(parallel_jobs));
        header += " --parallel " + std::to_string(parallel_jobs);
        append_msvc_environment_output(header, msvc.environment);
        auto env = clean_cmake_env(msvc.environment.vars);
        upsert_env(env, "CMAKE_BUILD_PARALLEL_LEVEL", std::to_string(parallel_jobs));
        const RunResult build_result = run_cmake(app, cmake_spec(args, std::move(env)), header, stop);
        if (build_result == RunResult::Cancelled) {
            app->post([app] {
                app->set_status("Run stopped during build");
                app->finish_running();
            });
            return;
        }
        if (build_result != RunResult::Success) {
            app->post([app] {
                app->set_status("Run skipped: build failed");
                app->finish_running();
            });
            return;
        }
        const auto program = std::filesystem::path(run_target.path);
        const std::string program_header = "$ " + display_path(program);
        app->post([app] {
            app->clear_output();
            app->set_status("Running program...");
        });
        const RunResult result = run_program(app, program, project_dir, program_header, stop);
        const std::string secs = seconds_text(started);
        app->post([=] {
            if (result == RunResult::Success) {
                app->append_output_line("Program finished in " + secs + "s");
                app->set_status("Run succeeded in " + secs + "s");
            } else if (result == RunResult::Cancelled) {
                app->append_output_line("Program stopped after " + secs + "s");
                app->set_status("Run stopped after " + secs + "s");
            } else {
                app->append_output_line("Program failed after " + secs + "s");
                app->set_status("Run failed after " + secs + "s");
            }
            app->finish_running();
        });
    });
}

}  // namespace

void App::on_configure() {
    if (const auto kind = running_kind()) {
        if (*kind == RunKind::Configure) {
            if (request_stop(RunKind::Configure)) {
                set_status("Stopping configure...");
            }
            return;
        }
        set_status("Build is running; stop it first");
        return;
    }
    start_configure_flow(this, false);
}

void App::on_build() {
    if (const auto kind = running_kind()) {
        if (*kind == RunKind::Build) {
            if (request_stop(RunKind::Build)) {
                set_status("Stopping build...");
            }
            return;
        }
        set_status("Configure is running; stop it first");
        return;
    }
    start_build_flow(this, false);
}

void App::on_run() {
    if (const auto kind = running_kind()) {
        if (*kind == RunKind::Run) {
            if (request_stop(RunKind::Run)) {
                set_status("Stopping run...");
            }
            return;
        }
        set_status("Another task is running; stop it first");
        return;
    }
    start_run_flow(this);
}

void App::on_delete_and_configure() {
    if (const auto kind = running_kind()) {
        if (*kind == RunKind::Configure) {
            set_status("Configure is running; use Stop Configure");
            return;
        }
        set_status("Build is running; stop it first");
        return;
    }
    start_configure_flow(this, true);
}

void App::on_clean_and_build() {
    if (const auto kind = running_kind()) {
        if (*kind == RunKind::Build) {
            set_status("Build is running; use Stop Build");
            return;
        }
        set_status("Configure is running; stop it first");
        return;
    }
    start_build_flow(this, true);
}

void App::on_stop() {
    if (const auto kind = running_kind()) {
        if (request_stop(*kind)) {
            set_status("Stopping " + kind_name(*kind) + "...");
        }
    }
}

void App::save_settings() {
    const std::string jobs = trim_copy(settings_jobs);
    const std::string generator = trim_copy(settings_generator);
    if (jobs.empty() || jobs.find_first_not_of("0123456789") != std::string::npos) {
        show_info("Parallel jobs must be a positive integer.");
        return;
    }
    std::size_t parsed = 0;
    try {
        parsed = static_cast<std::size_t>(std::stoull(jobs));
    } catch (...) {
        show_info("Parallel jobs must be a positive integer.");
        return;
    }
    if (parsed == 0) {
        show_info("Parallel jobs must be greater than 0.");
        return;
    }
    app_config.parallel_jobs = parsed;
    app_config.generator = generator;
    save_app_config(app_config);
    close_modal();
    const std::string label = generator.empty() ? "auto" : generator;
    set_status("Saved settings: parallel_jobs=" + std::to_string(parsed) + ", generator=" + label);
}

}  // namespace ctt
