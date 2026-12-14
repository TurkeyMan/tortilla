// One repository's log in a log window (log_window.h): TortoiseGit's Log
// dialog (IDD_LOGMESSAGE), see docs/tortoisegit-spec.md section 1. The tab
// keeps the log's state, models and work; its widgets are a page it builds
// (log_page.h), drawn from that state.
#pragma once

#include "changes/changes_view.h"
#include "forge/avatars.h"
#include "forge/pr_watch.h"
#include "git/command.h"
#include "git/history_edit.h"
#include "git/history_writer.h"
#include "git/ref_journal.h"
#include "git/repo_worker.h"
#include "git/sync.h"
#include "log/forge_panel.h"
#include "log/log_model.h"
#include "log/log_page.h"
#include "log/log_toolbar.h"
#include "log/log_view_state.h"
#include "log/tab_host.h"
#include "rebase/rebase_window.h"

#include "ui/diff_window.h"
#include "ui/modal_dialogs.h"
#include "ui/page_guard.h"
#include "ui/repo_icon.h"
#include "ui/settings_dialog.h"

#include <rapport/rapport.h>
#include <rapport/sys.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace tortilla
{

class settings_changes;

class log_tab
{
public:
    // `path` is any path inside the repository; the history is limited to
    // it (Show Whole Project lifts that). `outer`: the repository around a
    // submodule at `path`, rather than the submodule's own (Show log of
    // this folder). Its options are read from the settings; nothing runs
    // until start().
    static std::expected<std::unique_ptr<log_tab>, std::string>
    open(rap::ui&, const std::string& path, bool outer = false);
    log_tab(rap::ui&, repo, std::string path);

    // The window it's in: the parent of its dialogs, and what its OK and
    // Cancel close. Null while it's in none.
    void set_host(tab_host* host) { host_ = host; }
    // Its page: the layout to build (into a fresh log_page), then, once
    // built, everything drawn from the state, and the panes, columns and
    // the rest as `view` had them (a page built again: capture_view), or,
    // without, as the settings have them.
    rap::node build_page();
    void bind_page(std::optional<log_view_state> view = std::nullopt);
    // What the page shows that the state doesn't say, for the page built
    // after it; the filters typed and not yet applied are applied first.
    log_view_state capture_view();
    // The page's own (its date pop-up and timers) gone, and the forge
    // panel's and file list's hold on its widgets, before its widgets go:
    // the filters typed are applied, and the work goes on without a page.
    void drop_page();
    // Moving to another window (log_window::detach, adopt): the view its
    // page had as it went, kept for the page built there.
    void carry_view(log_view_state view) { carried_view_ = std::move(view); }
    std::optional<log_view_state> take_carried_view() { return std::exchange(carried_view_, {}); }
    // The loading, watching and asking of the forge begun, once there's a
    // page and a window. `all_branches` starts with All Branches.
    void start(bool all_branches);

    // The window's title while it shows this tab: the repository's folder, or
    // the path the history is limited to [spec 1.9.7].
    std::string title_text() const;
    // Its document tab's: the repository's folder name, with the path the
    // history is limited to after it, and as a tooltip where it is in full.
    std::string tab_title() const;
    std::string tab_tooltip() const;
    // Its id among the document tabs: unique in the process ("t1", "t2"...),
    // so it stays the same wherever the tab goes.
    const std::string& id() const { return id_; }
    // The repository's folder (a bare one's git folder).
    std::string repo_location() const;
    // Whether `other` shows what this does: the same repository, limited to
    // the same path (or neither).
    bool shows(const log_tab& other) const;
    // Why the tab can't close (or, `moving`, move to another window) now: a
    // history edit being written, git moving a label, a rebase it opened;
    // empty when it can.
    std::string busy_reason(bool moving = false) const;
    // Gone from its window for good: what it started (watches, polls, the
    // replies to its dialogs and threads) stops calling back. Its page has
    // gone first (drop_page).
    void stop();
    // Its repository's icon and taskbar group, the window's while it shows
    // the tab; the tab's own, so they go where it goes. Windows opened from
    // the tab (its actions, and what they open later) are its repository's:
    // see as_tab.
    const repo_identity& identity() const { return *identity_; }
    const std::shared_ptr<const repo_identity>& shared_identity() const { return identity_; }
    // A key pressed in the window; true if it was the tab's.
    bool key(const rap::key_event&);
    // The column sizes and the like, and the options (log.walk.* and the
    // rest), kept for next time.
    // Added to `st`, for the window to save with the rest as one update.
    void save_view_settings(settings_changes& st);
    void save_options(settings_changes&);
    // What View Patch shows of the selection: one commit's patch as git show
    // has it, or the working tree's changes; a log of a path, that path's
    // part. No arguments for nothing (several commits, or no page).
    struct patch_source
    {
        std::string title;
        std::vector<std::string> args;  // git's
        std::string dir;                // where git runs
    };
    patch_source patch_request() const;

    // Shows the history from `rev` (a ref or commit) instead of HEAD.
    void start_at(const std::string& rev);
    // Selects `rev`'s commit once it's loaded (at once if it is), scrolled
    // into view; later reloads keep it selected, as any selection.
    void select_commit(const std::string& rev);
    // Picking commits for another window (the rebase's Add): the title says
    // `purpose`, OK becomes `label` and hands it the selected commits, newest
    // first, then closes, and Cancel closes without. Merges and the working
    // tree row are left out, and OK waits for a commit it can hand over.
    void pick_commits(const std::string& purpose, const std::string& label,
                      std::function<void(std::vector<commit>)> chosen);

    // Tests only. The null backend fires a timer as soon as its queue
    // reaches it, so the remotes' poll, which arms itself again on every
    // tick, would never let it empty: while set, the poll's timer is handed
    // to `arm` (the test fires it, or not), and each tick says whether the
    // setting allowed asking the remotes.
    struct poll_hooks
    {
        std::function<rap::subscription(log_tab&, std::function<void()> tick)> arm;
        std::function<void(log_tab&, bool allowed)> ticked;
    };
    static inline poll_hooks* poll_hooks_for_tests = nullptr;
    // Tests only: `f` as the tab's late work runs (guarded), for a window
    // opened from a post or a worker's result.
    std::function<void()> later_for_tests(std::function<void()> f) const;

private:
    friend struct log_tab_test;
    friend class log_window;
    log_toolbar_state toolbar_;
    std::string dates_tip_;
    bool focus_filter_on_show_ = false;
    rap::subscription filter_timer_;
    void toolbar_changed()
    {
        if (host_) host_->toolbar_changed(*this);
    }
    void focus_filter()
    {
        if (host_) host_->focus_filter(*this);
    }
    bool filter_focused() const { return host_ && host_->filter_focused(*this); }
    void edit_filter(const std::string& text);

    std::optional<log_view_state> carried_view_;

    // The window, as the parent of dialogs and messages; null while there's
    // none.
    rap::window* parent() const { return host_ ? host_->window() : nullptr; }
    tab_host* host_ = nullptr;

    // The options from the settings, as the tab is made; the page's
    // settings (its panes and columns), once it's built.
    void load_options();
    void apply_view_settings();

    // `f`, called only while this log is there: for what can call back after
    // it has gone (dialogs and windows of its own, posts to the UI thread).
    // Dead, it does nothing and returns what a default value would. Run as
    // the tab's (as_tab), whichever tab shows by then.
    template <class F>
    auto guarded(F f) const
    {
        return [this, alive = std::weak_ptr<bool>(alive_), f = std::move(f)](auto&&... args) mutable
        {
            using result = decltype(f(std::forward<decltype(args)>(args)...));
            if (!alive.lock())
            {
                if constexpr (std::is_void_v<result>)
                    return;
                else
                    return result{};
            }
            const repo_identity_scope scope = tab_scope();
            return f(std::forward<decltype(args)>(args)...);
        };
    }

    // The windows made while it lives are this tab's repository's
    // (ui/repo_icon.h): those without a parent, and the dialogs on its log
    // window, which may show another tab by now. Taken on the UI thread,
    // the tab there.
    repo_identity_scope tab_scope() const { return repo_identity_scope(identity_, parent()); }
    // `f` (a page's callback, a host's) run in tab_scope() whenever it runs,
    // and a menu it returns with each action so too (tab_menu). Once the tab
    // has gone, `f` never runs: nothing, or a default value (no menu).
    template <class F>
    auto as_tab(F f) const
    {
        return [this, alive = std::weak_ptr<bool>(alive_), f = std::move(f)](auto&&... args) mutable
        {
            using result = decltype(f(std::forward<decltype(args)>(args)...));
            if (!alive.lock())
            {
                if constexpr (std::is_void_v<result>)
                    return;
                else
                    return result{};
            }
            const repo_identity_scope scope = tab_scope();
            if constexpr (std::is_same_v<result, rap::menu>)
                return tab_menu(f(std::forward<decltype(args)>(args)...));
            else
                return f(std::forward<decltype(args)>(args)...);
        };
    }
    // The menu with each action, submenus' too, run as the tab's and only
    // while the page it was made on is there (on_page): kept past that, by a
    // toolkit or anyone, it does nothing.
    rap::menu tab_menu(rap::menu) const;
    // Each of the drag's callbacks on_page (defined after the class: they
    // use the deduced-return helpers).
    rap::list::cell_drag tab_drag(rap::list::cell_drag d) const;

    // The state changes, and the page (while there is one) drawn from it:
    // what draws begins with `if (!page_) return`. refresh_page draws all
    // of it again.
    void refresh_page();
    void reload();
    void loaded(const std::string& error);
    // While loading, a progress bar replaces Statistics, Walk Behavior and
    // View [spec 1.2].
    void show_loading(bool loading);
    // The selection kept across a load put back, or, opened, the commit
    // checked out.
    void show_selection();
    void restore_selection();
    void selection_changed();
    void show_commit(size_t row);
    void update_status();
    void update_ref_button();
    // Where the walk starts [spec 1.9.1]: head (with `rev`, from there) is
    // the current branch preset, all the All branches one, local the Local.
    void set_walk(walk_refs refs, std::string rev = {});

    // What the log shows: the Show menu (the drop-down top left). Its
    // preset, pins, hide patterns and toggles (branch_filter.h), per
    // repository: the preset and toggles by working tree, the pins and
    // hide patterns by the repository's common directory, shared by its
    // worktrees.
    branch_filter show_;
    // The preset before Pick... chose a set for once: what's saved.
    std::optional<show_preset> before_pick_;
    bool prs_known_ = false;    // the pull request watch has answered
    bool pins_custom_ = false;  // the user changed the pins: saved, not the defaults
    void set_show(show_preset);
    // The filter, and what the forge knows, to the model for the next load.
    void apply_branches();
    void save_branches();
    void save_branches(settings_changes&);  // with the options, as one save
    void restore_branches();
    std::string branches_key(const char* what, bool shared) const;
    // "Pull requests + 2 pinned · tips only", for the status bar.
    std::string show_summary() const;
    void set_pinned(const ref&, bool pinned);
    void hide_branch(const ref&);
    void pick_branches();
    void edit_pins_and_hidden();
    // A branch checked out in another worktree: a log of that worktree.
    void open_worktree(const std::string& path);
    void schedule_filter();
    void apply_filter();
    void jump(bool up);
    // The date range [spec 1.9.3]: a button in the filter box's end, held
    // down while the dates limit the log, and its pop-up with the pickers.
    void dates_changed();
    void open_dates();
    void update_dates_button();
    static rap::icon calendar_icon();

    // Commit-list context menu and its actions (log_actions.cpp).
    rap::menu context_menu(std::optional<size_t> row);
    void run_git_commands(const std::string& title, std::vector<std::vector<std::string>> commands);
    // Local branch/tag changes: no progress dialog, git's output only if
    // a command fails, and the labels refreshed instead of a full reload.
    // With a `label`, the refs they change go in the journal as a step.
    void run_ref_commands(const std::string& title, std::vector<std::vector<std::string>> commands,
                          std::string label = {});
    // git commands with no progress dialog; `after` gets whether all
    // succeeded and their output. A failure is shown unless `show_failure`
    // is false (the caller handles it). `prompts`: never, for what runs
    // unasked.
    void run_quietly(const std::string& title, std::vector<std::vector<std::string>> commands,
                     std::function<void(bool ok, const std::string& output)> after,
                     bool show_failure = true, git_prompts prompts = git_prompts::ask);
    void refs_changed();
    // The forge's open pull requests: the branches that are their heads, for
    // the labels and the menus. pr_watch_ is made once the window is.
    std::unique_ptr<pr_watch> pr_watch_;
    std::unordered_map<std::string, open_pr> pr_heads_;
    void update_pull_requests();
    void forge_diagnostic(std::string);
    std::string forge_error_, forge_pr_error_;
    // A label's pull request: a remote branch's, if it's one's head; a
    // local branch's upstream's.
    const open_pr* pull_request_of(const ref&) const;
    void create_pull_request(const ref&);
    void merge_pull_request(const open_pr&);
    void close_pull_request(const open_pr&);
    // After the forge changed the repository: its remote fetched quietly,
    // the labels refreshed.
    void fetch_after_forge(const std::string& remote);
    // -- Sync: the Fetch button, top right (log_sync.cpp) --------------------
    // A click: the remotes fetched side by side (`only` that one, after a
    // forge action), never asking, the leading one first; the PRs asked
    // again; branches not checked out fast-forwarded after their remote's
    // fetch; the log reloaded when the leading remote is in and again when
    // all are; then the current branch, if it's behind its upstream, offered
    // forward (or moved, if set to and clean).
    void sync(const std::string& only = {});
    struct sync_state
    {
        std::string only, leading;
        size_t pending = 0;
        std::map<std::string, remote_result, std::less<>> results;
        std::vector<std::string> moved;  // fast-forwarded branches
    };
    std::shared_ptr<sync_state> sync_run_;
    // One remote fetched, and what moved after it.
    void remote_synced(const std::shared_ptr<sync_state>&, const std::string& remote, remote_result,
                       std::vector<std::string> moved);
    void sync_finished(const std::shared_ptr<sync_state>&);
    // Before a click: what the remotes have that a sync would bring, from
    // the PR watch's branch tips (forge remotes) and ls-remote (the rest,
    // every ten minutes). Compared with the local refs on a worker, and then
    // downloaded into refs/prefetch/ if allowed.
    void start_sync_watch();
    void arm_poll(int ms);
    void poll_remotes();
    void tips_heard(std::map<std::string, remote_tips, std::less<>> tips);
    void recheck_changes();
    void prefetch(const std::string& remote);
    // A background contact's result for one remote: the button only.
    void contact_result(const std::string& remote, remote_result);
    // The button's icon and tooltip, as what's known says.
    void update_sync_badge();
    void show_sync_output();
    // The current branch against its upstream, on a worker: the hint bar.
    void update_branch_hint();
    void show_branch_hint(const current_state&);
    void fast_forward_current();
    // A sync's warning in the status bar, for a while.
    void set_sync_notice(std::string text, bool failure);
    void show_notice();
    // The Fetch button greyed while a sync runs.
    void show_sync_state();
    void keep_pull_dialog();
    // The button's icon: the desktop's download icon unbadged (drawn where
    // there are no named icons, Windows), or drawn with its badge
    // (log_page.h).
    static rap::icon fetch_icon(fetch_badge = fetch_badge::none, size_t count = 0);
    static void paint_failure_mark(rap::painter&, rap::size_f);
    bool syncing_ = false;
    // The remotes' branches as last heard, by remote: the forge's answer, or
    // ls-remote's.
    std::map<std::string, remote_tips, std::less<>> known_tips_;
    std::vector<remote_changes> changes_;  // what a sync would bring, by remote
    // Remotes whose last contact failed, and why; until one succeeds.
    std::map<std::string, remote_result, std::less<>> failures_;
    std::string last_output_;  // the last fetch's, for the status bar's "!"
    std::string notice_;
    bool notice_failure_ = false;  // with the red "!"
    rap::subscription notice_timer_, poll_timer_;
    std::vector<std::string> prefetching_;
    bool rechecking_ = false, recheck_again_ = false, polling_ = false;
    bool after_sync_ = false;  // the next branch hint follows a sync
    current_state current_;
    std::string hint_hidden_;  // "branch upstream behind" the user hid

    // PRs set to merge when ready, by remote and number: fetched when the
    // watch no longer sees them open.
    std::vector<std::pair<std::string, int>> awaiting_merge_;
    void open_pull_request_menu(rap::menu&, const ref&);
    rap::menu pull_request_items(const open_pr&);
    void open_settings(settings_page);
    bool path_limited() const;
    std::string path_text(size_t limit) const;
    void update_walk_button();
    bool one_file() const;
    void apply_follow();
    void difftool(std::vector<std::string> revisions, std::vector<std::string> paths = {});
    void confirm_then_run(const std::string& question, const std::string& title,
                          std::vector<std::vector<std::string>> commands, std::string label = {});
    void create_branch(const commit&, const std::string& name = {}, bool switch_to = false,
                       const std::string& start_point = {});
    void create_tag(const commit&);
    void stash_changes();
    void reset_to(const commit&);
    // A branch or tag label dropped on `target`: confirm, then move it.
    void move_ref(const ref&, const commit& target);
    // Dragging a branch or tag label onto another commit moves it there.
    rap::list::cell_drag label_drag();
    // Double-clicking a label: a local branch is switched to (asking what to
    // do with uncommitted changes), a remote one opens Create Branch for a
    // local branch tracking it. The label comes from the last press, which
    // label_drag's begin sees.
    void row_activated(size_t row);
    enum class switch_mode
    {
        plain,
        stash,
        bring_along,
        discard,
    };
    void switch_to(const std::string& target, bool detach);
    void run_switch(const std::string& target, bool detach, switch_mode);
    struct choice
    {
        std::string label, description;
        std::function<void()> act;
    };
    // `cancelled`: closed without a choice.
    void choose(const std::string& title, const std::string& question, std::vector<choice> choices,
                std::function<void()> cancelled = {});
    void offer_stash_pop();
    rap::menu cell_menu(size_t row, size_t column, rap::point_f at);
    std::optional<std::string> clicked_ref_;  // while building a label's context menu
    void merge_from(const commit&, const std::string& what);
    std::string remote_or_hash(const commit&);
    template <class Dialog>
    void keep_dialog(std::expected<std::unique_ptr<Dialog>, std::string>);

    // Format Patch's Save As for several commits: a folder, then git
    // format-patch writing a numbered file per commit into it.
    void save_patch_series(rap::window* viewer, const patch_range&);
    // Show log...: another log window walking from `rev`, or a range.
    void show_log_at(const std::string& rev);
    // Compare change sets: each commit's patch, compared with the diff tool.
    void compare_change_sets(const std::string& a, const std::string& b);
    // Edit Notes: the commit's note in a dialog, saved with git notes.
    void edit_notes(const commit&);

    void copy_to_clipboard(const std::vector<size_t>& rows, int format);
    void show_branches_containing(const commit&);

#ifdef __APPLE__
    rap::menu git_menu();
#endif
    rap::menu walk_menu();
    rap::menu view_menu();
    // View Patch as it was left (log.viewPatch), opened once the log has
    // first loaded.
    bool patch_restored_ = false;
    // The Show menu: presets, toggles, pins and hidden, labels, and the
    // revision to start from (start_menu).
    rap::menu show_menu();
    rap::menu start_menu();
    rap::menu filter_menu();
    rap::menu header_menu();
    std::string filter_cue() const;

    rap::ui& ui_;
    static inline unsigned next_id = 0;
    std::string id_;
    std::shared_ptr<const repo_identity> identity_;  // never null
    // Expires with the log, for dialogs that outlive it (their reload).
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    // A git-svn repository's: whether git svn is installed, for SVN DCommit
    // (unset: not known yet, or not a git-svn repository).
    std::optional<bool> git_svn_ok_;
    repo repo_;  // UI-thread repository for details and file lists
    std::string path_;
    // The path the log was opened for, repository-relative, which the
    // history is limited to unless Show Whole Project; "" for the top.
    std::string rel_path_;
    log_model log_;
    std::unique_ptr<repo_worker> files_worker_;  // the selected commit's files
    changes_view files_;  // the selected commit's (or the working tree's) files
    // The window's lists use the panel's models, and a list tells its model
    // it's going as it goes: the tab goes after its window (log_window).
    std::unique_ptr<forge_panel> forge_panel_;
    std::function<void(std::vector<commit>)> picked_;
    std::string pick_purpose_;
    std::string pick_label_;  // OK's, while picking
    void update_pick_button();
    void show_pick_mode();
    // The widgets and what lives as long as they do, while there are any.
    std::unique_ptr<log_page> page_;
    // The page's callbacks, through on_page: run only until drop_page, as
    // its widgets may be there a while after (ui/page_guard.h).
    page_guard page_guard_;
    template <class F>
    auto on_page(F f) const
    {
        return page_guard_(as_tab(std::move(f)));
    }

    rap::date loaded_from_, loaded_to_;  // the dates loaded, without limits
    // The page's view as `view` has it (bind_page).
    void apply_view(const log_view_state& view);
    // The filter box's and path filter's text applied now, not after their
    // delay: for a page going.
    void flush_filters();
    // What the widgets say, kept here: the "Only changes to" box, the jump
    // combo's choice, and the text in the filter box (filter_.text is what's
    // applied) and the path filter box.
    bool only_path_ = true;
    int jump_type_ = 0;
    std::string search_text_;
    std::string path_filter_text_;
    // The preset chosen, while following a file's renames walks from HEAD
    // instead: restored after, and what's saved.
    std::optional<show_preset> refs_before_follow_;
    float lower_width_ = 0;
    void update_lower_width();
    void fit_files();

    // Options
    walk_options walk_options_;
    std::vector<std::string> ref_history_;  // refs picked, newest first
    log_filter filter_;
    bool show_unversioned_ = true;
    // Files outside the log's path in the file list [spec 1.9.5].
    file_view::unrelated_mode unrelated_ = file_view::gray_unrelated;
    // The file list's view from those and the path filter box.
    void update_file_view();
    std::optional<int64_t> since_, until_;  // explicit date limits
    // Reloading when something else changes the repository.
    void watch_repository();
    std::string repository_state() const;
    std::filesystem::path git_dir_, common_dir_;
    std::string state_;
    std::vector<std::unique_ptr<rap::sys::directory_watch>> watches_;
    std::shared_ptr<git_process> difftool_;
    std::shared_ptr<git_process> ref_command_;
    std::vector<std::unique_ptr<rebase_window>> rebases_;
    // `todo`: going on from a history edit's conflict, with its list.
    void open_rebase(const std::string& upstream, const rebase_todo* todo = nullptr);

    // -- History editing (history_actions.cpp) --------------------------------
    // The commit menu's Combine, Reword, Drop, Squash, Fixup, Amend, Move and
    // Undo last commit, greyed with why when they don't apply.
    void history_items(rap::menu&, const std::vector<size_t>& sel);
    // The leading remote's default branch, which edits never rewrite.
    std::string mainline_ref() const;
    // Dragging commits within the log: reordered on their branch, or, on
    // another branch's row, moved there (copied, with the copy key held).
    bool reorder_rows(const std::vector<size_t>& rows, size_t destination, rap::drop_action);
    // The drop onto another branch: a rebase shorthand (history_actions.cpp).
    void transplant_rows(const std::vector<oid>& commits,
                         const std::expected<branch_history, std::string>& source,
                         size_t destination, bool copy);
    using edit_maker = std::function<std::expected<history_edit, replay_failure>(const repo&)>;
    // The edit made on a worker, then the working tree asked about, then
    // applied there too; a conflict offers the rebase window with `fallback`.
    // `label` names it in the journal ("Reword 1a2b3c4d"; the title when
    // empty); `use`: a new step, or the journal's own undoing or redoing.
    // One at a time (git/history_writer.h): while one is outstanding,
    // another, Undo and Redo are refused, and their buttons greyed.
    // `finished`, when it started (true returned), gets whether the edit
    // was applied, before any message about it.
    bool start_history_edit(const std::string& title, edit_maker,
                            std::optional<rebase_todo> fallback = {}, std::string label = {},
                            journal_use use = journal_use::record,
                            std::function<void(bool applied)> finished = {});
    std::function<void(bool)> edit_finished_;  // the outstanding edit's
    void edit_finished(bool applied);
    void history_replayed(const std::string& title, std::expected<history_edit, replay_failure>,
                          tree_effect, std::optional<rebase_todo> fallback, std::string label,
                          journal_use);
    void apply_history_edit(const std::string& title, history_edit, bool stash, std::string label,
                            journal_use);
    void history_applied(const history_outcome&);
    bool history_edit_busy() const { return edit_writer_ && edit_writer_->busy(); }
    // Claims the writer for a journaled write (a history edit, Undo or Redo,
    // a ref command with a journal label); false, said, while one is
    // outstanding.
    bool claim_history_writer(const std::string& title);
    // Notices of writes that ended after a window on this repository closed
    // [util/notices.h], shown once.
    void show_notices();
    // The claimed edit given up before anything was written.
    void cancel_history_edit();
    // A question first when the commits are on the upstream already;
    // `declined` when it's answered No.
    void confirm_history_edit(const std::string& title, const std::string& question, bool pushed,
                              const branch_history&, std::function<void()> go,
                              std::function<void()> declined = {});
    // Amend with changes: the Commit dialog, amending `into`.
    void open_amend_with_changes(const branch_history&, const oid& into, bool pushed);
    std::string pushed_warning(const branch_history&) const;
    void offer_force_push(const history_edit&);
    // -- Undo and Redo: what this window did to the refs (history edits,
    // labels dragged, branches and tags deleted), the buttons top left and
    // Ctrl+Z / Ctrl+Y in the commit list.
    ref_journal journal_;
    // After the journal, so gone first (waiting for a write under way).
    std::unique_ptr<history_writer> edit_writer_;
    void step_journal(bool redo);
    void update_undo_buttons();
    static rap::icon undo_icon(bool redo);
    std::vector<oid> history_;  // selection history, for the "Selection History" jump
    // The selected commit's author, top right of the details [spec 1.2].
    void show_avatar(const commit*);
    std::shared_ptr<rap::image> avatar_;
    avatars avatars_{ui_};

    // The selection across a reload (or a page built again): put back once
    // loading finishes.
    std::optional<kept_selection> kept_;
    // A page built while loading: what's selected is shown once it's loaded.
    bool show_selected_ = false;
    // One rule wherever the rows are repopulated (a filter, a reload): the
    // selection kept, and the current row left where it was on screen, or
    // centred when it can't be.
    std::optional<kept_selection> keep_selection() const;
    void put_back(const kept_selection&);
    size_t history_pos_ = 0;
    bool navigating_ = false;
};

// After the class, where guarded() and on_page() have their return types.
inline std::function<void()> log_tab::later_for_tests(std::function<void()> f) const
{
    return guarded(std::move(f));
}

inline rap::list::cell_drag log_tab::tab_drag(rap::list::cell_drag d) const
{
    if (d.begin) d.begin = on_page(std::move(d.begin));
    if (d.can_drop) d.can_drop = on_page(std::move(d.can_drop));
    if (d.drop) d.drop = on_page(std::move(d.drop));
    return d;
}

}  // namespace tortilla
