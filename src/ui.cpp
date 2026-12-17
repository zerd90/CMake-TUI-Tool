#include "app.hpp"

#include "config.hpp"
#include "process.hpp"
#include "util.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <cctype>
#include <iostream>
#include <memory>

namespace ctt {
namespace {

using namespace ftxui;

constexpr int kMinTerminalHeight = 16;

class ActionLabel : public ComponentBase {
public:
    ActionLabel(std::string* label, std::function<void()> on_click) : label_(label), on_click_(std::move(on_click)) {}

    Element OnRender() override {
        Element line = text(label_ == nullptr || label_->empty() ? " " : *label_);
        if (Focused()) {
            line = line | inverted;
        }
        return line | xflex_grow | reflect(box_);
    }

    bool OnEvent(Event event) override {
        if (event.is_mouse()) {
            if (!box_.Contain(event.mouse().x, event.mouse().y)) {
                return false;
            }
            if (event.mouse().button == Mouse::Left && event.mouse().motion == Mouse::Pressed) {
                TakeFocus();
                on_click_();
                return true;
            }
            return false;
        }
        if (event == Event::Return) {
            on_click_();
            return true;
        }
        return false;
    }

    bool Focusable() const override { return true; }

private:
    std::string* label_;
    std::function<void()> on_click_;
    Box box_;
};

class LogView : public ComponentBase {
public:
    explicit LogView(App* app) : app_(app) {}

    Element OnRender() override {
        std::vector<std::string> lines;
        std::string current;
        for (char ch : app_->output) {
            if (ch == '\n') {
                lines.push_back(current);
                current.clear();
            } else {
                current.push_back(ch);
            }
        }
        if (!current.empty()) {
            lines.push_back(current);
        }
        line_count_ = static_cast<int>(lines.size());
        int height = 1;
        if (box_.y_max >= box_.y_min) {
            height = box_.y_max - box_.y_min + 1;
        }
        if (height < 1) {
            height = 1;
        }
        window_height_ = height;
        const int max_top = std::max(0, line_count_ - height);
        if (app_->output_follow) {
            app_->output_top = max_top;
        } else {
            app_->output_top = std::clamp(app_->output_top, 0, max_top);
        }
        Elements shown;
        if (lines.empty()) {
            shown.push_back(text(" "));
        } else {
            const int end = std::min(line_count_, app_->output_top + height);
            for (int i = app_->output_top; i < end; ++i) {
                const std::string& line = lines[static_cast<std::size_t>(i)];
                shown.push_back(text(line.empty() ? " " : line));
            }
        }
        return vbox(std::move(shown)) | flex | reflect(box_);
    }

    bool OnEvent(Event event) override {
        if (!event.is_mouse()) {
            if (event == Event::ArrowUp) {
                app_->output_follow = false;
                app_->output_top = std::max(0, app_->output_top - 1);
                return true;
            }
            if (event == Event::ArrowDown) {
                scroll_down(1);
                return true;
            }
            return false;
        }
        if (!box_.Contain(event.mouse().x, event.mouse().y)) {
            return false;
        }
        if (event.mouse().button == Mouse::WheelUp) {
            app_->output_follow = false;
            app_->output_top = std::max(0, app_->output_top - 1);
            return true;
        }
        if (event.mouse().button == Mouse::WheelDown) {
            scroll_down(1);
            return true;
        }
        return false;
    }

    bool Focusable() const override { return true; }

private:
    void scroll_down(int rows) {
        app_->output_top += rows;
        const int max_top = std::max(0, line_count_ - window_height_);
        if (app_->output_top >= max_top) {
            app_->output_top = max_top;
            app_->output_follow = true;
        }
    }

    App* app_;
    Box box_;
    int line_count_ = 0;
    int window_height_ = 1;
};

class Picker : public ComponentBase {
public:
    explicit Picker(App* app) : app_(app) {}

