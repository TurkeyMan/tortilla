// The Log dialog's commit-list context menu and the actions behind it
// [spec 1.11]. Actions shell out to git and show their output in the
// progress dialog, as TortoiseGit does, then reload the log.
#include "log_tab.h"
#include "log_window.h"

#include "branch/browse_refs.h"
#include "branch/create_ref_dialog.h"
#include "branch/merge_dialog.h"
#include "branch/switch_dialog.h"
#include "changes/changed_files_window.h"
#include "changes/cleanup_dialog.h"
#include "changes/commit_window.h"
#include "log/bisect_dialog.h"
#include "log/reflog_window.h"
#include "log/show_dialogs.h"
#include "remote/pull_fetch_dialog.h"
#include "remote/push_dialog.h"
#include "ui/merge_pr_dialog.h"
#include "ui/pull_request_dialog.h"
#include "ui/windows.h"

#include "git/command.h"
#include "git/diff_tool.h"
#include "git/submodule.h"
#include "git/temp_files.h"
#include "i18n.h"
#include "settings.h"
#include "ui/compare.h"
#include "ui/diff_window.h"
#include "ui/export_dialog.h"
#include "ui/menu_items.h"
#include "ui/menu_text.h"
#include "ui/modal_dialogs.h"
#include "ui/progress_dialog.h"
#include "ui/repo_browser.h"
#include "ui/repo_icon.h"
#include "ui/reset_dialog.h"
#include "ui/stash_dialog.h"
#include "ui/submodule_dialogs.h"
#include "ui/svn_dialogs.h"
#include "util/calendar.h"

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <thread>

