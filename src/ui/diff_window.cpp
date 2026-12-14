#include "diff_window.h"
#include "diff_view.h"

#include "git/command.h"
#include "git/git_install.h"
#include "git/patch_text.h"
#include "i18n.h"
#include "settings.h"
#include "ui/modal_dialogs.h"
#include "ui/repo_icon.h"

#include <rapport/sys.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <memory>
#include <thread>

namespace tortilla
{

// Hunk headers in git's cyan, a teal on light text views and a light cyan
// on dark ones: the theme's accent may be red (Windows lets users pick
// it), and then "@@" lines looked like removed ones.
constexpr rap::scheme_color k_hunk_colour{{0, 120, 140}, {0x5c, 0xc8, 0xdc}};

std::vector<rap::text_view::span> diff_spans(const std::string& text)
{
    std::vector<rap::text_view::span> spans;
    bool in_header = false;
    for (size_t at = 0; at < text.size();)
    {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string_view line(text.data() + at, end - at);

        rap::text_style s;
        // "From <hash>" opens each of format-patch's mails: its message,
        // and the "---" before the file list, aren't diff lines.
        if (line.starts_with("diff ") || line.starts_with("commit ") || line.starts_with("From "))
        {
            in_header = true;
            s.bold = true;
        }
        else if (line.starts_with("@@"))
        {
            in_header = false;
            s.fg = k_hunk_colour;
        }
        else if (in_header)
        {
            if (line.starts_with("+++") || line.starts_with("---")) s.bold = true;
        }
        else if (line.starts_with('+'))
            s.fg = rap::theme_color::positive;
        else if (line == "-- ")
            in_header = true;  // a format-patch mail's signature: git's version
        else if (line.starts_with('-'))
            s.fg = rap::theme_color::negative;

        if (s.fg || s.bold) spans.push_back({at, end, s});
        at = end + 1;
    }
    return spans;
}

std::vector<size_t> find_all(const std::string& text, const std::string& needle, bool match_case)
{
    std::vector<size_t> out;
    if (needle.empty()) return out;
    // ASCII case folding: diffs are code, and folding bytes keeps offsets
    // aligned with the text.
    auto fold = [](std::string s)
    {
        for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    const std::string hay = match_case ? text : fold(text),
                      pin = match_case ? needle : fold(needle);
    for (size_t at = hay.find(pin); at != std::string::npos; at = hay.find(pin, at + 1))
        out.push_back(at);
    return out;
}

namespace
{

// The window and its find bar; owns itself until closed.
class diff_window : public std::enable_shared_from_this<diff_window>
{
public:
    diff_window(rap::ui& ui, std::string title, std::function<void()> on_closed,
                std::function<void(rap::window*)> save)
        : ui_(ui)
        , view_(ui)
        , title_(std::move(title))
        , on_closed_(std::move(on_closed))
        , save_(std::move(save))
    {
    }

    void open(const std::string& dir, const std::vector<std::string>& git_args)
    {
        using namespace rap::layout;
        auto self = shared_from_this();
        std::weak_ptr<diff_window> weak = self;
        auto with = [weak](auto f)
        {
            return [weak, f]
            {
                if (auto s = weak.lock()) f(*s);
            };
        };
        window_ = create_window(
            ui_,
            window{
                rap::i18n::format(_("{0} - Tortilla"), title_),
                {vbox{
                    hbox{
                        hbox{
                            button{_("↑")}
                                .tooltip(_("Previous hunk (P)"))
                                .on_click(with([](diff_window& w) { w.view_.move(-1, false); })),
                            button{_("↓")}
                                .tooltip(_("Next hunk (N)"))
                                .on_click(with([](diff_window& w) { w.view_.move(1, false); })),
                            menu_button{_("Sections")}.on_menu(
                                [with]
                                {
                                    return rap::menu{
                                        {.label = _("Previous file (Shift+P)"),
                                         .action =
                                             with([](diff_window& w) { w.view_.move(-1, true); })},
                                        {.label = _("Next file (Shift+N)"),
                                         .action =
                                             with([](diff_window& w) { w.view_.move(1, true); })},
                                        {.label = _("Toggle full file (F)"),
                                         .action =
                                             with([](diff_window& w) { w.view_.full_file(); })},
                                        rap::menu_item::separator(),
                                        {.label = _("Collapse all"),
                                         .action =
                                             with([](diff_window& w) { w.view_.fold_all(true); })},
                                        {.label = _("Expand all"),
                                         .action =
                                             with([](diff_window& w) { w.view_.fold_all(false); })},
                                    };
                                }),
                        }
                            .handle(sections_),
                        spacer{},
                        check{_("Wrap lines"), true}.bind(wrap_).on_toggled(
                            [weak](bool on)
                            {
                                if (auto w = weak.lock()) w->view_.set_wrap(on);
                            }),
                        check{_("Ignore whitespace")}.bind(ignore_).on_toggled(
                            [weak](bool)
                            {
                                if (auto w = weak.lock()) w->load();
                            }),
                        check{_("Raw patch")}.bind(raw_).on_toggled(
                            [weak](bool)
                            {
                                if (auto w = weak.lock()) w->display();
                            }),
                    }
                        .handle(toolbar_),
                    canvas{}.focusable(true).bind(view_.canvas).stretch(),
                    text_view{}.read_only().monospace().wrap(false).bind(text_).stretch(),
                    hbox{
                        label{_("Find:")},
                        entry{}
                            .bind(query_)
                            .on_changed(
                                [weak](const std::string&)
                                {
                                    if (auto s = weak.lock()) s->search();
                                })
                            .on_activate(with([](diff_window& w) { w.step(1); }))
                            .stretch(),
                        button{_("_Previous")}.on_click(with([](diff_window& w) { w.step(-1); })),
                        button{_("_Next")}.on_click(with([](diff_window& w) { w.step(1); })),
                        check{_("Match _case")}
                            .bind(match_case_)
                            .on_toggled(
                                [weak](bool)
                                {
                                    if (auto s = weak.lock()) s->search();
                                }),
                        label{""}.bind(count_).width(12_ch),
                    }
                        .handle(find_bar_),
                }}}
                .menu_bar({
                    // The menus live in the window, so their items hold the
                    // diff_window weakly, like every other callback here.
                    {_("_File"),
                     [with]
                     {
                         return rap::menu{
                             {.label = _("_Save As..."),
                              .action = with([](diff_window& w) { w.save_as(); }),
                              .shortcut = "Ctrl+S"},
                             rap::menu_item::separator(),
                             {.label = _("_Close"),
                              .action = with([](diff_window& w) { w.close(); }),
                              .shortcut = "Ctrl+W"},
                         };
                     }},
                    {_("_Edit"),
                     [with, weak]
                     {
                         auto s = weak.lock();
                         const bool any = s && !s->query_->text().empty();
                         return rap::menu{
                             {.label = _("_Find..."),
                              .action = with([](diff_window& w) { w.show_find(); }),
                              .shortcut = "Ctrl+F"},
                             {.label = _("Find _Next"),
                              .action = with([](diff_window& w) { w.step(1); }),
                              .shortcut = "F3",
                              .enabled = any},
                             {.label = _("Find _Previous"),
                              .action = with([](diff_window& w) { w.step(-1); }),
                              .shortcut = "Shift+F3",
                              .enabled = any},
                         };
                     }},
                })
                .size(120_ch, 45_lines));

        view_.attach();
        find_bar_->set_visible(false);
        window_->on_key(
            [weak](const rap::key_event& e)
            {
                auto s = weak.lock();
                return s && s->key(e);
            });
        window_->on_close_request(
            [weak]
            {
                if (auto s = weak.lock()) s->closed();
                return true;
            });

        self_ = self;  // alive until closed
        settings::get().restore_window(key_, *window_);
        request(title_, dir, git_args);
        window_->show();
    }

    void request(const std::string& title, const std::string& dir,
                 const std::vector<std::string>& args)
    {
        if (title_ != title) window_->set_title(rap::i18n::format(_("{0} - Tortilla"), title));
        title_ = title;
        dir_ = dir;
        args_ = args;
        content_.clear();
        blank_ = false;
        view_.set({}, {}, {});
        toolbar_->set_visible(false);
        view_.canvas->set_visible(false);
        text_->set_visible(true);
        text_->set_text(args_.empty() ? "" : _("Loading…"), {});
        matches_.clear();
        load();
    }

    // Where the window's place is kept: View Patch's apart from the rest.
    std::string key_ = "diff.window";

    void close(settings_changes* changes = nullptr)
    {
        closed(changes);
        window_->close();
    }
    rap::window* frame() const { return window_.get(); }
    std::function<void(settings_changes&)> closing_choices;

private:
    // The log can change selection while git or the patch parser is still
    // running. Only the latest request can update this window.
    void load()
    {
        if (pending_) pending_->cancel();
        pending_.reset();
        if (args_.empty()) return;
        auto task = pending_ = std::make_shared<git_canceller>();
        auto weak = weak_from_this();
        std::thread(
            [weak, task, &ui = ui_, dir = dir_, args = args_, ignore = ignore_->checked()]
            {
                auto cmd = args.begin();
                if (*cmd == "--literal-pathspecs") ++cmd;
                const bool can_ignore = cmd != args.end() && (*cmd == "diff" || *cmd == "show");
                const bool no_index = args.size() == 5 && args[0] == "diff" &&
                                      args[1] == "--no-index" && args[2] == "--";
                std::string old_path = no_index ? args[3] : "";
                auto run = [&](bool spaces)
                {
                    if (!git_installed())
                    {
                        if (auto text = patch_in_process(dir, args, spaces))
                            return git_result{.exit_code = 0, .output = std::move(*text)};
                    }
                    auto options = args;
                    if (spaces)
                        options.insert(options.begin() + (cmd - args.begin()) + 1,
                                       "--ignore-all-space");
                    return run_git(dir, options, git_output::stdout_only, *task,
                                   git_prompts::never);
                };
                auto valid = [&](const git_result& r)
                { return r.ok() || (no_index && r.exit_code == 1); };
                auto original = run(false);
                if (task->cancelled()) return;
                auto filtered = ignore && can_ignore ? run(true) : git_result{};
                const auto& patch = ignore && can_ignore ? filtered : original;
                auto model = valid(patch) ? parse_diff(patch.output) : diff_model{};
                load_diff_images(model, dir, *task, old_path, no_index ? args[4] : "");
                if (task->cancelled() || weak.expired()) return;
                bool blank = ignore && can_ignore && valid(patch) &&
                             patch.output.find("diff --git ") == std::string::npos;
                ui.post(
                    [weak, task, old_path = std::move(old_path), model = std::move(model),
                     text = std::move(original.output), can_ignore, blank]() mutable
                    {
                        auto s = weak.lock();
                        if (!s || s->pending_ != task) return;
                        s->pending_.reset();
                        s->content_ = std::move(text);
                        s->blank_ = blank;
                        // A whitespace toggle leaves the old patch on screen while git runs.
                        // Keep it behind the empty-state text too, so toggling back restores it.
                        const bool refresh = !s->view_.empty();
                        if (!refresh)
                            s->view_.set(std::move(model), s->dir_, std::move(old_path));
                        else if (!blank)
                            s->view_.refilter(std::move(model));
                        s->toolbar_->set_visible(!s->view_.empty() || blank);
                        s->can_ignore_ = can_ignore;
                        s->display(!refresh);
                    });
            })
            .detach();
    }

    bool structured() const { return !blank_ && !raw_->checked() && !view_.empty(); }
    void display(bool reveal_match = true)
    {
        const bool review = structured();
        sections_->set_visible(review);
        wrap_->set_visible(review);
        ignore_->set_visible(can_ignore_ && !raw_->checked());
        text_->set_visible(!review);
        view_.canvas->set_visible(review);
        if (!review)
        {
            if (blank_ && !raw_->checked())
                text_->set_text(_("No changes ignoring whitespace"), {});
            else
                text_->set_text(content_, diff_spans(content_));
        }
        if (find_shown_)
            search(reveal_match);
        else if (review)
            view_.canvas->focus();
        else
            text_->focus();
    }

    bool key(const rap::key_event& e)
    {
        if (!e.press) return false;
        const bool ctrl = e.modifiers & rap::mod_ctrl, shift = e.modifiers & rap::mod_shift;
        using rap::key;
        if (e.key == key::f3)
        {
            step(shift ? -1 : 1);
            return true;
        }
        if (e.key == key::escape && find_shown_)
        {
            find_shown_ = false;
            find_bar_->set_visible(false);
            if (structured())
                view_.canvas->focus();
            else
                text_->focus();
            return true;
        }
        if (ctrl && e.key == key::character) switch (e.codepoint)
            {
            case 'f': show_find(); return true;
            case 's': save_as(); return true;
            case 'w': close(); return true;
            }
        if (structured() && view_.canvas->has_focus()) return view_.key(e);
        return false;
    }

    void show_find()
    {
        // A selection seeds the search, as in most editors.
        if (structured())
        {
            auto selected = view_.selection();
            if (!selected.empty() && selected.size() < 200 &&
                selected.find('\n') == std::string::npos)
                query_->set_text(selected);
        }
        else
        {
            auto [a, b] = text_->selection();
            if (!blank_ && b > a && b - a < 200 && b <= content_.size() &&
                content_.find('\n', a) >= b)
                query_->set_text(content_.substr(a, b - a));
        }
        find_shown_ = true;
        find_bar_->set_visible(true);
        query_->focus();
        search();
    }

    // Re-runs the search for the query and selects the first match at or
    // after the caret: find as you type.
    void search(bool reveal_match = true)
    {
        if (structured())
            return count_->set_text(
                view_.find(query_->text(), match_case_->checked(), 0, reveal_match));
        matches_ = find_all(blank_ && !raw_->checked() ? std::string() : content_, query_->text(),
                            match_case_->checked());
        current_ = -1;
        if (matches_.empty())
        {
            count_->set_text(query_->text().empty() ? "" : _("Not found"));
            return;
        }
        const size_t caret = text_->selection().first;
        current_ = 0;
        while (size_t(current_) < matches_.size() && matches_[size_t(current_)] < caret) ++current_;
        if (size_t(current_) == matches_.size()) current_ = 0;  // wrap
        show();
    }

    void step(int by)
    {
        if (query_->text().empty())
        {
            show_find();
            return;
        }
        if (structured())
            return count_->set_text(view_.find(query_->text(), match_case_->checked(), by));
        if (matches_.empty()) search();
        if (matches_.empty()) return;
        const int n = int(matches_.size());
        current_ = current_ < 0 ? (by > 0 ? 0 : n - 1) : ((current_ + by) % n + n) % n;
        show();
    }

    void show()
    {
        const size_t at = matches_[size_t(current_)];
        text_->select(at, at + query_->text().size());
        count_->set_text(rap::i18n::format(_("{0} of {1}"), current_ + 1, matches_.size()));
    }

    void save_as()
    {
        if (pending_) return;
        if (save_) return save_(window_.get());
        rap::file_dialog_spec spec;
        spec.mode = rap::file_dialog_spec::mode::save;
        spec.title = _("Save Diff");
        std::string name;
        for (char c : title_)
            name += std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '.' ? c : '_';
        spec.initial_path = name + ".patch";
        spec.filters = {{_("Patches (*.patch, *.diff)"), "*.patch;*.diff"}, {_("All files"), "*"}};
        std::weak_ptr<diff_window> weak = shared_from_this();
        pick_files(ui_, window_.get(), spec,
                   [weak](std::vector<std::string> paths)
                   {
                       auto s = weak.lock();
                       if (!s || paths.empty()) return;
                       // GTK's save dialog doesn't add the type's
                       // extension the way Windows' does.
                       std::string path = paths.front();
                       if (!rap::sys::path_from_utf8(path).has_extension()) path += ".patch";
                       s->write(path);
                   });
    }

    void write(const std::string& path)
    {
        // Binary: the patch keeps git's own line endings.
        std::FILE* f = rap::sys::fopen(rap::sys::path_from_utf8(path), "wb");
        bool ok = f && std::fwrite(content_.data(), 1, content_.size(), f) == content_.size();
        if (f) ok = std::fclose(f) == 0 && ok;
        if (!ok)
            show_message(ui_, window_.get(),
                         {.icon = rap::message_spec::icon::error,
                          .title = _("Save Diff"),
                          .text = rap::i18n::format(_("Could not save {0}."), path)});
    }

    // Destroyed after the callback that closed it returns.
    void closed(settings_changes* together = nullptr)
    {
        if (closed_) return;
        closed_ = true;
        if (pending_) pending_->cancel();
        pending_.reset();
        settings_changes own;
        settings_changes& choices = together ? *together : own;
        choices.save_window(key_, *window_);
        if (closing_choices) closing_choices(choices);
        if (!together) settings::get().save_on_close(choices);
        if (on_closed_) on_closed_();
        auto keep = std::move(self_);
        ui_.post([keep] {});
    }

    rap::ui& ui_;
    diff_view view_;
    std::string title_, content_, dir_;
    std::vector<std::string> args_;
    std::shared_ptr<git_canceller> pending_;
    rap::widget *toolbar_ = nullptr, *sections_ = nullptr;
    rap::check *wrap_ = nullptr, *ignore_ = nullptr, *raw_ = nullptr;
    bool blank_ = false, can_ignore_ = false;
    std::function<void()> on_closed_;
    std::function<void(rap::window*)> save_;
    std::unique_ptr<rap::window> window_;
    std::shared_ptr<diff_window> self_;
    bool closed_ = false;
    rap::text_view* text_ = nullptr;
    rap::entry* query_ = nullptr;
    rap::check* match_case_ = nullptr;
    rap::label* count_ = nullptr;
    rap::widget* find_bar_ = nullptr;
    bool find_shown_ = false;
    std::vector<size_t> matches_;
    int current_ = -1;
};

}  // namespace

void show_unified_diff(rap::ui& ui, const std::string& title, const std::string& dir,
                       const std::vector<std::string>& git_args, std::function<void()> closed,
                       std::function<void(rap::window*)> save)
{
    std::make_shared<diff_window>(ui, title, std::move(closed), std::move(save))
        ->open(dir, git_args);
}

patch_viewer open_patch_viewer(rap::ui& ui, const std::string& title,
                               std::function<void(settings_changes&)> closed)
{
    auto w = std::make_shared<diff_window>(ui, title, nullptr, nullptr);
    w->closing_choices = std::move(closed);
    w->key_ = "log.patch.window";
    w->open({}, {});
    std::weak_ptr<diff_window> weak = w;
    return {.show =
                [weak](const std::string& title, const std::string& dir,
                       const std::vector<std::string>& args)
            {
                if (auto s = weak.lock()) s->request(title, dir, args);
            },
            .close =
                [weak]
            {
                if (auto s = weak.lock()) s->close();
            },
            .close_into =
                [weak](settings_changes& choices)
            {
                if (auto s = weak.lock()) s->close(&choices);
            },
            .window = [weak]() -> rap::window*
            {
                auto s = weak.lock();
                return s ? s->frame() : nullptr;
            }};
}

}  // namespace tortilla