    Element OnRender() override {
        const int count = static_cast<int>(app_->modal_entries.size());
        if (count <= 0) {
            return text(" ");
        }
        if (app_->modal_index < 0) {
            app_->modal_index = 0;
        }
        if (app_->modal_index >= count) {
            app_->modal_index = count - 1;
        }
        const int height = std::min(12, count);
        int start = app_->modal_index - height / 2;
        if (start < 0) {
            start = 0;
        }
        if (start + height > count) {
            start = count - height;
        }
        window_start_ = start;
        Elements lines;
        for (int i = start; i < start + height; ++i) {
            Element line = text(app_->modal_entries[static_cast<std::size_t>(i)]);
            if (i == app_->modal_index) {
                line = line | inverted;
            }
            lines.push_back(line);
        }
        return vbox(std::move(lines)) | reflect(box_);
    }

    bool OnEvent(Event event) override {
        const int count = static_cast<int>(app_->modal_entries.size());
        if (count <= 0) {
            return false;
        }
        if (event == Event::ArrowUp) {
            app_->modal_index = std::max(0, app_->modal_index - 1);
            return true;
        }
        if (event == Event::ArrowDown) {
            app_->modal_index = std::min(count - 1, app_->modal_index + 1);
            return true;
        }
        if (event == Event::PageUp) {
            app_->modal_index = std::max(0, app_->modal_index - 12);
            return true;
        }
        if (event == Event::PageDown) {
            app_->modal_index = std::min(count - 1, app_->modal_index + 12);
            return true;
        }
        if (event == Event::Home) {
            app_->modal_index = 0;
            return true;
        }
        if (event == Event::End) {
            app_->modal_index = count - 1;
            return true;
        }
        if (event == Event::Return) {
            app_->apply_selector_choice();
            return true;
        }
        if (event.is_mouse()) {
            if (!box_.Contain(event.mouse().x, event.mouse().y)) {
                return false;
            }
        }
        if (event.is_mouse() && event.mouse().button == Mouse::WheelUp) {
            app_->modal_index = std::max(0, app_->modal_index - 1);
            return true;
        }
        if (event.is_mouse() && event.mouse().button == Mouse::WheelDown) {
            app_->modal_index = std::min(count - 1, app_->modal_index + 1);
            return true;
        }
        if (event.is_mouse() && event.mouse().button == Mouse::Left && event.mouse().motion == Mouse::Pressed) {
            const int row = event.mouse().y - box_.y_min;
            const int index = window_start_ + row;
            if (index >= 0 && index < count) {
                app_->modal_index = index;
                app_->apply_selector_choice();
            }
            return true;
        }
        return false;
    }

