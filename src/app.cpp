#include "app.hpp"

#include "cmake_ops.hpp"
#include "config.hpp"
#include "process.hpp"
#include "toolchain.hpp"
#include "util.hpp"

#include <ftxui/component/screen_interactive.hpp>

#include <algorithm>

namespace ctt {
namespace {

constexpr int kMinTerminalHeight = 16;
constexpr int kMaxOutputLines = 10000;

std::string base64_encode(std::string_view input) {
    static constexpr char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    std::size_t i = 0;
    while (i + 3 <= input.size()) {
        const unsigned value = (static_cast<unsigned char>(input[i]) << 16) |
                               (static_cast<unsigned char>(input[i + 1]) << 8) |
                               static_cast<unsigned char>(input[i + 2]);
        out.push_back(kTable[(value >> 18) & 63]);
        out.push_back(kTable[(value >> 12) & 63]);
        out.push_back(kTable[(value >> 6) & 63]);
        out.push_back(kTable[value & 63]);
        i += 3;
    }
    if (i < input.size()) {
        unsigned value = static_cast<unsigned char>(input[i]) << 16;
        out.push_back(kTable[(value >> 18) & 63]);
        if (i + 1 < input.size()) {
            value |= static_cast<unsigned char>(input[i + 1]) << 8;
            out.push_back(kTable[(value >> 12) & 63]);
            out.push_back(kTable[(value >> 6) & 63]);
            out.push_back('=');
        } else {
            out.push_back(kTable[(value >> 12) & 63]);
            out.push_back('=');
            out.push_back('=');
        }
    }
    return out;
}

bool copy_to_clipboard(std::string_view text) {
    const std::string osc = "\x1b]52;c;" + base64_encode(text) + "\x1b\\";
    return std::fwrite(osc.data(), 1, osc.size(), stdout) == osc.size() && std::fflush(stdout) == 0;
}

void cap_output(std::string& content) {
    int seen = 0;
    std::size_t cut = 0;
    bool found = false;
    for (std::size_t index = content.size(); index > 0; --index) {
        if (content[index - 1] == '\n') {
            ++seen;
            if (seen > kMaxOutputLines) {
                cut = index;
                found = true;
                break;
            }
        }
    }
    if (found) {
        content.erase(0, cut);
    }
}

std::filesystem::path workspace_dir() {
    std::error_code ec;
    auto dir = std::filesystem::current_path(ec);
    if (ec) {
        return {};
    }
    return dir;
}

}  // namespace

void App::post(std::function<void()> fn) {
    if (!alive.load(std::memory_order_acquire)) {
        return;
    }
    if (screen == nullptr) {
        fn();
        return;
    }
    screen->Post([this, fn = std::move(fn)] {
        if (!alive.load(std::memory_order_acquire)) {
            return;
        }
        fn();
        // Posted closures do not invalidate the current frame. Ask for one
        // more paint so status and command output show up without another key.
        if (screen != nullptr) {
            screen->RequestAnimationFrame();
        }
    });
}

void App::spawn(std::function<void()> fn) {
    std::lock_guard lock(worker_mu_);
    workers_.emplace_back([fn = std::move(fn)] {
        try {
            fn();
        } catch (...) {
        }
    });
}

void App::join_workers() {
    std::vector<std::thread> threads;
    {
        std::lock_guard lock(worker_mu_);
        threads.swap(workers_);
    }
    for (std::thread& thread : threads) {
        if (thread.joinable()) {
            thread.join();
        }
    }
}

void App::request_quit() {
    if (running && running->stop) {
        running->stop->store(true, std::memory_order_seq_cst);
    }
    if (screen != nullptr) {
        screen->Exit();
    }
}

bool App::enforce_terminal_height() {
    const int height = terminal_rows();
    if (height <= 0 || height >= kMinTerminalHeight) {
        return false;
    }
    exit_notice = "Terminal height " + std::to_string(height) + " is below minimum " +
                  std::to_string(kMinTerminalHeight) + "; exiting";
    if (running && running->stop) {
        running->stop->store(true, std::memory_order_seq_cst);
    }
    status = exit_notice;
    if (screen != nullptr) {
        screen->Exit();
    }
    return true;
}

namespace {

std::string title_state_from_status(std::string_view msg) {
    if (msg.empty()) {
        return {};
    }
    if (msg.starts_with("Configuring") || msg.starts_with("Delete and configure")) {
        return "Configuring";
    }
    if (msg.starts_with("Configure succeeded")) {
        return "Configure Success";
    }
    if (msg.starts_with("Configure failed") || msg.starts_with("Configure skipped") ||
        msg.starts_with("Auto configure failed")) {
        return "Configure Failed";
    }
    if (msg.starts_with("Configure stopped")) {
        return "Configure Stopped";
    }
    if (msg.starts_with("Stopping configure")) {
        return "Stopping Configure";
    }
    if (msg.starts_with("Building") || msg.starts_with("Cleaning and building") ||
        msg.starts_with("Clean succeeded") || msg.starts_with("Auto configure succeeded")) {
        return "Building";
    }
    if (msg.starts_with("Build succeeded")) {
        return "Build Success";
    }
    if (msg.starts_with("Build failed") || msg.starts_with("Build skipped") || msg.starts_with("Clean failed")) {
        return "Build Failed";
    }
    if (msg.starts_with("Build stopped")) {
        return "Build Stopped";
    }
    if (msg.starts_with("Stopping build")) {
        return "Stopping Build";
    }
    if (msg.starts_with("Running program")) {
        return "Running";
    }
    if (msg.starts_with("Run succeeded")) {
        return "Run Success";
    }
    if (msg.starts_with("Run failed") || msg.starts_with("Run skipped") || msg.starts_with("Failed to start program") ||
        msg.starts_with("Failed to open app bundle")) {
        return "Run Failed";
    }
    if (msg.starts_with("Run stopped")) {
        return "Run Stopped";
    }
    if (msg.starts_with("Stopping run") || msg.starts_with("Stopping ")) {
        return "Stopping";
    }
    if (msg.starts_with("Scanning toolchains")) {
        return "Scanning";
    }
    return {};
}

}  // namespace

void App::refresh_terminal_title() {
    if (title_state.empty()) {
        set_terminal_title("CMake：" + project_name);
    } else {
        set_terminal_title("CMake：" + project_name + " · " + title_state);
    }
}

void App::set_status(std::string msg) {
    if (const std::string state = title_state_from_status(msg); !state.empty()) {
        title_state = state;
        refresh_terminal_title();
    } else if (msg.starts_with("Ready") || msg.starts_with("Found ") || msg.starts_with("Loaded ") ||
               msg.starts_with("No build targets") || msg.starts_with("Toolchain scan done")) {
        title_state.clear();
        refresh_terminal_title();
    }
    status = std::move(msg);
}

void App::append_output_line(std::string line) {
    line.push_back('\n');
    append_output_text(std::move(line));
}

void App::append_output_text(std::string text) {
    std::string normalized;
    normalized.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
            continue;
        }
        normalized.push_back(text[i]);
    }
    std::string expanded;
    expanded.reserve(normalized.size());
    for (char ch : normalized) {
        if (ch == '\t') {
            const int spaces = 4 - (output_column % 4);
            expanded.append(static_cast<std::size_t>(spaces), ' ');
            output_column += spaces;
        } else if (ch == '\n') {
            expanded.push_back('\n');
            output_column = 0;
        } else {
            expanded.push_back(ch);
            ++output_column;
        }
    }
    output += expanded;
    cap_output(output);
    output_follow = true;
}

