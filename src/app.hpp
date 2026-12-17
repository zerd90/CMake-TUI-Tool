#pragma once

#include "types.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ftxui {
class ScreenInteractive;
}

namespace ctt {

struct SelectorItem {
    std::string label;
    std::string value;
};

struct Selector {
    std::string value;
    std::vector<SelectorItem> items;
};

struct RunningState {
    RunKind kind = RunKind::Configure;
    std::shared_ptr<std::atomic<bool>> stop;
};

enum class ModalKind { None, Commands, Settings, Selector, Info };

struct App {
    AppConfig app_config;
    std::optional<RunningState> running;
    std::string exit_notice;
    std::string run_target;
    std::vector<RunTarget> run_targets;
    std::map<std::string, Selector> selectors;
    std::vector<Toolchain> toolchains;

    std::string project_line = "Project: ...";
    std::string project_name = "workspace";
    std::string title_state;
    std::string status = "Ready | Waiting for action";
    std::string output;
    bool output_follow = true;
    int output_top = 0;
    int output_column = 0;

    ModalKind modal = ModalKind::None;
    bool show_modal = false;
    bool return_to_settings = false;
    int tab_index = 0;
    std::string modal_title;
    std::string modal_selector;
    std::vector<std::string> modal_entries{" "};
    std::vector<std::string> modal_values;
    int modal_index = 0;
    std::string info_message;
    std::string settings_jobs;
    std::string settings_generator;

    std::string toolchain_label = " ";
    std::string build_type_label = " ";
    std::string target_label = " ";
    std::string run_target_label = " ";

    ftxui::ScreenInteractive* screen = nullptr;
    std::atomic<bool> alive{true};

    void post(std::function<void()> fn);
    void spawn(std::function<void()> fn);
    void join_workers();
    void request_quit();
    bool enforce_terminal_height();

    void set_status(std::string msg);
    void refresh_terminal_title();
    void append_output_line(std::string line);
    void append_output_text(std::string text);
    void clear_output();
    void on_copy();

    std::string selector_value(const std::string& name) const;
    std::string selector_label(const std::string& name) const;
    void set_selector_value(const std::string& name, const std::string& value);
    void populate_selector(const std::string& name, std::vector<SelectorItem> items);
    void refresh_labels();

    std::optional<Toolchain> selected_toolchain() const;
    Toolchain configured_toolchain(Toolchain toolchain) const;
    std::size_t current_parallel_jobs() const;
    void remember_workspace(const std::string& build_type, const std::string& target, const std::string& run_target);
    void set_run_target(std::string target, bool remember);

    void populate_toolchains(std::vector<Toolchain> list);
    void select_toolchain_by_stem(const std::string& stem);
    void select_toolchain_by_id_arch(const std::string& id, const std::string& arch);
    void restore_from_cache();
    void populate_targets(std::vector<std::string> targets);
    void populate_targets_preserve(std::vector<std::string> targets, const std::string& keep);
    void populate_run_targets(std::vector<RunTarget> targets);
    void refresh_project_name();
    void restore_build_type_from_workspace();
    void restore_target_from_workspace();

    std::shared_ptr<std::atomic<bool>> start_running(RunKind kind);
    void finish_running();
    bool request_stop(RunKind kind);
    std::optional<RunKind> running_kind() const;

    void on_configure();
    void on_build();
    void on_run();
    void on_delete_and_configure();
    void on_clean_and_build();
    void on_stop();
    void save_settings();
    void show_info(std::string message);
    void close_modal();
    void apply_selector_choice();
    void spawn_toolchain_scan();
    void startup();
    void start_background();
    bool background_started_ = false;
    bool pending_toolchain_scan_ = false;
    bool pending_executable_scan_ = false;
    std::filesystem::path pending_project_;
    std::filesystem::path pending_build_;

    std::mutex worker_mu_;
    std::vector<std::thread> workers_;
};

int run_tui();

}  // namespace ctt