namespace tortilla
{
namespace
{

using rap::menu;
using rap::menu_item;
using arg_list = std::vector<std::string>;
namespace fs = std::filesystem;

enum copy_format
{
    copy_full,
    copy_full_no_paths,
    copy_hash,
    copy_authors,
    copy_author_names,
    copy_author_emails,
    copy_subjects,
    copy_messages,
    copy_ref_names,
};

std::string short_subject(const commit& c)
{
    return c.summary.size() > 20 ? c.summary.substr(0, 20) + "..." : c.summary;
}

std::string format_time(int64_t time, int offset_minutes)
{
    std::time_t t = time + int64_t(offset_minutes) * 60;
    std::tm tm = utc_calendar(t);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

// The ref a branch, tag or update-ref command changes, full name; nullopt
// for any other (a push deleting a remote's branch isn't the journal's).
std::optional<std::string> ref_changed_by(const arg_list& args)
{
    if (args.empty()) return std::nullopt;
    const std::string_view verb = args[0];
    if (verb != "branch" && verb != "tag" && verb != "update-ref") return std::nullopt;
    for (size_t i = 1; i < args.size(); ++i)
    {
        if (args[i].starts_with('-'))
        {
            if (args[i] == "-m") ++i;  // its message
            continue;
        }
        if (verb == "branch") return "refs/heads/" + args[i];
        if (verb == "tag") return "refs/tags/" + args[i];
        return args[i];
    }
    return std::nullopt;
}

}  // namespace

void log_tab::run_git_commands(const std::string& title, std::vector<arg_list> commands)
{
    run_progress_dialog(ui_, parent(), title, repo_.workdir(), std::move(commands),
                        guarded([this](bool) { reload(); }));
}

void log_tab::run_ref_commands(const std::string& title, std::vector<arg_list> commands,
                               std::string label)
{
    if (label.empty())
        return run_quietly(title, std::move(commands),
                           [this](bool, const std::string&) { refs_changed(); });
    // A journal step: through the history writer, one write at a time, so
    // it never lands under an Undo or Redo under way, and its outcome is
    // recorded whatever comes after. What moved is a step, even when a
    // later command failed.
    if (!claim_history_writer(title)) return;
    std::vector<std::string> refs;
    for (const arg_list& args : commands)
        if (auto name = ref_changed_by(args)) refs.push_back(*name);
    edit_writer_->run_commands(
        title, label, std::move(commands), std::move(refs),
        [this](const history_outcome& o)
        {
            update_undo_buttons();
            if (!o.applied)
                show_message(ui_, parent(),
                             {.icon = rap::message_spec::icon::error,
                              .title = o.title,
                              .text = rap::i18n::format(_("{0} failed."), o.title),
                              .detail = o.applied.error().message});
            refs_changed();
        });
}

void log_tab::run_quietly(const std::string& title, std::vector<arg_list> commands,
                          std::function<void(bool ok, const std::string& output)> after,
                          bool show_failure, git_prompts prompts)
{
    // One after another; the first failure stops the rest.
    struct command_run
    {
        std::vector<arg_list> commands;
        size_t next = 0;
        std::string output;
    };
    auto run = std::make_shared<command_run>(command_run{std::move(commands)});
    auto step = std::make_shared<std::function<void()>>();
    *step = [this, title, run, after, show_failure, prompts,
             weak_step = std::weak_ptr<std::function<void()>>(step)]
    {
        if (run->next == run->commands.size())
        {
            ref_command_.reset();
            if (after) after(true, run->output);
            return;
        }
        const arg_list& args = run->commands[run->next++];
        run->output += command_line(args) + "\n";
        auto self = weak_step.lock();
        ref_command_ = git_process::start(
            ui_, repo_.workdir(), args, [run](const std::string& chunk) { run->output += chunk; },
            [this, title, run, self, after, show_failure](int code)
            {
                if (code == 0) return (*self)();
                ref_command_.reset();
                if (show_failure)
                    show_message(ui_, parent(),
                                 {.icon = rap::message_spec::icon::error,
                                  .title = title,
                                  .text = rap::i18n::format(_("{0} failed."), title),
                                  .detail = run->output});
                if (after) after(false, run->output);  // an earlier command may have succeeded
            },
            git_output::all, prompts);
    };
    (*step)();
}

void log_tab::refs_changed()
{
    log_.refresh_refs(
        [this](bool reload_needed)
        {
            if (reload_needed) return reload();
            update_ref_button();
            update_pull_requests();
            if (pr_watch_) pr_watch_->nudge();  // a push or fetch may have changed them
            recheck_changes();
            if (!page_) return;
            if (auto sel = page_->commit_list->selection(); sel.size() == 1)
                show_commit(sel.front());
        });
}

void log_tab::confirm_then_run(const std::string& question, const std::string& title,
                               std::vector<arg_list> commands, std::string label)
{
    show_message(ui_, parent(),
                 {.icon = rap::message_spec::icon::question,
                  .title = title,
                  .text = question,
                  .buttons = {rap::dialog_role::yes, rap::dialog_role::no}},
                 guarded(
                     [this, title, commands, label](rap::dialog_role r)
                     {
                         if (r != rap::dialog_role::yes) return;
                         // Deleting local branches and tags only touches refs.
                         const bool refs_only = std::ranges::all_of(
                             commands,
                             [](const arg_list& a) {
                                 return !a.empty() &&
                                        (a[0] == "branch" || a[0] == "tag" || a[0] == "update-ref");
                             });
                         if (refs_only)
                             run_ref_commands(title, commands, label);
                         else
                             run_git_commands(title, commands);
                     }));
}

// Comparing revisions with the tool the Diff Viewer page chose (compare.h).
// A log of a path compares that path, as TortoiseGit's does. Otherwise,
// several files open the Changed Files window, to compare each on its own
// (a file-by-file tool would show them one after another, each waiting on
// the last); one goes straight to the tool.
void log_tab::difftool(std::vector<std::string> revisions, std::vector<std::string> paths)
{
    if (paths.empty() && path_limited()) paths = {rel_path_};
    if (paths.empty() && !revisions.empty() && revisions.size() <= 2)
    {
        const std::string from = revisions[0], to = revisions.size() > 1 ? revisions[1] : "";
        // The list alone (stopping before the line counts): a tree diff.
        std::vector<file_change> files;
        (void)repo_.changes_between(
            from, to,
            {.listed = [&](const std::vector<file_change>& f) { files = f; },
             .stop = [] { return true; }});
        if (files.size() > 1)
        {
            keep_dialog(changed_files_window::open(ui_, repo_location(), from, to));
            return;
        }
        if (files.size() == 1)
        {
            // Both names for a rename, so git pairs them.
            if (!files.front().old_path.empty()) paths.push_back(files.front().old_path);
            paths.push_back(files.front().path);
        }
    }
    difftool_ =
        compare_revisions(ui_, parent(), repo_.workdir(), std::move(revisions), std::move(paths),
                          guarded([this] { open_settings(settings_page::diff_viewer); }));
}

menu log_tab::context_menu(std::optional<size_t> clicked)
{
    if (!page_) return {};
    auto sel = page_->commit_list->selection();
    if (sel.empty()) return {};

    const bool has_wc = !repo_.bare();
    const repo::repo_state state = repo_.state();
    const bool merging = state == repo::repo_state::merge;
    const bool bisecting = state == repo::repo_state::bisect;
    // In the progress dialog, where git says how many revisions are left;
    // the log reloads after, to show the new HEAD and git's bisect labels.
    auto bisect = [this](bisect_step step, std::vector<std::string> revs)
    {
        run_bisect(ui_, parent(), repo_.workdir(), step, std::move(revs),
                   guarded([this](bool) { reload(); }));
    };
    const std::string current = repo_.head_name();
    const std::string cur = "\"" + menu_text(current) + "\"";
    bool has_stash = false;
    for (size_t row = 0; row < log_.row_count() && !has_stash; ++row)
        if (auto* refs = log_.refs_of(row))
            for (auto& r : *refs) has_stash = has_stash || r.kind == ref_kind::stash;
    (void)clicked;

    menu m;

    if (sel.size() == 1)
    {
        size_t row = sel.front();
        const commit* c = log_.commit(row);
        bool wc = !c;
        bool head = log_.is_head(row);
        const std::vector<ref>* refs = log_.refs_of(row);
        // Right-clicked on a label: the menu is about that one ref.
        std::vector<ref> clicked_only;
        if (refs && clicked_ref_)
            for (const ref& r : *refs)
                if (r.full_name == *clicked_ref_)
                {
                    clicked_only = {r};
                    refs = &clicked_only;
                    break;
                }
        bool is_stash = false;
        if (refs)
            for (auto& r : *refs) is_stash = is_stash || r.kind == ref_kind::stash;
        std::string hash = c ? c->id.hex() : "";

        // Group A: diffs
        if (wc)
        {
            m.push_back(item(_("C_ommit..."), "commit",
                             [this] { keep_dialog(commit_window::open(ui_, {repo_.workdir()})); }));
            if (merging)
                m.push_back(item(_("Abort _Merge"), "merge", [this]
                                 { keep_dialog(abort_merge_dialog::open(ui_, repo_.workdir())); }));
            m.push_back(item(_("Show changes as _unified diff"), "diff",
                             [this]
                             {
                                 show_unified_diff(ui_, _("Working tree changes"), repo_.workdir(),
                                                   {"diff", "HEAD"});
                             }));
            m.push_back(item(_("_Compare with previous revision"), "prevdiff", [this] { difftool({"HEAD"}); }));
        }
        else
        {
            if (has_wc)
                m.push_back(item(_("Compare with _working tree"), "diff", [this, hash] { difftool({hash}); }));
            if (c->parents.size() > 1)
            {
                menu_item udiff{.label = _("_Unified diff with"), .icon = menu_icon("diff")};
                menu_item compare{.label = _("_Compare with previous revision"), .icon = menu_icon("prevdiff")};
                for (size_t i = 0; i < c->parents.size(); ++i)
                {
                    std::string p = c->parents[i].hex();
                    std::string label = rap::i18n::format(_("Parent {0}: "), i + 1);
                    if (auto prow = log_.row_of(c->parents[i]))
                        label += "\"" + menu_text(short_subject(*log_.commit(*prow))) + "\" ";
                    label += "(" + c->parents[i].hex(8) + ")";
                    udiff.children.push_back(item(label,
                                                  [this, p, hash]
                                                  {
                                                      show_unified_diff(ui_, hash.substr(0, 8),
                                                                        repo_.workdir(),
                                                                        {"diff", p, hash});
                                                  }));
                    compare.children.push_back(
                        item(label, [this, p, hash] { difftool({p, hash}); }));
                }
                if (has_wc) m.push_back(std::move(udiff));
                m.push_back(std::move(compare));
            }
            else
            {
                if (has_wc)
                    m.push_back(item(_("Show changes as _unified diff"), "diff",
                                     [this, hash]
                                     {
                                         show_unified_diff(ui_, hash.substr(0, 8), repo_.workdir(),
                                                           {"show", "--format=fuller", hash});
                                     }));
                if (!c->parents.empty())
                    m.push_back(item(_("_Compare with previous revision"), "prevdiff",
                                     [this, hash] { difftool({hash + "^", hash}); }));
            }
        }
        if (!wc)
        {
            if (refs && !is_stash)
            {
                // From the row's ref, so the new log follows that branch or
                // tag; with several, the one to walk from is picked.
                if (refs->size() == 1)
                    m.push_back(item(_("Show log..."), "log",
                                     [this, r = refs->front().full_name] { show_log_at(r); }));
                else
                {
                    menu_item sub{.label = _("Show log..."), .icon = menu_icon("log")};
                    for (const ref& r : *refs)
                        sub.children.push_back(item(menu_text(r.name), [this, full = r.full_name]
                                                    { show_log_at(full); }));
                    m.push_back(std::move(sub));
                }
            }
            // At this commit, from the path the log is limited to.
            m.push_back(item(
                _("_Browse repository"), "repobrowser",
                [this, hash]
                {
                    const std::string from =
                        path_limited()
                            ? rap::sys::path_to_utf8(rap::sys::path_from_utf8(repo_.workdir()) /
                                                     rap::sys::path_from_utf8(rel_path_))
                            : repo_location();
                    auto b = repo_browser::open(ui_, from, hash);
                    if (!b)
                        return show_message(ui_, parent(),
                                            {.icon = rap::message_spec::icon::error,
                                             .title = "Tortilla",
                                             .text = b.error()});
                    windows::keep(std::move(*b));
                }));
            m.push_back(item(_("Show branches this commit is _on"),
                             [this, c] { show_branches_containing(*c); }));
        }
        separator(m);

        // Group B: stash
        if (wc && !merging) m.push_back(item(_("Stash changes..."), "stashsave", [this] { stash_changes(); }));
        if ((wc || is_stash) && has_stash)
        {
            m.push_back(
                item(_("Stash Pop"), "stashpop", [this] { run_git_commands(_("Stash Pop"), {{"stash", "pop"}}); }));
            m.push_back(
                item(_("Stash List"), "stashlist", [this]
                     { keep_dialog(reflog_window::open(ui_, repo_.workdir(), "refs/stash")); }));
        }
        separator(m);

        // Group C: bisect. A row git has already marked isn't offered again;
        // the working tree row marks HEAD, which is git's default.
        bool bisect_ref = false;
        if (const std::vector<ref>* all = log_.refs_of(row))
            for (const ref& r : *all)
                bisect_ref = bisect_ref || r.full_name.starts_with("refs/bisect/");
        if (bisecting && !bisect_ref)
        {
            std::vector<std::string> revs;
            if (!wc) revs.push_back(hash);
            m.push_back(
                item(_("Bisect good"), "bisect", [bisect, revs] { bisect(bisect_step::good, revs); }));
            m.push_back(item(_("Bisect bad"), "bisect", [bisect, revs] { bisect(bisect_step::bad, revs); }));
            m.push_back(
                item(_("Bisect skip"), "bisect", [bisect, revs] { bisect(bisect_step::skip, revs); }));
        }
        if (wc && bisecting)
            m.push_back(item(_("Bisect reset"), "bisect", [bisect] { bisect(bisect_step::reset, {}); }));
        separator(m);

        // Group D: working tree row
        if (wc)
        {
            if (!merging)
                m.push_back(
                    item(_("_Pull..."), "pull", [this]
                         { keep_dialog(pull_fetch_dialog::open(ui_, repo_.workdir(), true)); }));
            m.push_back(
                item(_("F_etch..."), "fetch", [this]
                     { keep_dialog(pull_fetch_dialog::open(ui_, repo_.workdir(), false)); }));
            if (has_submodules(repo_.workdir()))
                m.push_back(item(_("Submodule Update"), "subupdate",
                                 [this]
                                 {
                                     update_submodules(ui_, parent(), repo_.workdir(),
                                                       repo_.workdir(),
                                                       guarded([this](bool) { reload(); }));
                                 }));
            separator(m);
            m.push_back(item(_("_Clean up..."), "cleanup",
                             [this]
                             {
                                 clean_up(ui_, parent(), {repo_.workdir()},
                                          guarded([this](bool) { reload(); }));
                             }));
            separator(m);
        }

        // Group E: commit rows
        if (!wc)
        {
            std::vector<std::string> branches;
            if (refs)
                for (auto& r : *refs)
                    if (r.kind == ref_kind::local_branch && !r.current && r.worktree.empty())
                        branches.push_back(r.name);
            if (!branches.empty() && has_wc && !is_stash)
            {
                auto checkout = [this](const std::string& b)
                { run_git_commands(_("Switch/Checkout"), {{"checkout", b}}); };
                if (branches.size() == 1)
                    m.push_back(item(rap::i18n::format(_("_Switch/Checkout to \"{0}\""), menu_text(branches[0])), "switch",
                                     [checkout, b = branches[0]] { checkout(b); }));
                else
                {
                    menu_item sub{.label = _("_Switch/Checkout to"), .icon = menu_icon("switch")};
                    for (auto& b : branches)
                        sub.children.push_back(item(menu_text(b), [checkout, b] { checkout(b); }));
                    m.push_back(std::move(sub));
                }
            }
            if (!head && has_wc && !is_stash)
                m.push_back(item(_("Sw_itch/Checkout to this..."), "switch",
                                 [this, c]
                                 {
                                     keep_dialog(switch_dialog::open(ui_, repo_.workdir(),
                                                                     remote_or_hash(*c)));
                                 }));
            if (!is_stash)
            {
                m.push_back(
                    item(_("Create Br_anch at this version..."), "branch", [this, c] { create_branch(*c); }));
                m.push_back(item(_("Create _Tag at this version..."), "tag", [this, c] { create_tag(*c); }));
            }
            if (!is_stash) m.push_back(item(_("Edit _Notes"), [this, c] { edit_notes(*c); }));
            separator(m);

            // What changes the current branch, the most drastic last.
            if (!head && has_wc && !merging && !is_stash)
                m.push_back(item(_("Cherr_y Pick this commit..."), "patch",
                                 [this, hash]
                                 {
                                     confirm_then_run(
                                         rap::i18n::format(_("Cherry-pick {0} commit(s) onto the current branch?"), 1),
                                         _("Cherry Pick"), {{"cherry-pick", hash}});
                                 }));
            if (has_wc && !merging && !is_stash)
            {
                auto revert = [this, hash](std::optional<size_t> parent)
                {
                    arg_list args{"revert", "--no-edit"};
                    if (parent) args.insert(args.end(), {"-m", std::to_string(*parent + 1)});
                    args.push_back(hash);
                    confirm_then_run(rap::i18n::format(_("Revert the changes made by {0}?"), hash.substr(0, 8)),
                                     _("Revert"), {args});
                };
                if (c->parents.size() > 1)
                {
                    menu_item sub{.label = _("_Revert change by this commit"), .icon = menu_icon("revert")};
                    for (size_t i = 0; i < c->parents.size(); ++i)
                        sub.children.push_back(item(rap::i18n::format(_("Parent {0} ({1})"), i + 1,
                                                                      c->parents[i].hex(8)),
                                                    [revert, i] { revert(i); }));
                    m.push_back(std::move(sub));
                }
                else
                    m.push_back(item(_("_Revert change by this commit"), "revert", [revert] { revert({}); }));
            }
            if (!head && has_wc && !merging && !is_stash)
            {
                // Merge a branch at this commit by name, else the commit.
                std::string what = hash;
                if (refs)
                    for (auto& r : *refs)
                        if (r.kind == ref_kind::local_branch || r.kind == ref_kind::remote_branch ||
                            r.kind == ref_kind::tag)
                        {
                            what = r.full_name;
                            break;
                        }
                m.push_back(
                    item(rap::i18n::format(_("_Merge to {0}..."), cur), "merge", [this, c, what] { merge_from(*c, what); }));
            }
            if (!head && has_wc && !merging && !is_stash)
                m.push_back(item(rap::i18n::format(_("Rebase {0} onto this...(_G)"), cur), "rebase",
                                 [this, hash] { open_rebase(hash); }));
            if (has_wc && !is_stash)
                m.push_back(item(rap::i18n::format(_("R_eset {0} to this..."), cur), "revert", [this, c] { reset_to(*c); }));

            separator(m);
        }
    }
    else
    {
        // Two or more selected [spec 1.11]. sel is ascending: front() is the
        // newest row, back() the oldest.
        const commit* newest = log_.commit(sel.front());
        const commit* oldest = log_.commit(sel.back());
        bool contiguous = sel.back() - sel.front() + 1 == sel.size();
        if (newest && oldest)
        {
            std::string a = oldest->id.hex(), b = newest->id.hex();
            if (sel.size() == 2 || contiguous)
                m.push_back(item(_("_Compare revisions"), "diff", [this, a, b] { difftool({a, b}); }));
            if (sel.size() == 2)
            {
                if (has_wc)
                    m.push_back(item(_("Show changes as _unified diff"), "diff",
                                     [this, a, b]
                                     {
                                         show_unified_diff(ui_,
                                                           a.substr(0, 8) + ".." + b.substr(0, 8),
                                                           repo_.workdir(), {"diff", a, b});
                                     }));
                // A the older, B the newer: what B has that A hasn't, the
                // other way round, and what either has that the other hasn't.
                auto range = [&](const std::string& x, const char* dots, const std::string& y)
                {
                    m.push_back(item(rap::i18n::format(_("Show log of {0}"),
                                                       x.substr(0, 8) + dots + y.substr(0, 8)),
                                     "log", [this, r = x + dots + y] { show_log_at(r); }));
                };
                range(a, "..", b);
                range(b, "..", a);
                range(a, "...", b);
                m.push_back(
                    item(_("Comp_are change sets"), "diff", [this, a, b] { compare_change_sets(a, b); }));
            }
            separator(m);
            if (has_wc && !merging)
            {
                // Newest first, so later changes are undone before earlier ones.
                arg_list args{"revert", "--no-edit"};
                for (size_t r : sel)
                    if (const commit* c = log_.commit(r)) args.push_back(c->id.hex());
                m.push_back(item(_("_Revert changes by these commits"), "revert",
                                 [this, args]
                                 {
                                     const size_t n = args.size() - 2;
                                     confirm_then_run(
                                         rap::i18n::format(N_("Revert the changes made by {0} commit?",
                                                  "Revert the changes made by {0} commits?", n),
                                            n),
                                         _("Revert"), {args});
                                 }));
            }
            if (bisecting)
            {
                std::vector<std::string> revs;
                for (size_t r : sel)
                    if (const commit* c = log_.commit(r)) revs.push_back(c->id.hex());
                m.push_back(
                    item(_("Bisect skip"), "bisect", [bisect, revs] { bisect(bisect_step::skip, revs); }));
            }
            separator(m);
        }
    }

    // Commit rows, single or multi
    {
        std::vector<std::string> picks;  // oldest first
        bool any_head = false, any_stash = false;
        for (auto it = sel.rbegin(); it != sel.rend(); ++it)
            if (const commit* c = log_.commit(*it))
            {
                picks.push_back(c->id.hex());
                any_head = any_head || log_.is_head(*it);
                if (auto* refs = log_.refs_of(*it))
                    for (auto& r : *refs) any_stash = any_stash || r.kind == ref_kind::stash;
            }
        if (!picks.empty() && picks.size() == sel.size())
        {
            // One commit's is with the current branch's other actions.
            if (picks.size() > 1 && !any_head && has_wc && !merging)
            {
                arg_list args{"cherry-pick"};
                args.insert(args.end(), picks.begin(), picks.end());
                m.push_back(item(_("Cherr_y Pick selected commits..."), "patch",
                                 [this, args, n = picks.size()]
                                 {
                                     confirm_then_run(
                                         rap::i18n::format(_("Cherry-pick {0} commit(s) onto the current branch?"), n),
                                         _("Cherry Pick"), {args});
                                 }));
            }
            separator(m);
        }

        // Editing the branch's history in place (history_actions.cpp).
        history_items(m, sel);
        separator(m);

        // Taking it elsewhere.
        if (!picks.empty() && picks.size() == sel.size())
        {
            if (const commit* c1 = log_.commit(sel.front()); c1 && sel.size() == 1)
                m.push_back(item(_("E_xport this version..."), "export",
                                 [this, hash = c1->id.hex()]
                                 { export_revision(ui_, parent(), repo_.workdir(), hash); }));
            if (!any_stash && (sel.size() <= 2 || sel.back() - sel.front() + 1 == sel.size()))
            {
                // Two apart are taken as the range between them, as
                // TortoiseGit does.
                const commit* oldest = log_.commit(sel.back());
                patch_range range{.oldest = picks.front(),
                                  .newest = picks.back(),
                                  .oldest_is_root = oldest->parents.empty()};
                // Shown in the unified diff window. One commit saves as a
                // .patch named after the title; several as a series, a
                // numbered file each, into a folder.
                const bool series = picks.size() > 1;
                std::string title =
                    series ? picks.front().substr(0, 8) + ".." + picks.back().substr(0, 8)
                           : picks.front().substr(0, 8);
                m.push_back(item(_("_Format Patch..."), "formatpatch",
                                 [this, range, title, series]
                                 {
                                     std::function<void(rap::window*)> save;
                                     if (series)
                                         save = guarded([this, range](rap::window* viewer)
                                                        { save_patch_series(viewer, range); });
                                     show_unified_diff(ui_, title, repo_.workdir(),
                                                       format_patch_args(range), {},
                                                       std::move(save));
                                 }));
            }
            separator(m);
        }

        // Bisect start: the older of the two worked, the newer doesn't.
        if (sel.size() == 2 && picks.size() == 2 && !any_stash && has_wc && !merging && !bisecting)
        {
            m.push_back(item(_("Bisect start"), "bisect", [bisect, good = picks.front(), bad = picks.back()]
                             { bisect(bisect_step::start, {bad, good}); }));
            separator(m);
        }
    }

    // Single selection, part 2
    if (sel.size() == 1)
    {
        size_t row = sel.front();
        const std::vector<ref>* refs = log_.refs_of(row);
        // Right-clicked on a label: the menu is about that one ref.
        std::vector<ref> clicked_only;
        if (refs && clicked_ref_)
            for (const ref& r : *refs)
                if (r.full_name == *clicked_ref_)
                {
                    clicked_only = {r};
                    refs = &clicked_only;
                    break;
                }
        if (refs)
        {
            // The row's local branch, if it has one, is what's pushed.
            std::string local;
            for (const auto& r : *refs)
                if (r.kind == ref_kind::local_branch && local.empty()) local = r.name;
            m.push_back(item(_("Pus_h..."), "push", [this, local]
                             { keep_dialog(push_dialog::open(ui_, repo_.workdir(), local)); }));
            // A git-svn repository's: HEAD's commits to SVN.
            if (has_wc && git_svn_ok_)
                m.push_back(item(
                    *git_svn_ok_ ? std::string(_("SVN DCommit..."))
                                 : std::string(_("SVN DCommit... (git svn isn't installed)")),
                    [this]
                    {
                        // The log may close while it runs: asked for, not kept.
                        auto alive = std::weak_ptr<bool>(alive_);
                        svn_dcommit(
                            ui_, [this, alive] { return alive.lock() ? parent() : nullptr; },
                            repo_.workdir(),
                            [this, alive](bool)
                            {
                                if (alive.lock()) reload();
                            });
                    },
                    *git_svn_ok_));
            // The branch's pull request, or making one: the label clicked,
            // else the row's first branch.
            const ref* branch = nullptr;
            for (const auto& r : *refs)
                if ((r.kind == ref_kind::local_branch || r.kind == ref_kind::remote_branch) &&
                    (!branch ||
                     (branch->kind == ref_kind::remote_branch && r.kind == ref_kind::local_branch)))
                    branch = &r;
            if (branch) open_pull_request_menu(m, *branch);
        }
        if (log_.is_head(row) && has_wc && !merging)
            m.push_back(
                item(_("_Pull..."), "pull",
                     [this] { keep_dialog(pull_fetch_dialog::open(ui_, repo_.workdir(), true)); }));

        std::vector<const ref*> deletable;
        if (refs)
            for (auto& r : *refs)
                if (!r.current && r.worktree.empty()) deletable.push_back(&r);
        auto delete_args = [](const ref& r) -> arg_list
        {
            switch (r.kind)
            {
            case ref_kind::local_branch: return {"branch", "-D", r.name};
            case ref_kind::tag: return {"tag", "-d", r.name};
            case ref_kind::remote_branch:
            {
                auto slash = r.name.find('/');
                return {"push", r.name.substr(0, slash), "--delete", r.name.substr(slash + 1)};
            }
            case ref_kind::stash: return {"stash", "drop"};
            default: return {"update-ref", "-d", r.full_name};
            }
        };
        if (deletable.size() == 1)
        {
            const ref r = *deletable.front();  // a copy: `refs` may be this call's own
            // The stash label is the newest stash only: git stash drop takes that one.
            const bool stash = r.kind == ref_kind::stash;
            m.push_back(item(stash ? std::string(_("_Drop newest stash"))
                                   : rap::i18n::format(_("_Delete {0}"), menu_text(r.full_name)),
                             "remove", [this, r, delete_args, stash]
                             {
                                 confirm_then_run(
                                     stash ? std::string(_("Drop the newest stash (stash@{0})?"))
                                           : rap::i18n::format(_("Delete {0}?"), r.full_name),
                                     stash ? _("Drop stash") : _("Delete"), {delete_args(r)},
                                     rap::i18n::format(_("Delete {0}"), r.name));
                             }));
        }
        else if (deletable.size() > 1)
        {
            menu_item sub{.label = _("_Delete branch/tag"), .icon = menu_icon("remove")};
            std::vector<arg_list> all;
            for (const ref* r : deletable)
            {
                arg_list args = delete_args(*r);
                all.push_back(args);
                sub.children.push_back(item(
                    menu_text(r->full_name),
                    [this, args, full = r->full_name, name = r->name]
                    {
                        confirm_then_run(rap::i18n::format(_("Delete {0}?"), full), _("Delete"),
                                         {args}, rap::i18n::format(_("Delete {0}"), name));
                    }));
            }
            sub.children.push_back(
                item(_("All"),
                     [this, all]
                     {
                         confirm_then_run(
                             rap::i18n::format(
                                 N_("Delete {0} ref?", "Delete {0} refs?", all.size()), all.size()),
                             _("Delete"), all,
                             rap::i18n::format(N_("Delete {0} ref", "Delete {0} refs", all.size()),
                                               all.size()));
                     }));
            m.push_back(std::move(sub));
        }

        // The label clicked (or the row's one branch): pinned, hidden, and
        // another worktree's to open.
        const ref* branch = nullptr;
        if (refs)
            for (const ref& r : *refs)
                if (r.kind == ref_kind::local_branch || r.kind == ref_kind::remote_branch)
                {
                    if (branch)
                    {
                        branch = nullptr;
                        break;
                    }
                    branch = &r;
                }
        if (branch)
        {
            const ref r = *branch;  // a copy: `refs` may be this call's own
            if (!r.worktree.empty())
            {
                const std::string folder =
                    rap::sys::path_to_utf8(rap::sys::path_from_utf8(r.worktree).filename());
                m.push_back(item(rap::i18n::format(_("Open _worktree “{0}”"), menu_text(folder)), "worktreelist",
                                 [this, path = r.worktree] { open_worktree(path); }));
            }
            const bool pinned = log_.pinned(r);
            m.push_back(item(pinned ? _("U_npin") : _("_Pin: always show"),
                             [this, r, pinned] { set_pinned(r, !pinned); }));
            m.push_back(item(_("_Hide branch"), [this, r] { hide_branch(r); }));
        }
        separator(m);
    }

    // Always present
    menu_item copy{.label = _("Copy to clipboard")};
    auto copy_item = [this, sel](const char* label, int format)
    { return item(label, [this, sel, format] { copy_to_clipboard(sel, format); }); };
    copy.children = {copy_item(_("Full data"), copy_full),
                     copy_item(_("Full commit data without changed paths"), copy_full_no_paths),
                     copy_item(_("SHA-1"), copy_hash),
                     copy_item(_("Authors (full)"), copy_authors),
                     copy_item(_("Author names"), copy_author_names),
                     copy_item(_("Author email addresses"), copy_author_emails),
                     copy_item(_("Subjects"), copy_subjects),
                     copy_item(_("Messages"), copy_messages)};
    if (sel.size() == 1 && log_.refs_of(sel.front()))
        copy.children.push_back(copy_item(_("Tag/branch names"), copy_ref_names));
    m.push_back(std::move(copy));
    // Without git: what reads in process stays; the rest is greyed.
    grey_without_git(m, {_("Show changes as _unified diff"), _("_Unified diff with"),
                         _("Show log..."), _("Show log of {0}"), _("_Browse repository"),
                         _("Stash List"), _("Copy to clipboard"),
                         _("Show branches this commit is _on"), _("Open _worktree “{0}”"),
                         _("U_npin"), _("_Pin: always show"), _("_Hide branch")});
    return m;
}

// Clipboard formats [GLLB:2378-2492].
void log_tab::copy_to_clipboard(const std::vector<size_t>& rows, int format)
{
    std::string out;
    for (size_t row : rows)
    {
        const commit* c = log_.commit(row);
        if (!c) continue;
        switch (format)
        {
        case copy_full:
        case copy_full_no_paths:
        {
            out += rap::i18n::format(_("Revision: {0}"), c->id.hex()) + "\n";
            out += rap::i18n::format(_("Author: {0}"), c->author + " <" + c->email + ">") + "\n";
            out += rap::i18n::format(_("Date: {0}"), format_time(c->time, c->offset_minutes)) + "\n";
            out += std::string(_("Message:")) + "\n" + c->message;
            if (!out.ends_with('\n')) out += '\n';
            out += "----\n";
            if (format == copy_full)
                if (auto files = repo_.changes(c->id))
                    for (auto& f : *files)
                    {
                        out += file_model::status_name(f.status) + ": " + f.path;
                        if (!f.old_path.empty()) out += " " + rap::i18n::format(_("(from {0})"), f.old_path);
                        out += "\n";
                    }
            out += "\n";
            break;
        }
        case copy_hash: out += c->id.hex() + "\n"; break;
        case copy_authors: out += c->author + " <" + c->email + ">\n"; break;
        case copy_author_names: out += c->author + "\n"; break;
        case copy_author_emails: out += c->email + "\n"; break;
        case copy_subjects: out += "* " + c->summary + "\n\n"; break;
        case copy_messages: out += "* " + c->message + "\n\n"; break;
        case copy_ref_names:
            if (auto* refs = log_.refs_of(row))
                for (auto& r : *refs) out += r.name + "\n";
            break;
        }
    }
    ui_.set_clipboard(out);
}

void log_tab::show_branches_containing(const commit& c)
{
    // In process (the message waits for it), as git branch -a --contains.
    show_message(ui_, parent(),
                 {.icon = rap::message_spec::icon::info,
                  .title = _("Branches"),
                  .text = rap::i18n::format(_("Branches containing {0}:"), c.id.hex(8)),
                  .detail = repo_.branches_containing(c.id)});
}

// TortoiseGit's Create Branch dialog, reduced to the common options.
// `name`, `switch_to` and `start_point` prefill it (a remote branch
// double-clicked: its local name, switch ticked, the remote branch as the
// start point so the new branch tracks it).
void log_tab::create_branch(const commit& c, const std::string& name, bool switch_to,
                            const std::string& start_point)
{
    keep_dialog(create_ref_dialog::open(ui_, repo_.workdir(), false,
                                        start_point.empty() ? remote_or_hash(c) : start_point, name,
                                        switch_to));
}

// TortoiseGit's Stash Save: a message, and whether untracked files go too
// (off, as git's own default: they may be build output or downloads, and
// a stash of thousands of files is slow to show and to apply).
void log_tab::stash_changes()
{
    tortilla::stash_changes(ui_, parent(), repo_.workdir(), guarded([this](bool) { reload(); }));
}

void log_tab::create_tag(const commit& c)
{
    keep_dialog(create_ref_dialog::open(ui_, repo_.workdir(), true, remote_or_hash(c)));
}

// The base the log's Create Branch, Create Tag and Switch/Checkout to this
// start from: the row's first remote branch, else the commit [spec 8.6].
std::string log_tab::remote_or_hash(const commit& c)
{
    if (auto row = log_.row_of(c.id))
        if (const auto* refs = log_.refs_of(*row))
            for (const auto& r : *refs)
                if (r.kind == ref_kind::remote_branch) return r.full_name;
    return c.id.hex();
}

// A shared dialog opened from the log: the log reloads after it acts, if
// it's still open.
template <class Dialog>
void log_tab::keep_dialog(std::expected<std::unique_ptr<Dialog>, std::string> d)
{
    if (!d)
    {
        show_message(
            ui_, parent(),
            {.icon = rap::message_spec::icon::error, .title = "Tortilla", .text = d.error()});
        return;
    }
    auto reload_if_open = [this, alive = std::weak_ptr<bool>(alive_)]
    {
        if (alive.lock()) reload();
    };
    // After the dialog acts, or as it closes having changed something (the
    // Commit dialog's commit): never for one only looked at and closed.
    if constexpr (requires { (*d)->on_done(reload_if_open); })
    {
        (*d)->on_done(reload_if_open);
        windows::keep(std::move(*d));
    }
    else
        windows::keep(std::move(*d), std::function<void(bool)>(
                                         [reload_if_open](bool changed)
                                         {
                                             if (changed) reload_if_open();
                                         }));
}

void log_tab::move_ref(const ref& ref, const commit& target)
{
    if (ref.current) return reset_to(target);
    auto from = repo_.resolve(ref.full_name + "^{commit}");
    if (!from || *from == target.id) return;
    const std::string to = target.id.hex();
    auto describe = [&](const oid& id)
    {
        const commit* c = nullptr;
        if (auto row = log_.row_of(id)) c = log_.commit(*row);
        return id.hex(8) + (c ? " \u201c" + c->summary + "\u201d" : "");
    };
    const bool tag = ref.kind == ref_kind::tag;
    std::string text = rap::i18n::format(tag ? _("Move tag {0}\nfrom {1}\nto {2}?") : _("Move branch {0}\nfrom {1}\nto {2}?"),
                          ref.name, describe(*from), describe(target.id));
    std::string detail;
    if (tag)
        detail = _("Anyone who already fetched the tag keeps the old one.");
    else if (repo_.is_ancestor(*from, target.id))
        detail = rap::i18n::format(_("A fast-forward: {0} gains commits and loses none."), ref.name);
    else
    {
        // What it loses, in process: rev-list --count and log --max-count=6
        // of to..from.
        const auto dest = repo_.resolve(to);
        const std::vector<oid> lost = dest ? repo_.rev_list({*from}, {*dest}) : std::vector<oid>{};
        std::string some;
        for (size_t i = 0; i < lost.size() && i < 6; ++i)
        {
            const auto c = repo_.lookup(lost[i]);
            some += repo_.short_id(lost[i]) + " " + (c ? c->summary : std::string()) + "\n";
        }
        detail = rap::i18n::format(_("{0} will no longer contain {1} commit(s):\n{2}"
                                     "(They stay reachable from the reflog for a while.)"),
                                   ref.name, dest ? std::to_string(lost.size()) : _("some"), some);
    }

    arg_list args;
    if (!tag)
        args = {"branch", "--force", ref.name, to};
    else if (ref.annotated)
    {
        // Keeping it annotated: same message on the new commit.
        const auto msg = repo_.tag_message(ref.name);
        args = {"tag", "--force", "-a", ref.name, to, "-m", msg ? *msg : ref.name};
    }
    else
        args = {"tag", "--force", ref.name, to};

    const std::string title = tag ? _("Move Tag") : _("Move Branch");
    show_message(ui_, parent(),
                 {.icon = rap::message_spec::icon::question,
                  .title = title,
                  .text = text,
                  .detail = detail,
                  .buttons = {rap::dialog_role::ok, rap::dialog_role::cancel}},
                 guarded(
                     [this, title, args,
                      label = rap::i18n::format(_("Move {0}"), ref.name)](rap::dialog_role r)
                     {
                         if (r == rap::dialog_role::ok) run_ref_commands(title, {args}, label);
                     }));
}

// A right-click on a label makes the menu about that label (checkout,
// delete) rather than offering every label on the commit; one on a label's
// pull request part (its "#12" and mark), the PR's.
menu log_tab::cell_menu(size_t row, size_t column, rap::point_f at)
{
    if (column == log_model::message)
    {
        if (auto ref = log_.pr_at(row, at.x))
            if (const open_pr* p = pull_request_of(*ref)) return pull_request_items(*p);
        if (auto ref = log_.label_at(row, at.x)) clicked_ref_ = ref->full_name;
    }
    menu m = context_menu(row);
    clicked_ref_.reset();
    return m;
}

void log_tab::row_activated(size_t row)
{
    // A double-click on a label (its press was just now, on this row).
    auto press = std::exchange(page_->last_label_press, std::nullopt);
    if (!press || press->row != row ||
        std::chrono::steady_clock::now() - press->at > std::chrono::seconds(1))
        return;
    const std::vector<ref>* refs = log_.refs_of(row);
    const commit* c = log_.commit(row);
    if (!refs || !c) return;
    for (const ref& r : *refs)
    {
        if (r.full_name != press->full_name) continue;
        // Checked out in another worktree: can't be here too; that
        // worktree's log instead.
        if (!r.worktree.empty()) return open_worktree(r.worktree);
        if (r.kind == ref_kind::local_branch && !r.current) switch_to(r.name, false);
        if (r.kind == ref_kind::tag)
        {
            // A tag isn't a branch: checking it out detaches HEAD, so ask.
            const std::string t = "\u201c" + r.name + "\u201d";
            choose(
                rap::i18n::format(_("Switch to {0}"), r.name),
                rap::i18n::format(_("What would you like to do with the tag {0}?"), t),
                {{rap::i18n::format(_("_Check out {0} (detached)"), menu_text(r.name)),
                  _("To look at or build that version; new commits there aren't on any branch."),
                  [this, name = r.name] { switch_to(name, true); }},
                 {_("Create a _branch there and switch to it..."),
                  _("For working from that version: the new branch starts at the tag."),
                  [this, commit = *c, name = r.name] { create_branch(commit, "", true, name); }}});
        }
        if (r.kind == ref_kind::remote_branch)
        {
            // origin/feature -> a local "feature" tracking it, switched to;
            // with a local "feature" already there, that's switched to (as
            // git switch feature does).
            const size_t slash = r.name.find('/');
            const std::string local =
                slash == std::string::npos ? r.name : r.name.substr(slash + 1);
            if (repo_.resolve("refs/heads/" + local))
                switch_to(local, false);
            else
                create_branch(*c, local, true, r.name);
        }
        return;
    }
}

// A dialog of choices, each a button with a line saying what it does:
// choosing one closes the dialog, then acts.
void log_tab::choose(const std::string& title, const std::string& question,
                     std::vector<choice> choices, std::function<void()> cancelled)
{
    struct state
    {
        std::unique_ptr<rap::window> window;
        bool chosen = false;
    };
    auto st = std::make_shared<state>();
    std::weak_ptr<state> weak = st;
    using namespace rap::layout;
    std::vector<rap::node> rows{label{question}};
    for (choice& c : choices)
    {
        rows.push_back(button{c.label}.on_click(
            [&ui = ui_, weak, act = guarded(std::move(c.act))]() mutable
            {
                auto s = weak.lock();
                if (!s) return;
                s->chosen = true;
                s->window->close();
                ui.post([s] {});  // destroyed after this click returns
                act();
            }));
        rows.push_back(label{"   " + c.description});
    }
    rows.push_back(buttons{cancel});
    // A box from a list built at run time (VBox{...} takes a fixed list).
    rap::node box{rap::spec::box{rap::orientation::vertical, std::move(rows), false, {}}, {}};
    st->window = create_window(ui_, dialog{title, {std::move(box)}}.resizable(false), parent());
    if (cancelled) cancelled = guarded(std::move(cancelled));
    st->window->on_finished(
        [&ui = ui_, st, cancelled = std::move(cancelled)](rap::dialog_role) mutable
        {
            if (!st) return;  // fired once only
            auto keep = std::move(st);
            if (!keep->chosen && cancelled) cancelled();
            ui.post([keep] {});
        });
    st->window->show();
}

// Switching to a branch, or to a tag or commit (`detach`). A clean working
// tree just switches; uncommitted changes (tracked files: untracked ones
// stay put either way) ask what to do with them.
void log_tab::switch_to(const std::string& target, bool detach)
{
    git_result dirty = run_git(repo_.workdir(), {"status", "--porcelain", "--untracked-files=no"},
                               git_output::stdout_only);
    if (dirty.ok() && dirty.output.empty()) return run_switch(target, detach, switch_mode::plain);
    const std::string t = "\u201c" + target + "\u201d";
    choose(
        rap::i18n::format(_("Switch to {0}"), target),
        rap::i18n::format(_("You have uncommitted changes. What should happen to them when switching to {0}?"), t),
        {{_("_Stash them, then switch"), _("The stash stays with this commit, ready when you come back."),
          [this, target, detach] { run_switch(target, detach, switch_mode::stash); }},
         {_("_Bring them along"),
          rap::i18n::format(_("Merged into {0} where it differs; conflicts, if any, are left marked in the files."), t),
          [this, target, detach] { run_switch(target, detach, switch_mode::bring_along); }},
         {_("_Discard them and switch"), _("Your uncommitted changes are lost. This can't be undone."),
          [this, target, detach] { run_switch(target, detach, switch_mode::discard); }}});
}

// Runs a switch, then reloads and offers back a stash made at the new
// commit. Bringing changes along tries a plain checkout first (git carries
// changes over when both sides agree on those files) and falls back to
// --merge when that fails. Not by git's message, which is in the user's
// language: any other failure (no such ref) fails again the same way, and
// that's what's shown.
void log_tab::run_switch(const std::string& target, bool detach, switch_mode mode)
{
    auto checkout = [&](const char* flag)
    {
        arg_list a{"checkout"};
        if (flag) a.push_back(flag);
        if (detach) a.push_back("--detach");
        a.push_back(target);
        return a;
    };
    std::vector<arg_list> commands;
    if (mode == switch_mode::stash)
        commands.push_back({"stash", "push", "-m", "Tortilla: before switching to " + target});
    commands.push_back(checkout(mode == switch_mode::discard ? "--force" : nullptr));
    const bool bring_along = mode == switch_mode::bring_along;
    const arg_list merge = checkout("--merge");
    run_quietly(
        _("Switch/Checkout"), std::move(commands),
        [this, bring_along, merge](bool ok, const std::string&)
        {
            if (!ok && bring_along)
                return run_quietly(_("Switch/Checkout"), {merge},
                                   [this](bool ok2, const std::string& output)
                                   {
                                       if (!ok2)
                                           show_message(ui_, parent(),
                                                        {.icon = rap::message_spec::icon::error,
                                                         .title = _("Switch/Checkout"),
                                                         .text = _("Switch/Checkout failed."),
                                                         .detail = output});
                                       reload();
                                       if (ok2) offer_stash_pop();
                                   });
            reload();
            if (ok) offer_stash_pop();
        },
        !bring_along);
}

// The newest stash made on the commit now checked out, if any, offered back.
void log_tab::offer_stash_pop()
{
    auto head = repo_.resolve("HEAD");
    if (!head) return;
    // The stash list in process, newest first.
    for (const repo::stash_entry& s : repo_.stashes())
    {
        if (s.base != head) continue;
        const std::string& ref = s.selector;
        const std::string& subject = s.subject;
        // On the commit it was made on, with nothing else changed, a stash
        // applies cleanly by construction. Only changes already here (ones
        // brought along by the switch) can stand in its way.
        git_result dirty =
            run_git(repo_.workdir(), {"status", "--porcelain", "--untracked-files=no"},
                    git_output::stdout_only);
        const bool clean = dirty.ok() && dirty.output.empty();
        show_message(
            ui_, parent(),
            {.icon = rap::message_spec::icon::question,
             .title = _("Stash"),
             .text = rap::i18n::format(
                 _("A stash was made here:\n\u201c{0}\u201d\n\nApply it now?"), subject),
             .detail = clean
                           ? ""
                           : _("You have uncommitted changes. If the stash changes the same files, "
                               "git won't apply it and it stays in the stash list."),
             .buttons = {rap::dialog_role::yes, rap::dialog_role::no}},
            guarded(
                [this, ref](rap::dialog_role r)
                {
                    if (r == rap::dialog_role::yes)
                        run_quietly(_("Stash Pop"), {{"stash", "pop", ref}},
                                    [this](bool, const std::string&) { reload(); });
                }));
        return;  // the newest only
    }
}

rap::list::cell_drag log_tab::label_drag()
{
    return {
        .begin = [this](size_t row, size_t column,
                        rap::point_f at) -> std::optional<rap::list::cell_drag_start>
        {
            page_->last_label_press.reset();
            if (column != log_model::message) return std::nullopt;
            auto ref = log_.label_at(row, at.x);
            if (ref)
                page_->last_label_press =
                    label_press{row, ref->full_name, std::chrono::steady_clock::now()};
            // Remote branches would need a force push: not by dragging; nor a
            // branch another worktree has checked out (its files would change).
            if (!ref || (ref->kind != ref_kind::local_branch && ref->kind != ref_kind::tag) ||
                !ref->worktree.empty())
                return std::nullopt;
            return rap::list::cell_drag_start{ref->name, ref->full_name};
        },
        .can_drop = [this](size_t from, size_t to, const std::string&)
        { return to != from && log_.commit(to) != nullptr; },
        .drop =
            [this](size_t from, size_t to, const std::string& full_name)
        {
            const std::vector<ref>* refs = log_.refs_of(from);
            const commit* target = log_.commit(to);
            if (!refs || !target) return;
            for (const ref& r : *refs)
                if (r.full_name == full_name) return move_ref(r, *target);
        },
    };
}

// TortoiseGit's Reset dialog: soft / mixed / hard.
void log_tab::reset_to(const commit& c)
{
    tortilla::reset_to(ui_, parent(), repo_.workdir(), repo_.head_name(), c.id.hex(), c.summary,
                       guarded([this](bool) { reload(); }));
}

// TortoiseGit's Merge dialog, reduced to its main options.
void log_tab::merge_from(const commit&, const std::string& what)
{
    keep_dialog(merge_dialog::open(ui_, repo_.workdir(), what));
}

void log_tab::save_patch_series(rap::window* viewer, const patch_range& range)
{
    const std::string key = "formatPatch.dir." + repo_.workdir();
    std::string folder = settings::get().value(key);
    if (folder.empty()) folder = repo_.workdir();
    pick_files(
        ui_, viewer,
        {.mode = rap::file_dialog_spec::mode::folder,
         .title = _("Write patches into"),
         .initial_path = folder},
        [this, key, range, alive = std::weak_ptr<bool>(alive_)](std::vector<std::string> chosen)
        {
            if (chosen.empty() || !alive.lock()) return;
            const repo_identity_scope scope = tab_scope();
            const std::string out = chosen.front();
            settings::get().set(key, out);
            std::vector<progress_follow_up> follow_ups;
            follow_ups.push_back(
                {.label = _("_Open folder"),
                 .after_close = [out] { rap::sys::open_path(rap::sys::path_from_utf8(out)); }});
            run_progress_dialog(ui_, parent(), _("Format Patch"), repo_.workdir(),
                                {format_patch_args(range, out)}, {}, std::move(follow_ups));
        });
}

// The whole repository's log, as TortoiseGit opens it for the row's ref
// [spec 1.11]; the walk and its loading start off the UI thread.
void log_tab::show_log_at(const std::string& rev)
{
    auto log = log_window::open(ui_, repo_location());
    if (!log)
        return show_message(
            ui_, parent(),
            {.icon = rap::message_spec::icon::error, .title = "Tortilla", .text = log.error()});
    (*log)->start_at(rev);
    windows::keep(std::move(*log));
}

// TortoiseGit's Compare change sets [spec 1.11]: the two commits' patches,
// as Format Patch writes them, side by side in the diff tool, to see how
// one change differs from another (a cherry-pick from its original, a
// rework from the first try). git runs off the UI thread; the files go
// once the tool is done.
void log_tab::compare_change_sets(const std::string& a, const std::string& b)
{
    std::thread(
        [this, &ui = ui_, a, b, dir = repo_.workdir(), alive = std::weak_ptr<bool>(alive_)]
        {
            std::error_code ec;
            const fs::path folder = fs::temp_directory_path(ec) / "tortilla" / "change-sets";
            fs::create_directories(folder, ec);
            auto patches = std::make_shared<std::vector<fs::path>>();
            std::string error;
            for (const std::string& hash : {a, b})
            {
                const git_result r =
                    run_git(dir, {"format-patch", "--stdout", "-1", hash}, git_output::stdout_only);
                const fs::path file = folder / (hash.substr(0, 8) + ".patch");
                std::FILE* f = r.ok() ? rap::sys::fopen(file, "wb") : nullptr;
                if (!f)
                {
                    error = r.ok() ? rap::sys::path_to_utf8(file) : r.output;
                    break;
                }
                std::fwrite(r.output.data(), 1, r.output.size(), f);
                std::fclose(f);
                patches->push_back(file);
            }
            ui.post(
                [this, patches, error, alive]
                {
                    auto remove = [patches]
                    {
                        std::error_code ec;
                        for (const fs::path& p : *patches) fs::remove(p, ec);
                    };
                    if (!alive.lock()) return remove();
                    const repo_identity_scope scope = tab_scope();
                    if (!error.empty())
                    {
                        remove();
                        return show_message(ui_, parent(),
                                            {.icon = rap::message_spec::icon::error,
                                             .title = _("Compare change sets"),
                                             .text = _("Could not write the commits' patches."),
                                             .detail = error});
                    }
                    difftool_ = compare_files(
                        ui_, parent(), rap::sys::path_to_utf8((*patches)[0]),
                        rap::sys::path_to_utf8((*patches)[1]),
                        guarded([this] { open_settings(settings_page::diff_viewer); }), remove);
                });
        })
        .detach();
}

// TortoiseGit's input dialog for the note [spec 1.11]. The note is read with
// libgit2 (one tree lookup, no git process); saving goes through git notes,
// which writes the notes commit and its reflog as git would.
void log_tab::edit_notes(const commit& c)
{
    using namespace rap::layout;
    using namespace rap::literals;
    struct state
    {
        std::unique_ptr<rap::window> window;
        rap::text_view* text = nullptr;
    };
    auto st = std::make_shared<state>();
    const std::string hash = c.id.hex();
    st->window = create_window(
        ui_,
        dialog{_("Edit Notes"),
               {vbox{label{rap::i18n::format(_("Notes for {0}:"), c.id.hex(8) + " " + c.summary)},
                     text_view{repo_.note(c.id)}.bind(st->text).stretch(), buttons{ok, cancel}}}}
            .size(60_ch, 10_lines),
        parent());
    st->window->on_finished(
        [this, &ui = ui_, st, hash, alive = std::weak_ptr<bool>(alive_)](rap::dialog_role role)
        {
            const std::string text = st->text->text();
            ui.post([st] {});  // the window goes after this returns
            if (role != rap::dialog_role::ok || !alive.lock()) return;
            const repo_identity_scope scope = tab_scope();
            // From a file, so the note keeps its lines exactly as typed.
            // Its own name: two notes edited at once don't share a file.
            const fs::path file = unique_temp_path("notes-" + hash.substr(0, 8), ".txt");
            write_file(file, text);  // if not, git says it can't read it
            run_quietly(_("Edit Notes"), {note_args(hash, text, rap::sys::path_to_utf8(file))},
                        [this, file](bool, const std::string&)
                        {
                            std::error_code ec;
                            fs::remove(file, ec);
                            reload();
                        });
        });
    st->window->show();
    st->text->focus();
}

void log_tab::open_rebase(const std::string& upstream, const rebase_todo* todo)
{
    auto w = rebase_window::open(ui_, repo_.workdir(), upstream);
    if (w && todo) (*w)->prepare(*todo);
    if (!w)
    {
        show_message(
            ui_, parent(),
            {.icon = rap::message_spec::icon::error, .title = _("Rebase"), .text = w.error()});
        return;
    }
    rebase_window* raw = w->get();
    raw->on_closed(
        [this, raw]
        {
            // Closed without starting, nothing moved.
            if (raw->acted()) reload();
            // Destroyed after the close callback has returned.
            ui_.post(
                guarded([this, raw]
                        { std::erase_if(rebases_, [raw](auto& r) { return r.get() == raw; }); }));
        });
    raw->show();
    rebases_.push_back(std::move(*w));
}

void log_tab::create_pull_request(const ref& r)
{
    auto d = pull_request_dialog::open(ui_, repo_location(), r, pr_watch_->remotes());
    if (!d)
        return show_message(
            ui_, parent(),
            {.icon = rap::message_spec::icon::error, .title = "Tortilla", .text = d.error()});
    (*d)->on_done(
        [this, alive = std::weak_ptr<bool>(alive_)](const pull_request&)
        {
            if (!alive.lock()) return;
            refs_changed();  // a push moved the remote branch
            pr_watch_->refresh();
        });
    windows::keep(std::move(*d));
}

// The forge merges; then its result is fetched, quietly. Set to merge when
// ready, the fetch waits for the watch to see it go.
void log_tab::merge_pull_request(const open_pr& p)
{
    auto d = merge_pr_dialog::open(
        ui_, p, repo_location(),
        pr_watch_ ? pr_watch_->remotes() : forge_remotes(repo_location()));
    d->on_done(
        [this, alive = std::weak_ptr<bool>(alive_), p](bool now)
        {
            if (!alive.lock()) return;
            if (now)
                fetch_after_forge(p.into.name);
            else
                awaiting_merge_.push_back({p.into.name, p.pr.number});
            pr_watch_->refresh();
        });
    windows::keep(std::move(d));
}

void log_tab::close_pull_request(const open_pr& p)
{
    auto d = close_pr_dialog::open(ui_, p);
    d->on_done(
        [this, alive = std::weak_ptr<bool>(alive_), remote = p.into.name]
        {
            if (!alive.lock()) return;
            fetch_after_forge(remote);  // a branch deleted there goes here too
            pr_watch_->refresh();
        });
    windows::keep(std::move(d));
}

// The same as the Fetch button, for that remote.
void log_tab::fetch_after_forge(const std::string& remote)
{
    sync(remote);
}

#ifdef __APPLE__
rap::menu log_tab::git_menu()
{
    const bool worktree = !repo_.workdir().empty();
    return {
        {.label = _("Commit…"),
         .action = [this] { keep_dialog(commit_window::open(ui_, {repo_.workdir()})); },
         .shortcut = "Ctrl+K",
         .enabled = worktree},
        rap::menu_item::separator(),
        {.label = _("Fetch"), .action = [this] { sync(); }, .enabled = !syncing_},
        {.label = _("Pull…"), .action = [this] { keep_pull_dialog(); }, .enabled = worktree},
        {.label = _("Push…"),
         .action = [this] { keep_dialog(push_dialog::open(ui_, repo_.workdir())); },
         .enabled = worktree},
    };
}
#endif

void log_tab::keep_pull_dialog()
{
    keep_dialog(pull_fetch_dialog::open(ui_, repo_.workdir(), true));
}

// What can be done with a PR: its submenu on the branch's menu, and the
// whole menu for a right-click on its number or mark.
rap::menu log_tab::pull_request_items(const open_pr& p)
{
    rap::menu m;
    m.push_back(item(_("_Open in the browser"), [url = p.pr.url] { rap::sys::open_url(url); }));
    m.push_back(rap::menu_item::separator());
    // Greyed, saying why, where Tortilla may not: signed out, or read only.
    const pr_menu_labels can =
        pr_menu_for(p, pr_watch_ ? pr_watch_->access(p.into) : repo_access::unknown);
    m.push_back(item(can.merge, [this, pr = p] { merge_pull_request(pr); }, can.can_merge));
    m.push_back(item(can.close, [this, pr = p] { close_pull_request(pr); }, can.can_close));
    return m;
}

// A PR's entries for its head branch; for any other branch on a forge,
// making one (greyed until signed in to it).
void log_tab::open_pull_request_menu(rap::menu& m, const ref& r)
{
    if (const open_pr* p = pull_request_of(r))
    {
        rap::menu_item sub{.label = rap::i18n::format(_("Pull request #{0}"), p->pr.number)};
        sub.children = pull_request_items(*p);
        m.push_back(std::move(sub));
        return;
    }
    if (pr_watch_ && !pr_watch_->remotes().empty())
    {
        const std::string why = create_pr_blocker(pr_watch_->remotes());
        m.push_back(item(
            why.empty() ? std::string(_("Create pull _request..."))
                        : rap::i18n::format(_("Create pull _request... ({0})"), why),
            [this, r] { create_pull_request(r); }, why.empty()));
    }
}

// Pinning by the label's name; the current branch pinned as HEAD (the
// default) is unpinned as both, so it doesn't stay pinned the other way.
void log_tab::set_pinned(const ref& r, bool pinned)
{
    if (pinned)
    {
        if (!log_.pinned(r)) show_.pins.push_back(r.full_name);
    }
    else
        std::erase_if(show_.pins,
                      [&](const std::string& p)
                      {
                          return p == r.full_name ||
                                 (p == "HEAD" && (r.current || r.kind == ref_kind::head));
                      });
    pins_custom_ = true;
    save_branches();
    // Shown anyway: only its label's pin changes, not what the log walks.
    if (log_.walked_without_pin(r))
    {
        log_.set_pins(show_.pins, r.full_name);
        return;
    }
    reload();
}

// Hidden by its own name (a pattern that matches only it); a pin goes too.
void log_tab::hide_branch(const ref& r)
{
    if (std::ranges::find(show_.hidden, r.name) == show_.hidden.end())
        show_.hidden.push_back(r.name);
    if (log_.pinned(r)) return set_pinned(r, false);
    save_branches();
    reload();
}

void log_tab::open_worktree(const std::string& path)
{
    // That worktree's own repository, not this tab's: what opens before its
    // tab gives the window its identity.
    const repo_identity_scope scope(repo_identity_for(ui_, path));
    auto log = log_window::open(ui_, path);
    if (!log)
        return show_message(ui_, parent(),
                            {.icon = rap::message_spec::icon::error,
                             .title = _("Open worktree"),
                             .text = log.error()});
    windows::keep(std::move(*log));
}

// Browse References with a box on each branch, those picked before checked.
void log_tab::pick_branches()
{
    check_refs(ui_, parent(), repo_location(), show_.picked,
               [this, alive = std::weak_ptr<bool>(alive_)](std::vector<std::string> picked)
               {
                   if (!alive.lock() || picked.empty()) return;
                   show_.picked = std::move(picked);
                   set_show(show_preset::picked);
                   reload();
               });
}

void log_tab::edit_pins_and_hidden()
{
    const ref_map loaded = log_.refs().empty() ? repo_.refs() : ref_map{};
    pins_hidden_dialog(ui_, parent(), log_.refs().empty() ? loaded : log_.refs(),
                       {.pins = show_.pins, .hidden = show_.hidden}, default_pins(repo_),
                       [this, alive = std::weak_ptr<bool>(alive_)](pins_and_hidden chosen)
                       {
                           if (!alive.lock()) return;
                           if (chosen.pins != show_.pins) pins_custom_ = true;
                           show_.pins = std::move(chosen.pins);
                           show_.hidden = std::move(chosen.hidden);
                           save_branches();
                           reload();
                       });
}

}  // namespace tortilla