void App::clear_output() {
    output.clear();
    output_column = 0;
    output_follow = true;
    output_top = 0;
}

void App::on_copy() {
    if (output.empty()) {
        set_status("Nothing to copy");
        return;
    }
    if (copy_to_clipboard(output)) {
        set_status("Copied " + std::to_string(output.size()) + " bytes to clipboard");
    } else {
        set_status("Failed to copy to clipboard");
    }
}

std::string App::selector_value(const std::string& name) const {
    const auto it = selectors.find(name);
    if (it == selectors.end()) {
        return {};
    }
    return it->second.value;
}

std::string App::selector_label(const std::string& name) const {
    const auto it = selectors.find(name);
    if (it == selectors.end()) {
        return {};
    }
    for (const SelectorItem& item : it->second.items) {
        if (item.value == it->second.value) {
            return item.label;
        }
    }
    return it->second.value;
}

void App::set_selector_value(const std::string& name, const std::string& value) {
    const auto it = selectors.find(name);
    if (it == selectors.end()) {
        return;
    }
    const auto item = std::find_if(it->second.items.begin(), it->second.items.end(),
                                   [&](const SelectorItem& candidate) { return candidate.value == value; });
    if (item == it->second.items.end()) {
        return;
    }
    it->second.value = value;
    refresh_labels();
}