    bool Focusable() const override { return true; }

private:
    App* app_;
    Box box_;
    int window_start_ = 0;
};

bool is_char(const Event& event, char value) {
    const std::string text(1, value);
    return event == Event::Character(text) || (event.is_character() && event.character() == text);
}

bool is_ctrl(const Event& event, char letter) {
    const std::string text(1, static_cast<char>(letter & 0x1f));
    return event == Event::Special(text) || (event.is_character() && event.character() == text);
}

bool is_printable(const Event& event) {
    return event.is_character() && event.character().size() == 1 &&
           static_cast<unsigned char>(event.character()[0]) >= 32;
}

void open_selector(App& app, Component picker, const std::string& name, const std::string& title) {
    const auto it = app.selectors.find(name);
    if (it == app.selectors.end() || it->second.items.empty()) {
        app.set_status(title + " selector is not available");
        return;
    }
    app.modal_title = title;
    app.modal_selector = name;
    app.modal_entries.clear();
    app.modal_values.clear();
    app.modal_index = 0;
    int index = 0;
    for (const SelectorItem& item : it->second.items) {
        app.modal_entries.push_back(item.label);
        app.modal_values.push_back(item.value);
        if (item.value == it->second.value) {
            app.modal_index = index;
        }
        ++index;
    }
    app.modal = ModalKind::Selector;
    app.tab_index = 2;
    app.show_modal = true;
    picker->TakeFocus();
}

void open_run_selector(App& app, Component picker) {
    if (app.run_targets.empty()) {
        app.set_status("Run target selector is not available");
        return;
    }
    app.modal_title = "Run Target";
    app.modal_selector = "run_target";
    app.modal_entries.clear();
    app.modal_values.clear();
    app.modal_index = 0;
    int index = 0;
    for (const RunTarget& target : app.run_targets) {
        std::string label = target.name;
        if (!target.path.empty()) {
            label += "    " + target.path;
        }
        app.modal_entries.push_back(std::move(label));
        app.modal_values.push_back(target.name);
        if (target.name == app.run_target) {
            app.modal_index = index;
        }
        ++index;
    }
    app.modal = ModalKind::Selector;
    app.tab_index = 2;
    app.show_modal = true;
    picker->TakeFocus();
}

ButtonOption plain_button_option() {
    ButtonOption option;
    option.transform = [](const EntryState& state) {
        Element element = text(state.label);
        if (state.focused) {
            element = element | inverted;
        }
        return element;
    };
    return option;
}

Component plain_button(ConstStringRef label, std::function<void()> on_click) {
    return Button(std::move(label), std::move(on_click), plain_button_option());
}

const std::string kCopyLabel = "[ \U000F018F (c) ]";
const std::string kSettingsLabel = "[ \U000F0493 (s) ]";
const std::string kCommandsLabel = "[ \U000F018D (p) ]";
const std::string kQuitLabel = "[ \U000F0206 (q) ]";

Component BuildRoot(App& app) {
    auto log = Make<LogView>(&app);
    auto picker = Make<Picker>(&app);
    auto toolchain =
        Make<ActionLabel>(&app.toolchain_label, [&, picker] { open_selector(app, picker, "toolchain", "Toolchain"); });
    auto build_type = Make<ActionLabel>(&app.build_type_label,
                                        [&, picker] { open_selector(app, picker, "build_type", "Build Type"); });
    auto target =
        Make<ActionLabel>(&app.target_label, [&, picker] { open_selector(app, picker, "target", "Build Target"); });
    auto run_target = Make<ActionLabel>(&app.run_target_label, [&, picker] { open_run_selector(app, picker); });

    auto configure = plain_button("[ Configure (Ctrl+T) ]", [&] {
        if (app.running) {
            return;
        }
        app.close_modal();
        app.on_configure();
    });
    auto build = plain_button("[ Build (Ctrl+B) ]", [&] {
        if (app.running) {
            return;
        }
        app.close_modal();
        app.on_build();
    });
    auto run = plain_button("[ Run (Ctrl+R) ]", [&] {
        if (app.running) {
            return;
        }
        app.close_modal();
        app.on_run();
    });
    auto delete_configure = plain_button("[ Delete and Configure ]", [&] {
        if (app.running) {
            return;
        }
        app.close_modal();
        app.on_delete_and_configure();
    });
    auto clean_build = plain_button("[ Clean and Build ]", [&] {
        if (app.running) {
            return;
        }
        app.close_modal();
        app.on_clean_and_build();
    });
    auto command_close = plain_button("[ Close ]", [&] { app.close_modal(); });
    auto command_list =
        Container::Vertical({configure, build, run, delete_configure, clean_build, command_close});
    auto command_dialog = Renderer(command_list, [&, command_list] {
        return window(text("Commands"), command_list->Render()) | size(WIDTH, GREATER_THAN, 36);
    });

    InputOption jobs_option;
    *jobs_option.multiline = false;
    jobs_option.on_change = [&] {
        std::string cleaned;
        for (unsigned char c : app.settings_jobs) {
            if (std::isdigit(c) != 0) {
                cleaned.push_back(static_cast<char>(c));
            }
        }
        if (cleaned != app.settings_jobs) {
            app.settings_jobs = std::move(cleaned);
        }
    };
    auto jobs = Input(&app.settings_jobs, "8", jobs_option);
    InputOption generator_option;
    *generator_option.multiline = false;
    auto generator = Input(&app.settings_generator, "toolchain default", generator_option);
    auto save = plain_button("[ Save ]", [&] { app.save_settings(); });
    auto rescan = plain_button("[ Rescan Toolchains ]", [&] {
        app.close_modal();
        app.spawn_toolchain_scan();
    });
    auto settings_close = plain_button("[ Close ]", [&] { app.close_modal(); });
    auto settings_actions = Container::Horizontal({save, rescan, settings_close});
    auto settings_body = Container::Vertical({jobs, generator, settings_actions});
    auto settings_dialog = Renderer(settings_body, [&, jobs, generator, save, rescan, settings_close] {
        return window(text("Settings"),
                      vbox({
                          text("Parallel build jobs:"),
                          jobs->Render() | size(WIDTH, EQUAL, 12),
                          text(""),
                          text("CMake generator (empty: toolchain default):"),
                          generator->Render() | size(WIDTH, EQUAL, 36),
                          text(""),
                          hbox({save->Render(), text(" "), rescan->Render(), text(" "), settings_close->Render()}),
                      })) |
               size(WIDTH, GREATER_THAN, 48);
    });

    auto selector_box = std::make_shared<Box>();
    auto selector_dialog = Renderer(picker, [&, picker, selector_box] {
        return window(text(app.modal_title), picker->Render()) | size(WIDTH, GREATER_THAN, 48) |
               size(HEIGHT, LESS_THAN, 16) | reflect(*selector_box);
    });

    auto info_close = plain_button("[ Close ]", [&] { app.close_modal(); });
    auto info_dialog = Renderer(info_close, [&, info_close] {
        return window(text("Notice"), vbox({paragraph(app.info_message), info_close->Render()})) |
               size(WIDTH, GREATER_THAN, 42);
    });

    auto tabs = Container::Tab({command_dialog, settings_dialog, selector_dialog, info_dialog}, &app.tab_index);

    auto stop = plain_button("[ Stop (i) ]", [&] { app.on_stop(); });
    auto copy = plain_button(&kCopyLabel, [&] { app.on_copy(); });
    auto settings = plain_button(&kSettingsLabel, [&, jobs] {
        app.settings_jobs = std::to_string(app.current_parallel_jobs());
        app.settings_generator = app.app_config.generator;
        app.return_to_settings = false;
        app.modal = ModalKind::Settings;
        app.tab_index = 1;
        app.show_modal = true;
        jobs->TakeFocus();
    });
    auto commands = plain_button(&kCommandsLabel, [&, command_list] {
        app.modal = ModalKind::Commands;
        app.tab_index = 0;
        app.show_modal = true;
        command_list->TakeFocus();
    });
    auto quit = plain_button(&kQuitLabel, [&] { app.request_quit(); });
    auto status_buttons = Container::Horizontal({stop, copy, settings, commands, quit});
    auto status_bar = Renderer(status_buttons, [&, stop, copy, settings, commands, quit] {
        Element stop_el = stop->Render();
        if (!app.running) {
            stop_el = stop_el | dim;
        }
        return window(text("Status"), hbox({
                                          text(app.status) | flex,
                                          text(" "),
                                          stop_el,
                                          text(" "),
                                          copy->Render(),
                                          text(" "),
                                          settings->Render(),
                                          text(" "),
                                          commands->Render(),
                                          text(" "),
                                          quit->Render(),
                                      }));
    });

    auto header = Renderer(toolchain, [&, toolchain] {
        return vbox({
            text(app.project_line),
            window(text("Toolchain (g)"), toolchain->Render()),
        });
    });
    auto selectors = Container::Horizontal({
        Renderer(build_type, [&, build_type] { return window(text("Build Type (b)"), build_type->Render()) | flex; }),
        Renderer(target, [&, target] { return window(text("Build Target (t)"), target->Render()) | flex; }),
        Renderer(run_target,
                 [&, run_target] { return window(text("Run Target (r)"), run_target->Render()) | flex; }),
    });
    auto output = Renderer(log, [&, log] { return window(text("Build Output"), log->Render() | flex) | flex; });
    auto main_layout = Container::Vertical({header, selectors, output, status_bar});
    auto modal = Modal(main_layout, tabs, &app.show_modal);

    modal |= CatchEvent([&, command_list, jobs, picker, selector_box](Event event) {
        if (app.enforce_terminal_height()) {
            return true;
        }
        if (event == Event::Escape) {
            if (app.show_modal) {
                app.close_modal();
                return true;
            }
            return false;
        }
        if (app.modal == ModalKind::Selector && event.is_mouse() && event.mouse().button == Mouse::Left &&
            event.mouse().motion == Mouse::Pressed && !selector_box->Contain(event.mouse().x, event.mouse().y)) {
            app.close_modal();
            return true;
        }
        if (app.modal == ModalKind::Settings && is_printable(event)) {
            return false;
        }
        if (is_char(event, 'q')) {
            app.request_quit();
            return true;
        }
        if (is_char(event, 'p')) {
            app.modal = ModalKind::Commands;
            app.tab_index = 0;
            app.show_modal = true;
            command_list->TakeFocus();
            return true;
        }
        if (is_char(event, 's')) {
            app.settings_jobs = std::to_string(app.current_parallel_jobs());
            app.settings_generator = app.app_config.generator;
            app.return_to_settings = false;
            app.modal = ModalKind::Settings;
            app.tab_index = 1;
            app.show_modal = true;
            jobs->TakeFocus();
            return true;
        }
        if (is_char(event, 'c')) {
            app.on_copy();
            return true;
        }
        if (is_char(event, 'i')) {
            app.on_stop();
            return true;
        }
        if (is_char(event, 'g')) {
            open_selector(app, picker, "toolchain", "Toolchain");
            return true;
        }
        if (is_char(event, 'b')) {
            open_selector(app, picker, "build_type", "Build Type");
            return true;
        }
        if (is_char(event, 't')) {
            open_selector(app, picker, "target", "Build Target");
            return true;
        }
        if (is_char(event, 'r')) {
            open_run_selector(app, picker);
            return true;
        }
        if (is_ctrl(event, 't')) {
            if (app.show_modal) {
                app.close_modal();
            }
            app.on_configure();
            return true;
        }
        if (is_ctrl(event, 'b')) {
            if (app.show_modal) {
                app.close_modal();
            }
            app.on_build();
            return true;
        }
        if (is_ctrl(event, 'r')) {
            if (app.show_modal) {
                app.close_modal();
            }
            app.on_run();
            return true;
        }
        return false;
    });

    return Renderer(modal, [&, modal] {
        if (!app.background_started_ && app.screen != nullptr) {
            app.background_started_ = true;
            app.screen->Post([&] {
                app.refresh_project_name();
                app.start_background();
            });
        }
        const int height = terminal_rows();
        if (height > 0 && height < kMinTerminalHeight && app.exit_notice.empty() && app.screen != nullptr) {
            app.screen->Post([&] { app.enforce_terminal_height(); });
        }
        return modal->Render();
    });
}

}  // namespace

int run_tui() {
    const int rows = terminal_rows();
    if (rows > 0 && rows < kMinTerminalHeight) {
        std::cerr << "Terminal height is too small: " << rows << ". Need at least " << kMinTerminalHeight
                  << " rows.\n";
        return 1;
    }

    App app;
    app.app_config = load_app_config();
    auto screen = ScreenInteractive::Fullscreen();
    app.screen = &screen;
    app.startup();
    screen.Loop(BuildRoot(app));
    app.alive = false;
    app.join_workers();
    app.screen = nullptr;
    set_terminal_title("");
    if (!app.exit_notice.empty()) {
        std::cout << app.exit_notice << '\n';
    }
    return 0;
}

}  // namespace ctt