void App::populate_selector(const std::string& name, std::vector<SelectorItem> items) {
    std::string previous;
    if (const auto it = selectors.find(name); it != selectors.end()) {
        previous = it->second.value;
    }
    selectors[name] = Selector{previous, std::move(items)};
    if (!previous.empty()) {
        set_selector_value(name, previous);
    } else if (!selectors[name].items.empty()) {
        set_selector_value(name, selectors[name].items.front().value);
    }
    refresh_labels();
}

void App::refresh_labels() {
    auto show = [](const std::string& text) { return text.empty() ? std::string(" ") : text; };
    toolchain_label = show(selector_label("toolchain"));
    build_type_label = show(selector_label("build_type"));
    target_label = show(selector_label("target"));
    run_target_label = show(run_target);
}

std::optional<Toolchain> App::selected_toolchain() const {
    const std::string path = selector_value("toolchain");
    for (const Toolchain& toolchain : toolchains) {
        if (toolchain.path == path) {
            return toolchain;
        }
    }
    return std::nullopt;
}

Toolchain App::configured_toolchain(Toolchain toolchain) const {
    const std::string generator = trim_copy(app_config.generator);
    if (!generator.empty()) {
        toolchain.generator = generator;
    }
    return toolchain;
}

std::size_t App::current_parallel_jobs() const { return std::max<std::size_t>(app_config.parallel_jobs, 1); }

void App::remember_workspace(const std::string& build_type, const std::string& target, const std::string& run) {
    app_config.remember_workspace_build(workspace_dir(), build_type, target, run);
    save_app_config(app_config);
}

void App::set_run_target(std::string target, bool remember) {
    run_target = std::move(target);
    refresh_labels();
    if (remember) {
        remember_workspace(selector_value("build_type"), selector_value("target"), run_target);
    }
}

void App::populate_toolchains(std::vector<Toolchain> list) {
    std::vector<SelectorItem> items;
    items.reserve(list.size());
    for (const Toolchain& toolchain : list) {
        const std::string name = toolchain.name + " (" + toolchain.version + ")";
        const std::string arch = toolchain.triple ? *toolchain.triple : toolchain.arch.value_or("-");
        items.push_back(SelectorItem{name + " | " + arch + " | " + toolchain.path, toolchain.path});
    }
    toolchains = std::move(list);
    populate_selector("toolchain", std::move(items));
}

void App::select_toolchain_by_stem(const std::string& stem) {
    for (const Toolchain& toolchain : toolchains) {
        if (compiler_stem(toolchain.path) == stem) {
            set_selector_value("toolchain", toolchain.path);
            return;
        }
    }
}

void App::select_toolchain_by_id_arch(const std::string& id, const std::string& arch) {
    for (const Toolchain& toolchain : toolchains) {
        if (toolchain.id == id && (arch.empty() || toolchain.arch == arch)) {
            set_selector_value("toolchain", toolchain.path);
            return;
        }
    }
}

void App::restore_from_cache() {
    const auto cache = parse_cmake_cache(workspace_dir() / "build" / "CMakeCache.txt");
    if (cache.empty()) {
        return;
    }
    if (const auto it = cache.find("CMAKE_BUILD_TYPE"); it != cache.end() && !it->second.empty()) {
        set_selector_value("build_type", to_lower_copy(it->second));
    }
    const auto generator_it = cache.find("CMAKE_GENERATOR");
    const std::string generator = generator_it == cache.end() ? std::string{} : generator_it->second;
    if (contains(generator, "Visual Studio")) {
        const auto toolset_it = cache.find("CMAKE_GENERATOR_TOOLSET");
        const std::string toolset = toolset_it == cache.end() ? std::string{} : toolset_it->second;
        const auto arch_it = cache.find("CMAKE_GENERATOR_PLATFORM");
        const std::string arch = arch_it == cache.end() ? std::string{} : arch_it->second;
        const char* id = contains(toolset, "ClangCL") ? "clang-cl" : "msvc";
        select_toolchain_by_id_arch(id, arch);
    } else {
        std::string compiler;
        if (const auto it = cache.find("CMAKE_C_COMPILER");
            it != cache.end() && !it->second.empty() && !contains(it->second, "NOTFOUND")) {
            compiler = it->second;
        } else if (const auto it = cache.find("CMAKE_CXX_COMPILER"); it != cache.end()) {
            compiler = it->second;
        }
        if (const auto stem = compiler_stem(compiler)) {
            select_toolchain_by_stem(*stem);
        }
    }
}

void App::populate_targets(std::vector<std::string> targets) {
    std::vector<SelectorItem> items;
    for (std::string& target : prioritize_targets(std::move(targets))) {
        SelectorItem item;
        item.value = target;
        item.label = std::move(target);
        items.push_back(std::move(item));
    }
    populate_selector("target", std::move(items));
}

void App::populate_targets_preserve(std::vector<std::string> targets, const std::string& keep) {
    populate_targets(std::move(targets));
    if (!keep.empty()) {
        set_selector_value("target", keep);
    }
}

void App::populate_run_targets(std::vector<RunTarget> targets) {
    std::string selected = run_target;
    if (selected.empty()) {
        if (const auto* entry = app_config.workspace_build(workspace_dir())) {
            selected = entry->run_target;
        }
    }
    std::string chosen;
    for (const RunTarget& target : targets) {
        if (target.name == selected) {
            chosen = target.name;
            break;
        }
    }
    if (chosen.empty() && !targets.empty()) {
        chosen = targets.front().name;
    }
    run_targets = std::move(targets);
    set_run_target(chosen, false);
}

void App::refresh_project_name() {
    project_name = resolve_project_name(workspace_dir());
    project_line = "Project: " + project_name;
    refresh_terminal_title();
}

void App::restore_build_type_from_workspace() {
    if (const auto* entry = app_config.workspace_build(workspace_dir()); entry != nullptr && !entry->build_type.empty()) {
        set_selector_value("build_type", entry->build_type);
    }
}

void App::restore_target_from_workspace() {
    if (const auto* entry = app_config.workspace_build(workspace_dir()); entry != nullptr && !entry->target.empty()) {
        set_selector_value("target", entry->target);
    }
}

std::shared_ptr<std::atomic<bool>> App::start_running(RunKind kind) {
    auto stop = std::make_shared<std::atomic<bool>>(false);
    running = RunningState{kind, stop};
    return stop;
}

void App::finish_running() { running.reset(); }

bool App::request_stop(RunKind kind) {
    if (running && running->kind == kind && running->stop) {
        running->stop->store(true, std::memory_order_seq_cst);
        return true;
    }
    return false;
}

std::optional<RunKind> App::running_kind() const {
    if (!running) {
        return std::nullopt;
    }
    return running->kind;
}

void App::show_info(std::string message) {
    return_to_settings = modal == ModalKind::Settings;
    info_message = std::move(message);
    modal = ModalKind::Info;
    tab_index = 3;
    show_modal = true;
}

void App::close_modal() {
    if (modal == ModalKind::Info && return_to_settings) {
        return_to_settings = false;
        modal = ModalKind::Settings;
        tab_index = 1;
        show_modal = true;
        return;
    }
    return_to_settings = false;
    modal = ModalKind::None;
    show_modal = false;
}

void App::apply_selector_choice() {
    if (modal_index < 0 || modal_index >= static_cast<int>(modal_values.size())) {
        close_modal();
        return;
    }
    const std::string value = modal_values[static_cast<std::size_t>(modal_index)];
    const std::string which = modal_selector;
    if (which == "run_target") {
        set_run_target(value, true);
    } else {
        set_selector_value(which, value);
    }
    close_modal();
}

void App::spawn_toolchain_scan() {
    set_status("Scanning toolchains...");
    spawn([this] {
        auto found = scan_toolchains([this](std::string msg) {
            post([this, msg] {
                set_status(msg);
                append_output_line(msg);
            });
        });
        const auto count = found.size();
        save_toolchains(found);
        post([this, found = std::move(found), count]() mutable {
            populate_toolchains(std::move(found));
            restore_from_cache();
            set_status("Toolchain scan done: " + std::to_string(count) + " found");
        });
    });
}

void App::startup() {
    refresh_project_name();
    populate_selector("build_type",
                      {SelectorItem{"Debug", "debug"}, SelectorItem{"Release", "release"},
                       SelectorItem{"RelWithDebInfo", "relwithdebinfo"}, SelectorItem{"MinSizeRel", "minsizerel"}});
    restore_build_type_from_workspace();

    auto cached = load_toolchains();
    if (cached.empty()) {
        pending_toolchain_scan_ = true;
        set_status("Scanning toolchains...");
    } else {
        const auto count = cached.size();
        populate_toolchains(std::move(cached));
        restore_from_cache();
        set_status("Loaded " + std::to_string(count) + " toolchain(s) from config");
    }

    const auto project = workspace_dir();
    auto targets = scan_targets_from_build(project / "build");
    if (targets.empty()) {
        set_status("No build targets (run Configure first)");
    } else {
        const auto count = targets.size();
        populate_targets(std::move(targets));
        restore_target_from_workspace();
        set_status("Found " + std::to_string(count) + " build target(s)");
    }

    const auto build_dir = project / "build";
    if (!is_file(build_dir / "CMakeCache.txt")) {
        return;
    }
    request_cmake_codemodel(build_dir);
    pending_executable_scan_ = true;
    pending_project_ = project;
    pending_build_ = build_dir;
}

void App::start_background() {
    if (pending_toolchain_scan_) {
        pending_toolchain_scan_ = false;
        spawn_toolchain_scan();
    }
    if (!pending_executable_scan_) {
        return;
    }
    pending_executable_scan_ = false;
    const auto project = pending_project_;
    const auto build_dir = pending_build_;
    spawn([this, project, build_dir] {
        CommandSpec spec;
        spec.program = "cmake";
        spec.args = {"-S", project.string(), "-B", build_dir.string()};
        const CapturedOutput out = capture_command(spec);
        if (!out.launched || !out.success) {
            return;
        }
        auto executable_targets = scan_executable_targets_from_build(build_dir);
        post([this, executable_targets = std::move(executable_targets)]() mutable {
            populate_run_targets(std::move(executable_targets));
        });
    });
}

}  // namespace ctt
