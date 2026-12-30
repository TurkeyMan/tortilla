// Headless checks of the log model on a generated repository:
//   tortilla-tests <scratch dir>
// Builds a repo with branches and merges via the git CLI, then loads it
// through log_model on the null UI backend.
#include <git2.h>

#include "cache/badge_cache.h"
#include "cache/badge_changes.h"
#include "cache/cache_main.h"
#include "cache/channel.h"
#include "changes/file_model.h"
#include "changes/revert.h"
#include "changes/working_tree.h"
#include "forge/ci.h"
#include "forge/ci_poll.h"
#include "forge/forge.h"
#include "forge/forge_detail.h"
#include "forge/pr_details.h"
#include "forge/pr_watch.h"
#include "forge/remote_sign_in.h"
#include "git/archive.h"
#include "git/badges.h"
#include "git/blame.h"
#include "git/clean.h"
#include "git/command.h"
#include "git/diff_sides.h"
#include "git/diff_tool.h"
#include "git/git_install.h"
#include "git/history_edit.h"
#include "git/ignore_patterns.h"
#include "git/lfs.h"
#include "git/libgit2_oid.h"
#include "git/merge_tool.h"
#include "git/patch_serial.h"
#include "git/pathspec_file.h"
#include "git/porcelain.h"
#include "git/ref_journal.h"
#include "git/ref_list.h"
#include "git/reflog.h"
#include "git/remotes.h"
#include "git/repo.h"
#include "git/repo_operation.h"
#include "git/repo_worker.h"
#include "git/status.h"
#include "git/submodule.h"
#include "git/svn.h"
#include "git/sync.h"
#include "git/temp_files.h"
#include "git/tree_list.h"
#include "git/worktrees.h"
#include "i18n.h"
#include "journal_tests.h"
#include "log/log_model.h"
#include "log/ref_labels.h"
#include "log_host_tests.h"
#include "log_page_tests.h"
#include "raw_client.h"
#include "settings.h"
#include "shell.h"
#include "test_support.h"
#include "ui/menu_items.h"
#include "util/check_rows.h"
#include "util/entry_path.h"
#include "util/json.h"
#include "util/programs.h"
#include "util/repo_path.h"
#include "util/search_query.h"
#include "util/settings_format.h"
#include "util/settings_recovery.h"
#include "util/sha256.h"
#include "util/strings.h"
#include "util/version_order.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <aclapi.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif
#endif

namespace tortilla::test {
void run_azure_tests();
void run_azure_actions_tests();
void run_azure_credential_tests();
void run_azure_process_tests(const std::string& executable);
int azure_credential_child(int argc, char** argv);
}

namespace
{

using tortilla::test::check;
using tortilla::test::failures;
using tortilla::test::git_out;
using tortilla::test::sh;

// An environment variable set, or unset when `value` is empty, the same on
// Windows (which has no setenv).
void set_env(const char* name, const std::string& value)
{
#ifdef _WIN32
    _putenv_s(name, value.c_str());  // "" unsets it
#else
    if (value.empty())
        unsetenv(name);
    else
        setenv(name, value.c_str(), 1);
#endif
}

std::string slurp(const std::filesystem::path& p)
{
    std::string out;
    if (std::FILE* f = rap::sys::fopen(p, "rb"))
    {
        char buf[4096];
        while (size_t n = std::fread(buf, 1, sizeof buf, f)) out.append(buf, n);
        std::fclose(f);
    }
    return out;
}

// A repository at `dir` where `file` conflicts: main's "ours" against
// side's "theirs", from "base". `how` is "merge" or "cherry-pick" (side's
// commit picked onto main, as Tortilla's rebase does).
void make_conflict(const std::string& dir, const std::vector<std::string>& files,
                   const std::string& how = "merge")
{
    const std::string g = "git -C '" + dir + "' -c user.name=Ada -c user.email=ada@x ";
    // Files as written, whatever the system's core.autocrlf (Git for
    // Windows sets it): the sides are checked out with line endings applied.
    sh("git init -q -b main '" + dir + "' && git -C '" + dir + "' config core.autocrlf false");
    auto write_all = [&](const std::string& text)
    {
        for (const std::string& f : files) sh("printf '" + text + "\\n' > '" + dir + "/" + f + "'");
        sh(g + "add -A && " + g + "commit -qm '" + text + "'");
    };
    write_all("base");
    sh(g + "checkout -qb side");
    write_all("theirs");
    sh(g + "checkout -q main");
    write_all("ours");
    sh(g + how + " side >/dev/null 2>&1 || true");
}
// The bytes of the file at `path`, a UTF-8 name: on Windows a std::string
// path would be read in the ANSI code page.
std::string read_bytes(const std::string& path)
{
    return slurp(rap::sys::path_from_utf8(path));
}

// A diff tool's sides written here, not by git difftool (git/diff_sides.h):
// the bytes a checkout would write for a modified, renamed, added and
// deleted file, line endings and filters honoured; the working tree's file
// itself; the tool's words; and no git started for any of it.
void diff_sides_tests(rap::ui& ui, const std::string& root)
{
    using namespace tortilla;
    namespace fs = std::filesystem;
    const std::string dir = root + "/sides";
    const std::string g = "git -C '" + dir + "' -c user.name=Ada -c user.email=ada@example.com ";
    // Written as given, whatever the system's core.autocrlf.
    sh("git init -q -b main '" + dir + "' && git -C '" + dir + "' config core.autocrlf false");
    const std::string renamed = "d\xc3\xafr/n\xc3\xa4me \xe2\x9c\x93.txt";  // non-ASCII, a space
    const std::string lines = "one\\ntwo\\nthree\\nfour\\nfive\\nsix\\n";
    sh("cd '" + dir + "' && printf 'a\\nb\\n' > mod.txt && printf 'bye\\n' > gone.txt && printf '" +
       lines + "' > 'old name.txt' && printf 'w\\nx\\n' > win.txt && printf 'u\\n' > up.up && " +
       "printf 'win.txt text eol=crlf\\n*.up filter=upper\\n' > .gitattributes");
    sh(g + "add -A && " + g + "commit -qm one");
    sh("cd '" + dir + "' && mkdir -p 'd\xc3\xafr' && git mv 'old name.txt' '" + renamed +
       "' && printf 'a\\nB\\n' > mod.txt && git rm -q gone.txt && printf 'new\\n' > added.txt && " +
       "printf 'w\\nX\\n' > win.txt && printf 'u2\\n' > up.up");
    sh(g + "add -A && " + g + "commit -qm two");
    const std::string one =
        run_git(dir, {"rev-parse", "HEAD~1"}, git_output::stdout_only).output.substr(0, 40);
    const std::string two =
        run_git(dir, {"rev-parse", "HEAD"}, git_output::stdout_only).output.substr(0, 40);
    const std::vector<std::string> both{one, two};

    // Everything below without git: PATH leads nowhere while it runs.
    const std::string path = rap::sys::env("PATH").value_or("");
    set_env("PATH", root + "/no-git-here");
    auto bytes = [](const std::string& p) { return read_bytes(p); };
    auto one_diff = [&](const std::vector<std::string>& revs, const std::vector<std::string>& paths)
    {
        auto d = diff_files(dir, revs, paths);
        return d && d->size() == 1 ? std::optional(d->front()) : std::nullopt;
    };
    const std::string empty =
        rap::sys::path_to_utf8(rap::sys::path_from_utf8(empty_file()).make_preferred());

    const auto mod = one_diff(both, {"mod.txt"});
    auto sides = mod ? write_diff_sides(dir, both, *mod) : std::unexpected(std::string("no diff"));
    check(mod && mod->status == 'M' && sides && bytes(sides->base) == "a\nb\n" &&
              bytes(sides->mine) == "a\nB\n" && sides->written.size() == 2 &&
              sides->base.ends_with("mod.txt") && sides->base != sides->mine,
          "diff sides: a modified file's two revisions, byte for byte");
    // A comparison's folder: its own, and gone once its sides are let go.
    auto folder_of = [](const auto& s) { return s && s->folder ? s->folder->path() : fs::path(); };
    if (sides)
    {
        const fs::path folder = folder_of(sides);
        remove_diff_sides(*sides);
        check(!fs::exists(sides->written[0]) && !fs::exists(sides->written[1]) && !folder.empty() &&
                  !fs::exists(folder),
              "diff sides: removed, their folder too, once the tool is done");
    }

    // Two comparisons of the same file and revisions at once, and the
    // repository browser's Open of it: each its own files, so one ending
    // (or starting) never removes or rewrites what another still shows.
    {
        auto first = mod ? write_diff_sides(dir, both, *mod) : std::unexpected(std::string());
        auto second = mod ? write_diff_sides(dir, both, *mod) : std::unexpected(std::string());
        const fs::path first_dir = folder_of(first), second_dir = folder_of(second);
        const fs::path opened = write_revision_file(two, "mod.txt", "opened\n");
        const fs::path open_dir = opened.parent_path().parent_path();
        const bool apart = first && second && first->base != second->base &&
                           first->mine != second->mine && !first_dir.empty() &&
                           first_dir != second_dir && !opened.empty() && open_dir != first_dir &&
                           open_dir != second_dir &&
                           rap::sys::path_from_utf8(first->mine).filename() == "mod.txt" &&
                           rap::sys::path_from_utf8(second->mine).filename() == "mod.txt";
        check(apart, "diff sides: overlapping comparisons and an Open of one file kept apart");
        if (first) remove_diff_sides(*first);
        check(second && bytes(second->base) == "a\nb\n" && bytes(second->mine) == "a\nB\n" &&
                  read_bytes(rap::sys::path_to_utf8(opened)) == "opened\n" && !first_dir.empty() &&
                  !fs::exists(first_dir),
              "diff sides: one comparison done leaves the other's files, and the Open's");
        // Held by the tool's callback (compare.cpp), which a stopped tool
        // drops without running: the folder goes all the same.
        if (second)
        {
            std::function<void()> callback =
                [held = std::make_shared<diff_sides>(std::move(*second))] {};
            check(fs::exists(second_dir), "diff sides: kept while the tool's callback holds them");
            callback = nullptr;
        }
        check(second && !fs::exists(second_dir) && fs::exists(opened),
              "diff sides: the second's folder gone with its dropped callback, the Open's kept");
        std::error_code ec;
        fs::remove_all(open_dir, ec);
        // No folder it can hold: the comparison fails, saying so.
        temp_dir::fail_locks_for_tests(true);
        auto unheld = mod ? write_diff_sides(dir, both, *mod) : std::unexpected(std::string());
        temp_dir::fail_locks_for_tests(false);
        check(mod && !unheld && !unheld.error().empty(),
              "diff sides: none when their folder can't be held");
    }

    // A rename: one file, its old name and content on the base side.
    const auto ren = one_diff(both, {renamed, "old name.txt"});
    sides = ren ? write_diff_sides(dir, both, *ren) : std::unexpected(std::string("no diff"));
    check(ren && ren->status == 'R' && ren->old_path == "old name.txt" && ren->path == renamed &&
              sides && sides->base.ends_with("old name.txt") &&
              sides->mine.ends_with(
                  rap::sys::path_to_utf8(rap::sys::path_from_utf8(renamed).filename())) &&
              bytes(sides->base) == "one\ntwo\nthree\nfour\nfive\nsix\n" &&
              bytes(sides->mine) == bytes(sides->base),
          "diff sides: a rename is one file, the base under its old name");
    if (sides) remove_diff_sides(*sides);

    const auto add = one_diff(both, {"added.txt"});
    sides = add ? write_diff_sides(dir, both, *add) : std::unexpected(std::string("no diff"));
    check(add && add->status == 'A' && sides && sides->base == empty &&
              bytes(sides->mine) == "new\n" && sides->written.size() == 1,
          "diff sides: an added file against the empty file");
    if (sides) remove_diff_sides(*sides);
    const auto del = one_diff(both, {"gone.txt"});
    sides = del ? write_diff_sides(dir, both, *del) : std::unexpected(std::string("no diff"));
    check(del && del->status == 'D' && sides && bytes(sides->base) == "bye\n" &&
              sides->mine == empty,
          "diff sides: a deleted file against the empty file");
    if (sides) remove_diff_sides(*sides);

    // Line endings as a checkout writes them: eol=crlf, and core.autocrlf.
    const auto win = one_diff(both, {"win.txt"});
    sides = win ? write_diff_sides(dir, both, *win) : std::unexpected(std::string("no diff"));
    check(sides && bytes(sides->base) == "w\r\nx\r\n" && bytes(sides->mine) == "w\r\nX\r\n",
          "diff sides: eol=crlf honoured");
    if (sides) remove_diff_sides(*sides);
    {
        // Set in the config file itself: PATH has no git.
        std::FILE* f = rap::sys::fopen(rap::sys::path_from_utf8(dir + "/.git/config"), "ab");
        if (f)
        {
            std::fputs("[core]\n\tautocrlf = true\n", f);
            std::fclose(f);
        }
    }
    sides = mod ? write_diff_sides(dir, both, *mod) : std::unexpected(std::string("no diff"));
    check(sides && bytes(sides->base) == "a\r\nb\r\n" && bytes(sides->mine) == "a\r\nB\r\n",
          "diff sides: core.autocrlf true honoured");
    if (sides) remove_diff_sides(*sides);

    // Against the working tree: that side is the file itself, no copy.
    const auto clean = diff_files(dir, {two}, {"mod.txt"});
    check(clean && clean->empty(), "diff sides: no changes, said without git");
    set_env("PATH", path);
    sh("cd '" + dir +
       "' && git config --replace-all core.autocrlf false && printf 'a\\nC\\n' > mod.txt");
    set_env("PATH", root + "/no-git-here");
    const auto wt = one_diff({two}, {"mod.txt"});
    sides = wt ? write_diff_sides(dir, {two}, *wt) : std::unexpected(std::string("no diff"));
    check(sides && bytes(sides->base) == "a\nB\n" && sides->written.size() == 1 &&
              rap::sys::path_from_utf8(sides->mine) ==
                  rap::sys::path_from_utf8(sides->mine).make_preferred() &&
              fs::equivalent(rap::sys::path_from_utf8(sides->mine),
                             rap::sys::path_from_utf8(dir) / "mod.txt"),
          "diff sides: the working tree's side is its file");
    if (sides) remove_diff_sides(*sides);
    set_env("PATH", path);

    // A filter driver of git's config (as Git LFS's smudge) goes through
    // git, which runs it.
    sh(g + "config filter.upper.smudge 'tr a-z A-Z' && " + g + "config filter.upper.clean cat");
    const auto up = one_diff(both, {"up.up"});
    sides = up ? write_diff_sides(dir, both, *up) : std::unexpected(std::string("no diff"));
    check(sides && bytes(sides->base) == "U\n" && bytes(sides->mine) == "U2\n",
          "diff sides: a filter driver's smudge applied, as git difftool would");
    if (sides) remove_diff_sides(*sides);

    // An attributes file only an includeIf hasconfig: config names
    // (core.attributesFile): libgit2 can't see it, so git writes the file,
    // its filter applied.
    {
        sh("cd '" + dir + "' && printf 'l\\n' > a.lo && " + g + "add a.lo && " + g +
           "commit -qm lo && printf 'l2\\n' > a.lo && " + g + "commit -qam lo2");
        const std::string lo1 =
            run_git(dir, {"rev-parse", "HEAD~1"}, git_output::stdout_only).output.substr(0, 40);
        const std::string lo2 =
            run_git(dir, {"rev-parse", "HEAD"}, git_output::stdout_only).output.substr(0, 40);
        const std::string attrs = root + "/sides-hasconfig.attrs";
        const std::string inc = root + "/sides-hasconfig.cfg";
        // The path through git config, not printf: a Windows one's
        // backslashes would be printf's escapes.
        sh("printf '*.lo filter=upper\\n' > '" + attrs + "' && git config -f '" + inc +
           "' core.attributesFile '" + attrs + "' && " + g +
           "remote add origin https://example.com/sides.git && " + g +
           "config 'includeIf.hasconfig:remote.*.url:https://example.com/**.path' '" + inc + "'");
        const auto lo = one_diff({lo1, lo2}, {"a.lo"});
        sides =
            lo ? write_diff_sides(dir, {lo1, lo2}, *lo) : std::unexpected(std::string("no diff"));
        check(sides && bytes(sides->base) == "L\n" && bytes(sides->mine) == "L2\n",
              "diff sides: a filter set by an attributes file only git sees (hasconfig) applied");
        if (!sides)
            std::printf("  hasconfig attributes: %s\n", sides.error().c_str());
        else if (bytes(sides->base) != "L\n")
            std::printf("  hasconfig attributes: base [%s] mine [%s]\n", bytes(sides->base).c_str(),
                        bytes(sides->mine).c_str());
        if (sides) remove_diff_sides(*sides);
        sh(g + "config --unset 'includeIf.hasconfig:remote.*.url:https://example.com/**.path' && " +
           g + "remote remove origin");
    }

    // The tool's words: placeholders replaced within words, no quoting
    // needed for spaces, quotes or non-ASCII; sh's syntax left to git.
    const std::string program = find_program("git");
    const std::string a = dir + "/a b/\xc3\xbc.txt", b = dir + "/%mine x.txt";
    using words = std::vector<std::string>;
    check(diff_tool_words("git --label=%bname %base %mine -L %yname", a, b, "x : abc12345",
                          "it's $y") ==
              words{program, "--label=x : abc12345", a, b, "-L", "it's $y"},
          "diff tool words: placeholders replaced, values whole");
    check(diff_tool_words("\"git\" \"/base:%base\" '/mine:%mine' /t1=\"%bname\"", a, b, "n", "m") ==
              words{program, "/base:" + a, "/mine:" + b, "/t1=n"},
          "diff tool words: quotes honoured and dropped");
    check(diff_tool_words("git /x", a, b, "n", "m") == words{program, "/x", a, b},
          "diff tool words: without placeholders the files go last");
    check(diff_tool_words("git %mine%base", b, a, "n", "m") == words{program, a + b},
          "diff tool words: a value holding a placeholder stays as it is");
    check(!diff_tool_words("git %base | cat", a, b, "", "") &&
              !diff_tool_words("$HOME/tool %base %mine", a, b, "", "") &&
              !diff_tool_words("X=1 git %base", a, b, "", "") &&
              !diff_tool_words("git \"$x\" %base", a, b, "", "") &&
              !diff_tool_words("no-such-tool-here %base %mine", a, b, "", ""),
          "diff tool words: sh's syntax or an unknown program left to git difftool");

    // Started directly: the tool gets the paths as they are.
    fs::create_directories(rap::sys::path_from_utf8(dir + "/a b"));
    write_file(rap::sys::path_from_utf8(a), "one\n");
    write_file(rap::sys::path_from_utf8(b), "two\n");
    const std::string expected =
        run_git(dir, {"hash-object", "--", a, b}, git_output::stdout_only).output;
    auto w = diff_tool_words("git hash-object -- %base %mine", a, b, "", "");
    std::string said;
    int code = -2;
    std::shared_ptr<git_process> tool;
    if (w)
    {
        const std::string p = w->front();
        w->erase(w->begin());
        tool = git_process::start_program(
            ui, dir, p, *w, [&](const std::string& s) { said += s; }, [&](int c) { code = c; });
    }
    for (int i = 0; i < 400 && code == -2; ++i)
    {
        ui.run();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(code == 0 && !expected.empty() && said == expected,
          "diff tool: started directly with paths beyond ASCII and with spaces and quotes");
}

// History editing (git/history_edit.h) on throwaway repositories: each
// action's commits and trees, the refusals, the working tree kept or
// stashed, conflicts, undo and names beyond ASCII.
// What libgit2's status sees, as has_local_changes() asks it: for a test's
// failure to say which path, and how.
std::string libgit2_status(const tortilla::repo& repository, bool untracked = false)
{
    git_status_options opts = GIT_STATUS_OPTIONS_INIT;
    opts.show = GIT_STATUS_SHOW_INDEX_AND_WORKDIR;
    opts.flags = GIT_STATUS_OPT_EXCLUDE_SUBMODULES;
    if (untracked) opts.flags |= GIT_STATUS_OPT_INCLUDE_UNTRACKED;
    git_status_list* list = nullptr;
    if (git_status_list_new(&list, repository.raw(), &opts) != 0) return "(status failed)";
    std::string out;
    for (size_t i = 0; i < git_status_list_entrycount(list); ++i)
    {
        const git_status_entry* e = git_status_byindex(list, i);
        const git_diff_delta* d = e->index_to_workdir ? e->index_to_workdir : e->head_to_index;
        out += std::to_string(e->status) + ":" + (d && d->new_file.path ? d->new_file.path : "?");
        if (e->index_to_workdir)
            out += "(wd " + std::to_string(e->index_to_workdir->old_file.size) + "->" +
                   std::to_string(e->index_to_workdir->new_file.size) + ")";
        out += " ";
    }
    git_status_list_free(list);
    return out;
}

void history_edit_tests(const std::string& root)
{
    using namespace tortilla;
    // The repository's own identity (Tester), not one CI exports for every
    // git, which outranks user.name: the variables away while these run.
    struct identity_unset
    {
        std::vector<std::pair<const char*, std::string>> saved;
        identity_unset()
        {
            for (const char* name : {"GIT_AUTHOR_NAME", "GIT_AUTHOR_EMAIL", "GIT_COMMITTER_NAME",
                                     "GIT_COMMITTER_EMAIL"})
            {
                saved.push_back({name, rap::sys::env(name).value_or("")});
                set_env(name, "");
            }
        }
        ~identity_unset()
        {
            for (const auto& [name, value] : saved) set_env(name, value);
        }
    } identity;
    const std::string origin = root + "/history-origin.git", dir = root + "/history";
    const std::string g = "git -C '" + dir + "' ";
    sh("git init -q --bare -b main '" + origin + "' && git init -q -b main '" + dir + "' && " + g +
       "config user.name Tester && " + g + "config user.email t@example.com && " + g +
       "config core.autocrlf false && " + g + "remote add origin '" + origin + "'");
    // A commit writing `text` to `file`.
    auto commit = [&](const std::string& file, const std::string& text, const std::string& subject)
    {
        sh("cd '" + dir + "' && printf '%s' '" + text + "' > '" + file + "' && git add -- '" +
           file + "' && git commit -q -m '" + subject + "' -- '" + file + "'");
    };
    auto git = [&](std::vector<std::string> args)
    {
        auto r = run_git(dir, args, git_output::stdout_only);
        while (!r.output.empty() && r.output.back() == '\n') r.output.pop_back();
        return r.output;
    };
    commit("base.txt", "base\n", "init");
    sh(g + "push -q origin main");
    const std::string mainline = "refs/remotes/origin/main";
    sh(g + "checkout -q -b feature");
    commit("one.txt", "one\n", "one");
    commit("two.txt", "two\n", "two");
    commit("three.txt", "three\n", "three");
    auto r = repo::open(dir);
    check(r.has_value(), "history: the repository opens");
    if (!r) return;
    auto tree = [&](const std::string& rev) { return git({"rev-parse", rev + "^{tree}"}); };
    auto count = [&](const std::string& range) { return git({"rev-list", "--count", range}); };
    auto subject = [&](const std::string& rev) { return git({"log", "-1", "--format=%s", rev}); };
    auto by_subject = [&](const branch_history& h, const std::string& s)
    {
        for (size_t i = 0; i < h.line.size(); ++i)
            if (subject(h.line[i].hex()) == s) return i;
        return h.line.size();
    };

    // Local changes, staged and not, and an untracked file: kept byte for
    // byte by edits that leave the tip's tree as it is.
    sh("cd '" + dir +
       "' && printf 'staged\\r\\n' >> base.txt && git add base.txt && printf "
       "'unstaged \\303\\251\\n' >> base.txt && printf 'loose' > untracked.bin");
    auto snapshot = [&]
    {
        return read_bytes(dir + "/base.txt") + "|" + read_bytes(dir + "/untracked.bin") + "|" +
               git({"diff", "--cached"}) + "|" + git({"diff"});
    };
    const std::string dirty = snapshot();

    {
        auto h = branch_holding(*r, {*r->resolve("HEAD"), *r->resolve("HEAD~1")}, mainline);
        check(h && h->branch == "refs/heads/feature" && h->line.size() == 3 && h->checked_out &&
                  h->below == r->resolve("main"),
              "history: the checked-out branch's own line");
        const std::string old_tree = tree("HEAD");
        const std::string text = combined_message(*r, {h->line[1], h->line[0]});
        check(text.find("two") < text.find("three") &&
                  text.find("# This is the commit message #2:") != std::string::npos,
              "history: the combined message, oldest first, with git's separators");
        check(strip_squash_separators(text, 2).find('#') == std::string::npos,
              "history: the separators go again");
        check(tidy_message("Edit a.txt\n\n\nAdd notes\n\n\n\nMore\n") ==
                  "Edit a.txt\n\nAdd notes\n\nMore\n",
              "history: blank lines in a run made one, as git's stripspace");
        auto plan = plan_combine(*h, {h->line[0], h->line[1]}, tidy_message("two and three  \n\n"));
        auto tip = plan ? replay(*r, *plan) : std::unexpected(replay_failure{});
        check(plan && tip.has_value(), "history: combine replays");
        if (plan && tip)
        {
            history_edit e = edit_from(*r, *h, *plan, *tip, "tortilla: combine 2 commits");
            check(effect_of(*r, e) == tree_effect::none && !e.pushed,
                  "history: combine leaves the working tree alone");
            auto applied = apply_edit(*r, e);
            check(applied && count("main..feature") == "2" && tree("HEAD") == old_tree &&
                      git({"log", "-1", "--format=%B", "HEAD"}) == "two and three" &&
                      git({"log", "-1", "--format=%an", "HEAD"}) == "Tester" &&
                      subject("HEAD~1") == "one",
                  "history: combine makes one commit with the same tree");
            check(snapshot() == dirty, "history: combine keeps local changes byte for byte");
            check(git({"reflog", "-1", "--format=%gs", "feature"}) == "tortilla: combine 2 commits",
                  "history: the reflog says what was done");
            // Applying it again: the branch isn't where it was.
            check(!apply_edit(*r, e), "history: a moved branch isn't overwritten");
            // Undo, then redo.
            auto undone = apply_edit(*r, e.undo());
            check(undone && git({"rev-parse", "HEAD"}) == h->tip.hex() && snapshot() == dirty,
                  "history: undo puts the branch back");
            check(apply_edit(*r, e) && git({"rev-parse", "HEAD"}) == tip->hex(),
                  "history: and again");
        }
    }
    {
        auto h = branch_holding(*r, {*r->resolve("HEAD~1")}, mainline);
        const std::string old_tree = tree("HEAD");
        auto plan =
            h ? plan_reword(*h, h->line[1], "uno\n\nbody\n") : std::unexpected(std::string());
        auto tip = plan ? replay(*r, *plan) : std::unexpected(replay_failure{});
        check(tip && apply_edit(*r, edit_from(*r, *h, *plan, *tip, "tortilla: reword")) &&
                  subject("HEAD~1") == "uno" && tree("HEAD") == old_tree &&
                  subject("HEAD") == "two and three" && snapshot() == dirty,
              "history: reword changes the message, nothing else");
    }

    // Refusals.
    {
        auto merged = branch_holding(*r, {*r->resolve("main")}, mainline);
        check(!merged && merged.error() == _("merged"), "history: refused: merged into main");
        sh(g + "branch side main && " + g + "worktree add -q '" + root + "/history-wt' side");
        auto other = load_branch_history(*r, "refs/heads/side", mainline);
        sh("cd '" + root +
           "/history-wt' && printf x > wt.txt && git add wt.txt && git commit -q -m wt");
        other = load_branch_history(*r, "refs/heads/side", mainline);
        check(other && !other->worktree.empty() && other->line.size() == 1 &&
                  why_not_editable(*other, {other->line[0]}, false) == _("in another worktree"),
              "history: refused: checked out in another worktree");
        // A merge inside, and one after.
        sh(g + "branch merged-in feature && " + g + "branch -q withmerge feature");
        sh("cd '" + dir +
           "' && git stash push -q -m history-test && git checkout -q merged-in && "
           "printf m > m.txt && git add m.txt && git commit -q -m m && git checkout -q withmerge "
           "&& "
           "git merge -q --no-ff -m merge merged-in && printf after > after.txt && git add "
           "after.txt && "
           "git commit -q -m after");
        auto wm = load_branch_history(*r, "refs/heads/withmerge", mainline);
        check(wm && wm->line.size() == 4 && wm->merges == std::vector<size_t>{1},
              "history: the line follows first parents");
        if (wm)
        {
            check(!plan_combine(*wm, {wm->line[0], wm->line[1]}, "x") &&
                      plan_combine(*wm, {wm->line[0], wm->line[1]}, "x").error() == _("a merge"),
                  "history: refused: a merge inside");
            check(plan_drop(*wm, {wm->line[2]}).error() == _("a merge follows"),
                  "history: refused: a merge after a replayed commit");
            // Rewording below a merge keeps the merge (same trees, no replay).
            auto plan = plan_reword(*wm, wm->line[3], "first\n");
            auto tip = plan ? replay(*r, *plan) : std::unexpected(replay_failure{});
            check(tip && tree(tip->hex()) == tree(wm->tip.hex()) && r->lookup(*tip) &&
                      r->lookup(r->lookup(*tip)->parents[0])->parents.size() == 2,
                  "history: a reword below a merge keeps it a merge");
        }
        sh("cd '" + dir + "' && git checkout -q feature && git stash pop -q --index");
        check(snapshot() == dirty, "history: (fixture) local changes back");
    }

    // Drop: the files change, so the local changes are stashed first, or
    // nothing happens.
    {
        commit("four.txt", "four\n", "four");
        sh("cd '" + dir + "' && printf 'more\\n' >> one.txt");  // not in four
        const std::string before = snapshot() + read_bytes(dir + "/one.txt");
        auto h = branch_holding(*r, {*r->resolve("HEAD")}, mainline);
        auto plan = h ? plan_drop(*h, {h->line[0]}) : std::unexpected(std::string());
        auto tip = plan ? replay(*r, *plan) : std::unexpected(replay_failure{});
        check(tip.has_value(), "history: drop replays");
        if (tip)
        {
            history_edit e = edit_from(*r, *h, *plan, *tip, "tortilla: drop");
            check(effect_of(*r, e) == tree_effect::stash, "history: drop asks to stash");
            check(!apply_edit(*r, e, false) && git({"rev-parse", "HEAD"}) == h->tip.hex(),
                  "history: without the stash, nothing changes");
            auto done = apply_edit(*r, e, true);
            check(done && done->empty() && git({"rev-parse", "HEAD"}) == tip->hex() &&
                      !std::filesystem::exists(dir + "/four.txt") &&
                      snapshot() + read_bytes(dir + "/one.txt") == before &&
                      git({"stash", "list"}).empty(),
                  "history: drop with the stash: the file goes, the local changes come back");
            check(apply_edit(*r, e.undo(), true) && std::filesystem::exists(dir + "/four.txt") &&
                      snapshot() + read_bytes(dir + "/one.txt") == before,
                  "history: undoing a drop brings the file back");
        }
        sh("cd '" + dir + "' && git checkout -q -- one.txt");
    }

    // Reorder: commits on different files swap; on the same lines, a
    // conflict leaves everything as it was, with the rebase list to go on.
    {
        auto h = branch_holding(*r, {*r->resolve("HEAD")}, mainline);
        const std::string old_tree = tree("HEAD");
        // four, two and three, uno: four to the bottom.
        auto plan =
            h ? plan_reorder(*h, {h->line[0]}, h->line.size()) : std::unexpected(std::string());
        auto tip = plan ? replay(*r, *plan) : std::unexpected(replay_failure{});
        check(tip && apply_edit(*r, edit_from(*r, *h, *plan, *tip, "tortilla: reorder")) &&
                  subject("HEAD") == "two and three" && subject("HEAD~2") == "four" &&
                  tree("HEAD") == old_tree,
              "history: reorder");
        commit("same.txt", "a\n", "same a");
        commit("same.txt", "b\n", "same b");
        h = branch_holding(*r, {*r->resolve("HEAD")}, mainline);
        const std::string tip_before = git({"rev-parse", "HEAD"});
        const std::string state = snapshot();
        plan = plan_reorder(*h, {h->line[0]}, 2);
        auto conflict = plan ? replay(*r, *plan) : std::unexpected(replay_failure{});
        check(!conflict && conflict.error().conflict && git({"rev-parse", "HEAD"}) == tip_before &&
                  snapshot() == state && read_bytes(dir + "/same.txt") == "b\n",
              "history: a conflicting reorder changes nothing");
        const rebase_todo todo = todo_for(*plan);
        check(todo.branch == "feature" && todo.onto == h->line[2] && todo.rows.size() == 2 &&
                  todo.rows[0].first == h->line[1] && todo.rows[1].first == h->line[0],
              "history: the rebase list it falls back to");
    }

    // Squash into the commit below, and fixup into an earlier one.
    {
        auto h = branch_holding(*r, {*r->resolve("HEAD")}, mainline);
        const std::string old_tree = tree("HEAD");
        const std::string n = count("main..feature");
        auto plan = plan_fold(*h, h->line[0], h->line[1], "same\n");
        auto tip = plan ? replay(*r, *plan) : std::unexpected(replay_failure{});
        check(tip && apply_edit(*r, edit_from(*r, *h, *plan, *tip, "tortilla: squash")) &&
                  std::stoi(count("main..feature")) == std::stoi(n) - 1 &&
                  tree("HEAD") == old_tree && subject("HEAD") == "same",
              "history: squash into the commit below");
        sh("cd '" + dir + "' && git stash push -q -m history-test2");
        commit("one.txt", "one fixed\n", "fix one");
        sh("cd '" + dir + "' && git stash pop -q --index");
        h = branch_holding(*r, {*r->resolve("HEAD")}, mainline);
        const size_t into = by_subject(*h, "uno");
        const std::string message = git({"log", "-1", "--format=%B", h->line[into].hex()});
        plan = plan_fold(*h, h->line[0], h->line[into]);
        tip = plan ? replay(*r, *plan) : std::unexpected(replay_failure{});
        const std::string tree_before = tree("HEAD");
        check(tip && apply_edit(*r, edit_from(*r, *h, *plan, *tip, "tortilla: fixup")) &&
                  git({"show", "HEAD~" + std::to_string(into - 1) + ":one.txt"}) == "one fixed" &&
                  git({"log", "-1", "--format=%B", "HEAD~" + std::to_string(into - 1)}) ==
                      message &&
                  tree("HEAD") == tree_before && subject("HEAD") == "same",
              "history: fixup into an earlier commit");
        check(snapshot() == dirty, "history: fold keeps local changes");
    }

    // Amend with changes: the files picked, as the working tree has them,
    // folded into an older commit; the rest of the index and the working
    // tree as they were.
    {
        sh("cd '" + dir +
           "' && git stash push -q -m history-test3 && printf 'two amended\\n' > two.txt && "
           "printf 'new\\n' > new.txt && printf 'staged\\n' >> base.txt && git add base.txt && "
           "printf 'unstaged\\n' >> base.txt");
        const std::string base = read_bytes(dir + "/base.txt");
        const std::string staged = git({"diff", "--cached"});
        auto h = branch_holding(*r, {*r->resolve("HEAD")}, mainline);
        const size_t at = by_subject(*h, "two and three");
        auto e = amend_with_changes(*r, *h, h->line[at], {"two.txt"}, {"new.txt"},
                                    std::string("two, three and new\n"), "tortilla: amend");
        const std::string old = "HEAD~" + std::to_string(at);
        check(e && e->keep_index && effect_of(*r, *e) == tree_effect::none && apply_edit(*r, *e) &&
                  git({"show", old + ":two.txt"}) == "two amended" &&
                  git({"show", old + ":new.txt"}) == "new" &&
                  git({"log", "-1", "--format=%B", old}) == "two, three and new",
              "history: amend with changes folds the files picked into an older commit");
        check(git({"diff", "--cached"}) == staged && read_bytes(dir + "/base.txt") == base &&
                  git({"status", "--porcelain", "--", "two.txt", "new.txt"}).empty(),
              "history: the rest of the index and working tree stay as they were");

        // A later commit changes the same lines: nothing changes at all.
        const std::string tip = git({"rev-parse", "HEAD"});
        commit("conf.txt", "a\n", "conf a");
        commit("conf.txt", "b\n", "conf b");
        sh("cd '" + dir + "' && printf 'c\\n' > conf.txt");
        const std::string index = read_bytes(dir + "/.git/index");
        h = branch_holding(*r, {*r->resolve("HEAD")}, mainline);
        auto conflict = amend_with_changes(*r, *h, h->line[1], {"conf.txt"}, {}, std::nullopt,
                                           "tortilla: amend");
        check(!conflict && conflict.error().message.find("Fixup into") != std::string::npos &&
                  read_bytes(dir + "/.git/index") == index &&
                  read_bytes(dir + "/conf.txt") == "c\n" &&
                  git({"rev-parse", "HEAD"}) == h->tip.hex(),
              "history: amend with changes that don't fold in changes nothing");
        // Nothing picked: the message alone.
        auto reword = amend_with_changes(*r, *h, h->line[1], {}, {}, std::string("conf A\n"),
                                         "tortilla: amend");
        check(reword && apply_edit(*r, *reword) && subject("HEAD~1") == "conf A" &&
                  read_bytes(dir + "/conf.txt") == "c\n" && git({"diff", "--cached"}) == staged,
              "history: amend with only a new message rewords");
        sh(g + "reset -q --hard " + tip);
        sh("cd '" + dir + "' && git checkout -q -- base.txt && git stash pop -q --index");
    }

    // Undo last commit: reset --soft, the commit's changes staged.
    {
        auto h = branch_holding(*r, {*r->resolve("HEAD")}, mainline);
        const std::string files = read_bytes(dir + "/same.txt");
        auto e = undo_last_commit(*r, *h);
        check(e && apply_edit(*r, *e) && git({"rev-parse", "HEAD"}) == h->line[1].hex() &&
                  git({"diff", "--cached", "--name-only"}).find("same.txt") != std::string::npos &&
                  read_bytes(dir + "/same.txt") == files,
              "history: undo last commit leaves its changes staged");
        check(e && apply_edit(*r, e->undo()) && git({"rev-parse", "HEAD"}) == h->tip.hex() &&
                  snapshot() == dirty,
              "history: and its undo");
    }

    // Move commits to another branch: committed on main by mistake.
    {
        sh("cd '" + dir + "' && git stash push -q -m history-test4 && git checkout -q main");
        commit("oops1.txt", "1\n", "oops one");
        commit("oops2.txt", "2\n", "oops two");
        auto h = branch_holding(*r, {*r->resolve("HEAD"), *r->resolve("HEAD~1")}, mainline);
        check(h && h->branch == "refs/heads/main" && h->line.size() == 2,
              "history: main's own commits, not yet pushed");
        auto moved = h ? move_commits(*r, *h, {h->line[0], h->line[1]}, "refs/heads/topic", true,
                                      "tortilla: move 2 commits to topic")
                       : std::unexpected(replay_failure{});
        check(moved && effect_of(*r, *moved) == tree_effect::follow && apply_edit(*r, *moved) &&
                  git({"rev-parse", "main"}) == git({"rev-parse", "origin/main"}) &&
                  git({"rev-parse", "topic"}) == h->tip.hex() &&
                  !std::filesystem::exists(dir + "/oops1.txt"),
              "history: move to a new branch");
        // And from topic onto feature, replayed there.
        auto t = load_branch_history(*r, "refs/heads/topic", mainline);
        auto onto = t ? move_commits(*r, *t, {t->line[0]}, "refs/heads/feature", false,
                                     "tortilla: move 1 commit to feature")
                      : std::unexpected(replay_failure{});
        const std::string feature_tip = git({"rev-parse", "feature"});
        check(onto && apply_edit(*r, *onto) && subject("feature") == "oops two" &&
                  git({"rev-parse", "feature~1"}) == feature_tip && subject("topic") == "oops one",
              "history: move onto another branch");
        sh("cd '" + dir + "' && git checkout -q feature && git stash pop -q --index");
    }

    // Dragging commits onto another branch: moved off their own, or copied;
    // on the branch's tip, or inserted lower down with the rest replayed.
    {
        sh("cd '" + dir +
           "' && git stash push -q -m history-test6 && git checkout -q -b drag main");
        commit("d1.txt", "d1\n", "drag one");
        commit("d2.txt", "d2\n", "drag two");
        commit("d3.txt", "d3\n", "drag three");
        sh(g + "checkout -q feature");
        auto from = load_branch_history(*r, "refs/heads/drag", mainline);
        auto onto = load_branch_history(*r, "refs/heads/topic", mainline);
        check(from && onto && from->line.size() == 3 && onto->line.size() == 1,
              "history: (fixture) two branches to drag between");
        if (from && onto)
        {
            // Onto topic's tip: a row with its label.
            const std::vector<ref> tip_refs{
                {.name = "topic", .full_name = "refs/heads/topic", .kind = ref_kind::local_branch}};
            auto at = drop_place_of(*r, onto->tip, tip_refs, mainline);
            check(at && at->onto.branch == "refs/heads/topic" && at->place == 0,
                  "history: dropped on a branch's tip, they go on top of it");
            auto plan = plan_insert(*r, *onto, {from->line[0]}, 0);
            check(plan && plan->base == onto->tip && plan->steps.size() == 1,
                  "history: the plan: the commit picked on the tip");
            auto moved = transplant_commits(*r, *onto, 0, {from->line[0]}, &*from,
                                            "tortilla: move 1 commit to topic");
            check(moved && moved->moves.size() == 2 && !moved->pushed &&
                      effect_of(*r, *moved) == tree_effect::none && apply_edit(*r, *moved) &&
                      subject("topic") == "drag three" &&
                      git({"rev-parse", "topic~1"}) == onto->tip.hex() &&
                      subject("drag") == "drag two",
                  "history: moved onto another branch's tip, and off its own");
            check(moved && apply_edit(*r, moved->undo()) &&
                      git({"rev-parse", "drag"}) == from->tip.hex() &&
                      git({"rev-parse", "topic"}) == onto->tip.hex(),
                  "history: undoing the move puts both branches back");
            if (moved) apply_edit(*r, *moved);

            // Into topic below its tip: inserted, the commit above replayed.
            from = load_branch_history(*r, "refs/heads/drag", mainline);
            onto = load_branch_history(*r, "refs/heads/topic", mainline);
            at = drop_place_of(*r, onto->line[1], {}, mainline);
            check(at && at->onto.branch == "refs/heads/topic" && at->place == 1,
                  "history: dropped on a commit in a branch, they go in front of it");
            const std::string drag_tip = git({"rev-parse", "drag"});
            auto copied = transplant_commits(*r, *onto, 1, {from->line[1]}, nullptr,
                                             "tortilla: copy 1 commit to topic");
            check(copied && copied->moves.size() == 1 && apply_edit(*r, *copied) &&
                      subject("topic") == "drag three" && subject("topic~1") == "drag one" &&
                      subject("topic~2") == "oops one" && git({"show", "topic:d1.txt"}) == "d1" &&
                      git({"rev-parse", "drag"}) == drag_tip,
                  "history: copied into the middle of a branch, the source untouched");
            check(git({"reflog", "-1", "--format=%gs", "topic"}) ==
                      "tortilla: copy 1 commit to topic",
                  "history: the copy's reflog");

            // Two moved from topic into the middle of drag, oldest first, the
            // newest of drag replayed above them.
            onto = load_branch_history(*r, "refs/heads/topic", mainline);
            from = load_branch_history(*r, "refs/heads/drag", mainline);
            auto two = transplant_commits(*r, *from, 1, {onto->line[1], onto->line[0]}, &*onto,
                                          "tortilla: move 2 commits to drag");
            check(two && apply_edit(*r, *two) && subject("drag") == "drag two" &&
                      subject("drag~1") == "drag three" && subject("drag~2") == "drag one" &&
                      subject("drag~3") == "drag one" && subject("topic") == "oops one",
                  "history: two moved into the middle of a branch, oldest first");

            // Refusals.
            onto = load_branch_history(*r, "refs/heads/topic", mainline);
            from = load_branch_history(*r, "refs/heads/drag", mainline);
            check(plan_insert(*r, *onto, {onto->line[0]}, 0).error() ==
                      rap::i18n::format(_("on {0} already"), "topic"),
                  "history: refused: on the branch already");
            check(plan_insert(*r, *from, {*r->resolve("main")}, 0).error() ==
                      rap::i18n::format(_("on {0} already"), "drag"),
                  "history: refused: below the place already");
            check(plan_insert(*r, *onto, {from->line[0]}, 5).error() ==
                      rap::i18n::format(_("not on {0}"), "topic"),
                  "history: refused: past the branch's line");
            check(!transplant_commits(*r, *from, 0, {from->line[0]}, &*from, "x") &&
                      transplant_commits(*r, *from, 0, {from->line[0]}, &*from, "x")
                              .error()
                              .message == _("the same branch"),
                  "history: refused: onto its own branch");
            auto wm = load_branch_history(*r, "refs/heads/withmerge", mainline);
            check(wm && plan_insert(*r, *onto, {wm->line[1]}, 0).error() == _("a merge"),
                  "history: refused: a merge");
            check(wm && plan_insert(*r, *wm, {from->line[0]}, 2).error() == _("a merge"),
                  "history: refused: a merge to replay above the place");
            auto side = load_branch_history(*r, "refs/heads/side", mainline);
            check(side && plan_insert(*r, *side, {from->line[0]}, 0).error() ==
                              _("in another worktree"),
                  "history: refused: a branch checked out in another worktree");
            const std::vector<ref> remote_refs{{.name = "origin/main",
                                                .full_name = "refs/remotes/origin/main",
                                                .kind = ref_kind::remote_branch}};
            auto remote = drop_place_of(*r, *r->resolve("origin/main"), remote_refs, mainline);
            check(!remote && remote.error() == _("not a local branch"),
                  "history: refused: dropped on a remote's branch");
            auto mainline_tip = drop_place_of(*r, *r->resolve("origin/main"), {}, mainline);
            check(!mainline_tip && mainline_tip.error() == _("merged"),
                  "history: refused: on the mainline");
            const std::vector<ref> two_tips{
                {.name = "a", .full_name = "refs/heads/a", .kind = ref_kind::local_branch},
                {.name = "b", .full_name = "refs/heads/b", .kind = ref_kind::local_branch}};
            auto both = drop_place_of(*r, onto->tip, two_tips, mainline);
            check(!both && both.error() == _("several branches end there"),
                  "history: refused: several branches end on the row");
        }
        sh("cd '" + dir + "' && git stash pop -q --index");
        check(snapshot() == dirty, "history: (fixture) local changes back after dragging");
    }

    // Pushed commits: allowed, with a warning.
    {
        sh(g + "push -q -u origin feature");
        commit("five.txt", "five\n", "five");
        auto h = branch_holding(*r, {*r->resolve("HEAD")}, mainline);
        check(h && rewrites_pushed(*r, *h, h->line[1]) && !rewrites_pushed(*r, *h, h->line[0]),
              "history: pushed commits are known");
        auto plan = plan_reword(*h, h->line[1], "pushed\n");
        auto tip = plan ? replay(*r, *plan) : std::unexpected(replay_failure{});
        const auto edited = tip ? std::optional(edit_from(*r, *h, *plan, *tip, "x")) : std::nullopt;
        check(edited && edited->pushed && edited->lease == h->upstream_tip,
              "history: rewriting them says so, and what the upstream was");
        const oid at = *h->upstream_tip, to = tip ? *tip : oid{};
        check(edited &&
                  force_push_args(*edited) ==
                      std::vector<std::string>{"push",
                                               "--force-with-lease=refs/heads/feature:" + at.hex(),
                                               "origin", to.hex() + ":refs/heads/feature"} &&
                  force_push_args(history_edit{.moves = {{"refs/heads/main", at, to}}, .lease = at})
                      .empty(),
              "history: the force push, leased on that, to the upstream only");
    }

    // Names beyond ASCII.
    {
        const std::string a = "\xc3\xbcn\xc3\xaf c\xc3\xb8"
                              "d\xc3\xa9 \xe2\x9c\x93.txt";
        const std::string b = "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e.txt";
        commit(a, "u\n", "unicode a");
        commit(b, "j\n", "unicode b");
        auto h = branch_holding(*r, {*r->resolve("HEAD")}, mainline);
        const std::string old_tree = tree("HEAD");
        auto plan = plan_combine(*h, {h->line[0], h->line[1]}, "unicode\n");
        auto tip = plan ? replay(*r, *plan) : std::unexpected(replay_failure{});
        check(tip && apply_edit(*r, edit_from(*r, *h, *plan, *tip, "x")) &&
                  tree("HEAD") == old_tree && read_bytes(dir + "/" + a) == "u\n",
              "history: combine with non-ASCII names");
        h = branch_holding(*r, {*r->resolve("HEAD")}, mainline);
        auto drop = plan_drop(*h, {h->line[0]});
        sh("cd '" + dir + "' && git stash push -q -m history-test5");
        auto dropped = drop ? replay(*r, *drop) : std::unexpected(replay_failure{});
        auto e = dropped ? std::optional(edit_from(*r, *h, *drop, *dropped, "x")) : std::nullopt;
        const auto effect = e ? effect_of(*r, *e) : tree_effect::none;
        const std::string status_before = git({"status", "--porcelain"});
        check(e && effect == tree_effect::follow,
              ("history: drop with non-ASCII names follows the tree (effect " +
               std::to_string(int(effect)) + ", status \"" + status_before + "\", libgit2 \"" +
               libgit2_status(*r, true) + "\")").c_str());
        const bool applied = e && apply_edit(*r, *e);
        const std::string status = git({"status", "--porcelain"});
        check(applied && !std::filesystem::exists(dir + "/" + a) &&
                  !std::filesystem::exists(dir + "/" + b) && status == "?? untracked.bin",
              ("history: drop with non-ASCII names (applied " + std::to_string(applied) +
               ", status \"" + status + "\")").c_str());
        sh("cd '" + dir + "' && git stash pop -q --index");
    }

    // The force push after an edit is leased on the upstream the edit was
    // made from, not on whatever was fetched since: Bob's push, fetched by
    // Alice after her rewrite, is still not overwritten.
    {
        const std::string remote = root + "/lease-origin.git", alice = root + "/lease-alice",
                          bob = root + "/lease-bob";
        const std::string ag = "git -C '" + alice + "' ", bg = "git -C '" + bob + "' ";
        auto setup = [&](const std::string& who, const std::string& name)
        {
            const std::string w = "git -C '" + who + "' ";
            sh(w + "config user.name " + name + " && " + w + "config user.email " + name +
               "@example.com && " + w + "config core.autocrlf false");
        };
        sh("git init -q --bare -b main '" + remote + "' && git clone -q '" + remote + "' '" +
           alice + "' 2>&1");
        setup(alice, "Alice");
        sh("cd '" + alice +
           "' && printf 'a\\n' > a.txt && git add a.txt && git commit -q -m a && " +
           "printf 'b\\n' > b.txt && git add b.txt && git commit -q -m b && git push -q -u origin "
           "main");
        sh("git clone -q '" + remote + "' '" + bob + "' 2>&1");
        setup(bob, "Bob");
        auto ar = repo::open(alice);
        auto h =
            ar ? load_branch_history(*ar, "refs/heads/main", "") : std::unexpected(std::string());
        auto plan =
            h ? plan_reword(*h, h->line[0], "b, reworded\n") : std::unexpected(std::string());
        auto tip = plan ? replay(*ar, *plan) : std::unexpected(replay_failure{});
        std::optional<history_edit> e;
        if (tip) e = edit_from(*ar, *h, *plan, *tip, "tortilla: reword");
        check(e && e->pushed && apply_edit(*ar, *e),
              "history lease: Alice rewrites a pushed commit");
        sh("cd '" + bob +
           "' && printf 'c\\n' > c.txt && git add c.txt && git commit -q -m c && "
           "git push -q origin main");
        const std::string bobs =
            run_git(bob, {"rev-parse", "HEAD"}, git_output::stdout_only).output;
        sh(ag + "fetch -q origin");
        if (e)
        {
            const auto args = force_push_args(*e);
            const git_result pushed = run_git(alice, args);
            const std::string there =
                run_git(remote, {"rev-parse", "refs/heads/main"}, git_output::stdout_only).output;
            check(!args.empty() && !pushed.ok() && there == bobs,
                  "history lease: a push fetched since the edit isn't overwritten");
        }
        // An edit made after that fetch leases on Bob's commit, seen: it goes.
        auto seen =
            ar ? load_branch_history(*ar, "refs/heads/main", "") : std::unexpected(std::string());
        auto again = seen ? plan_reword(*seen, seen->line.back(), "a, reworded\n")
                          : std::unexpected(std::string());
        auto again_tip = again ? replay(*ar, *again) : std::unexpected(replay_failure{});
        if (again_tip)
        {
            const history_edit e2 = edit_from(*ar, *seen, *again, *again_tip, "tortilla: reword");
            const bool applied = e2.pushed && e2.lease && apply_edit(*ar, e2).has_value();
            const bool pushed = applied && run_git(alice, force_push_args(e2)).ok();
            const std::string there =
                run_git(remote, {"rev-parse", "refs/heads/main"}, git_output::stdout_only).output;
            check(pushed && there == again_tip->hex() + "\n",
                  "history lease: the push goes when the upstream is as the edit saw it");
        }
        else
            check(false, "history lease: the second edit replays");
    }

    // A commit in SVN (git svn's git-svn-id line) is never rewritten, by any
    // way in: a menu's plan, a drag's reorder, a replay or an edit applied.
    {
        const std::string sd = root + "/history-svn";
        const std::string sg = "git -C '" + sd + "' ";
        sh("git init -q -b main '" + sd + "' && " + sg + "config user.name Tester && " + sg +
           "config user.email t@example.com && " + sg + "config core.autocrlf false");
        // A commit of `file`, its message's paragraphs a -m each.
        auto svn_commit = [&](const std::string& file, const std::string& paragraphs)
        {
            sh("cd '" + sd + "' && printf '%s' '" + file + "' > '" + file + "' && git add -- '" +
               file + "' && git commit -q " + paragraphs);
        };
        svn_commit("zero.txt", "-m zero");
        svn_commit("svn.txt", "-m 'in svn' -m 'git-svn-id: https://svn.example/trunk@1 "
                              "0b9d2c1e-0000-0000-0000-000000000000'");
        svn_commit("a.txt", "-m 'local a'");
        svn_commit("b.txt", "-m 'local b'");
        auto sr = repo::open(sd);
        auto h = sr ? load_branch_history(*sr, "refs/heads/main", "")
                    : std::unexpected(std::string("no repository"));
        check(h && h->line.size() == 4, "history svn: the line");
        if (sr && h && h->line.size() == 4)
        {
            const oid b = h->line[0], a = h->line[1], in = h->line[2], zero = h->line[3];
            auto refused = [](const auto& plan)
            { return !plan && plan.error() == std::string(_("in SVN")); };
            // Dragging b below the SVN commit replays it: refused. Above a,
            // it rewrites local commits only: fine.
            check(refused(plan_reorder(*h, {b}, 3)) && refused(plan_reorder(*h, {zero}, 0)),
                  "history svn: a reorder that rewrites it is refused");
            check(plan_reorder(*h, {b}, 2).has_value(), "history svn: one above it is not");
            check(refused(plan_reword(*h, in, "x\n")) && refused(plan_drop(*h, {in})) &&
                      refused(plan_fold(*h, a, in)) && refused(plan_combine(*h, {a, in}, "x\n")) &&
                      refused(plan_reword(*h, zero, "x\n")),
                  "history svn: reword, drop, fold and combine refuse it and what's below");
            check(plan_reword(*h, a, "x\n").has_value() && plan_drop(*h, {b}).has_value(),
                  "history svn: the commits above it can be edited");
            auto moved = move_commits(*sr, *h, {in}, "refs/heads/elsewhere", true, "x");
            check(!moved && moved.error().message == _("in SVN"),
                  "history svn: moving it to another branch is refused");
            // A plan made by hand, past the checks: replay won't make it.
            edit_plan by_hand{.branch = h->branch, .old_tip = h->tip, .base = zero};
            by_hand.steps = {{.commit = in, .message = std::string("rewritten\n")},
                             {.commit = a},
                             {.commit = b}};
            auto tip = replay(*sr, by_hand);
            check(!tip && !tip.error().conflict && tip.error().message == _("in SVN"),
                  "history svn: replay refuses to rewrite it");
            // Nor does applying an edit that leaves it behind, the branch
            // moved below it.
            const history_edit back{.reflog = "x", .moves = {{h->branch, h->tip, zero}}};
            auto applied = apply_edit(*sr, back);
            check(!applied && sr->resolve("main") == b,
                  "history svn: an edit that leaves it behind isn't applied");
            // Undo last commit, with the SVN commit on top.
            sh(sg + "reset -q --hard HEAD~2");
            auto top = load_branch_history(*sr, "refs/heads/main", "");
            auto undo =
                top ? undo_last_commit(*sr, *top) : std::unexpected(std::string("no history"));
            check(!undo && undo.error() == _("in SVN"), "history svn: undo last commit refuses it");
        }
    }
}

// What libgit2 answers in process against what git itself says, on
// repositories with the cases that differ most: packed and loose refs, refs
// with slashes and beyond ASCII, a branch named like a hash, annotated and
// lightweight tags, upstreams (gone ones too), a linked worktree, a
// detached HEAD, an unborn branch and an includeIf config. Then the same
// reads with git off PATH: they must not need it.
std::string labels_text(const tortilla::ref_map& refs)
{
    std::vector<std::string> lines;
    for (const auto& [id, labels] : refs)
        for (const tortilla::ref& r : labels)
            lines.push_back(id.hex() + ' ' + r.full_name + ' ' + r.name + ' ' +
                            std::to_string(int(r.kind)) + (r.current ? " current" : "") +
                            (r.annotated ? " annotated" : "") + " up=" + r.upstream +
                            " wt=" + r.worktree + (r.remote_default ? " default" : ""));
    std::ranges::sort(lines);
    std::string out;
    for (const std::string& l : lines) out += l + '\n';
    return out;
}

std::vector<std::string> lines_of(const std::string& text)
{
    std::vector<std::string> out;
    for (std::string_view rest = text; !rest.empty();)
    {
        const size_t nl = rest.find('\n');
        out.emplace_back(rest.substr(0, nl));
        rest.remove_prefix(nl == std::string_view::npos ? rest.size() : nl + 1);
    }
    return out;
}

// Commit & Push: straight to the upstream when it's a fast-forward, else
// the Push dialog, with Force with lease after an amend of a pushed commit.
void push_route_tests(const std::string& root)
{
    using namespace tortilla;
    const std::string origin = root + "/route-origin.git", dir = root + "/route",
                      other = root + "/route-other";
    const std::string g = "git -C '" + dir + "' ";
    sh("git init -q --bare -b main '" + origin + "' && git init -q -b main '" + dir + "' && " + g +
       "config user.name Tester && " + g + "config user.email t@example.com && " + g +
       "remote add origin '" + origin + "' && " + g + "commit -q --allow-empty -m one && " + g +
       "push -q -u origin main");
    auto head = [&] { return git_out(dir, {"rev-parse", "HEAD"}); };

    std::string before = head();
    sh(g + "commit -q --allow-empty -m two");
    check(push_route_after_commit(dir, "main", before) == push_route::direct,
          "push route: a new commit on the upstream's tip goes straight");
    before = head();
    sh(g + "commit -q --amend --allow-empty -m two-again");
    check(push_route_after_commit(dir, "main", before) == push_route::direct,
          "push route: amending an unpushed commit still goes straight");
    sh(g + "push -q origin main");
    before = head();
    sh(g + "commit -q --amend --allow-empty -m two-amended");
    check(push_route_after_commit(dir, "main", before) == push_route::dialog_force,
          "push route: amending a pushed commit asks, with a force");

    // Someone else's commit on the upstream: never forced over.
    sh(g + "reset -q --hard origin/main && git clone -q '" + origin + "' '" + other +
       "' && git -C '" + other + "' -c user.name=O -c user.email=o@example.com commit -q " +
       "--allow-empty -m theirs && git -C '" + other + "' push -q origin main && " + g +
       "fetch -q origin");
    before = head();
    sh(g + "commit -q --allow-empty -m mine");
    check(push_route_after_commit(dir, "main", before) == push_route::dialog,
          "push route: an upstream with commits of its own asks, without a force");

    sh(g + "switch -q -c topic && " + g + "commit -q --allow-empty -m topic");
    check(push_route_after_commit(dir, "topic", head()) == push_route::dialog &&
              push_route_after_commit(dir, "", head()) == push_route::dialog,
          "push route: no upstream (or no branch) asks");
}

void libgit2_parity_tests(const std::string& root)
{
    using namespace tortilla;
    namespace fs = std::filesystem;
    const std::string up = root + "/parity-upstream.git", dir = root + "/parity",
                      wt = root + "/parity-wt", empty = root + "/parity-unborn";
    const std::string g = "git -C '" + dir + "' ";
    sh("git init -q --bare -b main '" + up + "'");
    sh("git init -q -b main '" + dir + "' && " + g + "config user.name Tester && " + g +
       "config user.email t@example.com && " + g + "config core.autocrlf false");
    sh(g + "commit -q --allow-empty -m one && " + g + "commit -q --allow-empty -m two && " + g +
       "commit -q --allow-empty -m three");
    sh(g + "remote add origin '" + up + "' && " + g + "push -q origin main 2>/dev/null");
    // origin: main two ahead of ours (as fetched), a feature branch with
    // slashes, one beyond ASCII, and HEAD naming main.
    sh(g + "branch -q 'feature/deep/x' HEAD~1 && " + g + "branch -q 'café' HEAD~2 && " + g +
       "push -q origin 'feature/deep/x' 'café' 2>/dev/null && " + g + "fetch -q origin && " + g +
       "remote set-head origin main");
    sh(g + "branch -q --set-upstream-to=origin/feature/deep/x 'feature/deep/x' && " + g +
       "branch -q --set-upstream-to=origin/café 'café' && " + g +
       "branch -q --set-upstream-to=origin/main main && " + g + "reset -q --hard HEAD~2");
    // Ahead too, and a branch whose upstream is gone.
    sh(g + "commit -q --allow-empty -m ahead && " + g + "branch -q gone && " + g +
       "config branch.gone.remote origin && " + g + "config branch.gone.merge refs/heads/gone");
    // Tags: annotated and lightweight; then everything packed, and more refs
    // loose on top, one a branch named like a commit's short hash.
    const std::string one = git_out(dir, {"rev-parse", "HEAD~1"});
    sh(g + "tag -a -m release v1 HEAD~1 && " + g + "tag v2 HEAD && " + g + "pack-refs --all && " +
       g + "tag -a -m later v3 HEAD && " + g + "branch -q " + one.substr(0, 7) + " HEAD && " + g +
       "branch -q local-only HEAD~1");
    sh(g + "worktree add -q '" + wt + "' 'feature/deep/x' 2>/dev/null");
    // includeIf on this repository's folder: an address only it has.
    const std::string extra = root + "/parity-extra.cfg";
    sh("printf '[user]\\n\\temail = included@example.com\\n' > '" + extra + "'");
    // The folder as git spells its git dir (C:/x/y on Windows, not C:\x\y),
    // which is what a gitdir: pattern is matched against.
    std::string git_dir = git_out(dir, {"rev-parse", "--absolute-git-dir"});
    git_dir.erase(git_dir.rfind('/') + 1);  // parity/.git -> parity/
    sh(g + "config --add 'includeIf.gitdir:" + git_dir + ".path' '" + extra + "' && " + g +
       "config remote.origin.skipfetchall false && " + g + "remote add other '" + up + "' && " + g +
       "config remote.other.skipfetchall yes");
    sh("git init -q -b fresh '" + empty + "'");

    auto r = repo::open(dir);
    check(r.has_value(), "parity: the repository opens");
    if (!r) return;

    // The log's labels: every field as for-each-ref gave them.
    const std::string labels = labels_text(r->refs());
    check(!labels.empty() && labels == labels_text(r->refs_by_git()),
          "parity: the log's labels through libgit2 are git's");
    check(labels.find("wt=" + fs::weakly_canonical(fs::path(wt)).generic_string()) !=
                  std::string::npos ||
              labels.find("wt=" + wt) != std::string::npos,
          "parity: a branch checked out in a linked worktree says where");
    if (labels != labels_text(r->refs_by_git()))
        std::printf("libgit2:\n%sgit:\n%s", labels.c_str(), labels_text(r->refs_by_git()).c_str());

    // for-each-ref <prefixes>.
    auto listed = [&](const repo& in, const std::vector<std::string>& prefixes)
    {
        std::string out;
        if (auto refs = in.refs_under(prefixes))
            for (const repo::listed_ref& l : *refs)
                out += l.target.hex() + ' ' + l.full_name + ' ' + l.symref + '\n';
        return out;
    };
    for (const std::vector<std::string>& prefixes :
         {std::vector<std::string>{"refs/remotes/origin/"},
          std::vector<std::string>{"refs/heads/", "refs/remotes/"}, std::vector<std::string>{}})
    {
        std::vector<std::string> args{"for-each-ref",
                                      "--format=%(objectname) %(refname) %(symref)"};
        args.insert(args.end(), prefixes.begin(), prefixes.end());
        const std::string theirs = git_out(dir, args) + '\n';
        const std::string ours = listed(*r, prefixes);
        check(ours == theirs, "parity: refs under a prefix, as for-each-ref lists them");
        if (ours != theirs) std::printf("libgit2:\n%sgit:\n%s", ours.c_str(), theirs.c_str());
    }

    // Upstreams, ahead/behind, the branch hint. Two .merge entries: the
    // first, as git takes it.
    sh(g + "branch -q --no-track twomerge HEAD && " + g +
       "config branch.twomerge.remote origin && " + g +
       "config --add branch.twomerge.merge refs/heads/main && " + g +
       "config --add branch.twomerge.merge 'refs/heads/feature/deep/x'");
    check(labels_text(r->refs()) == labels_text(r->refs_by_git()),
          "parity: the labels with a branch of two .merge entries");
    for (const char* b : {"main", "feature/deep/x", "café", "gone", "local-only", "twomerge"})
        check(r->upstream_ref(b) == git_out(dir, {"for-each-ref", "--format=%(upstream)",
                                                  std::string("refs/heads/") + b}),
              (std::string("parity: %(upstream) of ") + b).c_str());
    sh(g + "branch -q -D twomerge");
    {
        const auto counts = r->ahead_behind(*r->resolve("main"), *r->resolve("origin/main"));
        check(counts &&
                  std::to_string(counts->first) + '\t' + std::to_string(counts->second) ==
                      git_out(dir, {"rev-list", "--left-right", "--count", "main...origin/main"}),
              "parity: ahead and behind, as rev-list --left-right --count");
        const current_state s = current_against_upstream(dir);
        check(s.branch == git_out(dir, {"symbolic-ref", "-q", "--short", "HEAD"}) &&
                  s.upstream ==
                      git_out(dir, {"rev-parse", "--abbrev-ref", "--symbolic-full-name", "@{u}"}) &&
                  s.ahead == 1 && s.behind == 2,
              "parity: the branch hint (branch, upstream, ahead 1, behind 2)");
    }

    // Revisions: a range, a hash-like branch (the branch, as git takes it),
    // ancestry, and what doesn't resolve.
    check(r->revision_exists("HEAD~1") && r->revision_exists("origin/main..main") &&
              r->revision_exists("main...origin/main") && !r->revision_exists("no-such-thing") &&
              !r->revision_exists("main..no-such-thing"),
          "parity: revisions and ranges that resolve, and those that don't");
    check(r->resolve(one.substr(0, 7)) &&
              r->resolve(one.substr(0, 7))->hex() ==
                  git_out(dir, {"rev-parse", one.substr(0, 7) + "^{commit}"}),
          "parity: a branch named like a short hash is the branch, as git takes it");
    check(r->resolve("v1")->hex() == git_out(dir, {"rev-parse", "v1^{commit}"}),
          "parity: an annotated tag resolves to its commit");

    // Config: includeIf, multi-valued keys, booleans. (Global and system
    // addresses come first where the machine has them, a CI runner's say:
    // the same list as git's, ending in the repository's and the included.)
    const std::vector<std::string> emails = config_values(dir, "user.email");
    const std::vector<std::string> git_emails =
        lines_of(git_out(dir, {"config", "--get-all", "user.email"}));
    check(emails == git_emails && emails.size() >= 2 &&
              emails[emails.size() - 2] == "t@example.com" &&
              emails.back() == "included@example.com",
          "parity: an includeIf gitdir config, as git config --get-all reads it");
    if (emails != git_emails || emails.empty() || emails.back() != "included@example.com")
    {
        std::string ours, theirs;
        for (const std::string& e : emails) ours += e + ' ';
        for (const std::string& e : git_emails) theirs += e + ' ';
        std::printf("  includeIf gitdir:%s: libgit2 [%s], git [%s]\n", git_dir.c_str(),
                    ours.c_str(), theirs.c_str());
    }
    check(fetch_all_remotes(dir) == std::vector<std::string>{"origin"} &&
              git_out(dir, {"remote"}) == "origin\nother",
          "parity: remotes to fetch, skipFetchAll yes left out");
    check(config_bool(dir, "remote.other.skipfetchall") == true &&
              config_bool(dir, "remote.origin.skipfetchall") == false &&
              !config_bool(dir, "remote.none.skipfetchall"),
          "parity: boolean config values");

    // The sync check's tips, the forge's commit lists.
    {
        const auto tips = local_tips(dir, {"origin"});
        std::string ours;
        for (const branch_tip& t : tips.at("origin")) ours += t.sha + ' ' + t.name + '\n';
        std::string theirs;
        for (const std::string& line :
             lines_of(git_out(dir, {"for-each-ref", "--format=%(objectname) %(refname:lstrip=3)",
                                    "refs/remotes/origin/"})))
            if (!line.ends_with(" HEAD")) theirs += line + '\n';
        check(ours == theirs, "parity: the sync check's remote tips");
        const auto commits = pull_request_commits(dir, "origin/main", "main", 10);
        std::string joined;
        for (const std::string& c : commits) joined += (joined.empty() ? "" : "\n") + c;
        check(commits.size() == 2 && joined == git_out(dir, {"rev-list", "--max-count=10",
                                                             "origin/main", "^main", "--"}),
              "parity: a pull request's commits, as rev-list");
        std::vector<forge_remote> remotes{{.name = "origin"}};
        check(remote_with_commit(dir, git_out(dir, {"rev-parse", "café"}), remotes) ==
                      &remotes[0] &&
                  !remote_with_commit(dir, git_out(dir, {"rev-parse", "HEAD"}), remotes),
              "parity: the remote holding a commit, as for-each-ref --contains");
    }
    {
        // feature/deep/x is checked out in the worktree: it stays.
        sh(g + "branch -q behind origin/café && " + g +
           "branch -q --set-upstream-to=origin/main behind");
        sh(g + "update-ref refs/remotes/origin/behind \"$(" + g + "rev-parse origin/main)\" && " +
           g + "branch -q --set-upstream-to=origin/behind behind");
        const auto ff = fast_forward_targets(dir);
        check(ff.size() == 1 && ff[0].branch == "behind" &&
                  ff[0].to == git_out(dir, {"rev-parse", "origin/main"}),
              "parity: the branches sync may fast-forward");
        sh(g + "branch -q -D behind && " + g + "update-ref -d refs/remotes/origin/behind");
    }

    // A linked worktree: its common directory, its own HEAD.
    {
        auto w = repo::open(wt);
        check(w && fs::equivalent(fs::path(w->common_dir()),
                                  fs::path(git_out(wt, {"rev-parse", "--path-format=absolute",
                                                        "--git-common-dir"}))),
              "parity: a linked worktree's common directory");
        check(w && labels_text(w->refs()) == labels_text(w->refs_by_git()),
              "parity: the labels seen from a linked worktree");
        check(current_against_upstream(wt).branch == "feature/deep/x",
              "parity: a linked worktree's branch");
    }
    // Detached, then unborn.
    sh(g + "checkout -q --detach HEAD~1");
    check(labels_text(r->refs()) == labels_text(r->refs_by_git()) &&
              current_against_upstream(dir).branch.empty(),
          "parity: a detached HEAD's labels and branch hint");
    sh(g + "checkout -q main");
    if (auto e = repo::open(empty))
        check(e->refs().empty() && e->refs_by_git().empty() &&
                  current_against_upstream(empty).branch == "fresh" &&
                  current_against_upstream(empty).upstream.empty(),
              "parity: an unborn branch has no labels, and is the branch");

    // LFS: said by a .gitattributes in the index, as the attr pathspec has it.
    {
        const std::string lfs = root + "/parity-lfs";
        const std::string l = "git -C '" + lfs + "' ";
        sh("git init -q -b main '" + lfs + "' && " + l +
           "config core.autocrlf false && mkdir -p '" + lfs +
           "/sub' && printf '*.bin filter=lfs\\n' > '" + lfs +
           "/sub/.gitattributes' && printf 'x' > '" + lfs + "/sub/a.bin' && " + l + "add -A");
        check(uses_lfs(lfs) && !git_out(lfs, {"ls-files", "--", ":(attr:filter=lfs)"}).empty(),
              "parity: a repository using LFS, from a nested .gitattributes");
        check(!uses_lfs(dir) && git_out(dir, {"ls-files", "--", ":(attr:filter=lfs)"}).empty(),
              "parity: a repository not using LFS");
    }

    // Upstreams (and an address) set by an includeIf hasconfig: config,
    // which libgit2 skips: git sees them, and so must the labels, the
    // branch hint, Browse References, the sync's fast-forwards, history
    // edits and their commits.
    {
        const std::string hc = root + "/parity-hasconfig-upstream";
        const std::string inc = root + "/parity-hasconfig-upstream.cfg";
        const std::string h = "git -C '" + hc + "' ";
        sh("git init -q -b main '" + hc + "' && " + h + "config user.name Tester && " + h +
           "config user.email t@example.com && " + h + "config core.autocrlf false");
        sh(h + "commit -q --allow-empty -m one && " + h + "commit -q --allow-empty -m two");
        // origin (never fetched) a commit ahead of main and side.
        sh(h + "remote add origin https://example.com/hasconfig.git && " + h +
           "update-ref refs/remotes/origin/main HEAD && " + h +
           "update-ref refs/remotes/origin/side HEAD && " + h +
           "branch -q --no-track split HEAD && " + h + "reset -q --hard HEAD~1 && " + h +
           "branch -q side HEAD");
        sh("printf '[branch \"main\"]\\n\\tremote = origin\\n\\tmerge = refs/heads/main\\n"
           "[branch \"side\"]\\n\\tremote = origin\\n\\tmerge = refs/heads/side\\n"
           "[branch \"split\"]\\n\\tremote = origin\\n\\tmerge = refs/heads/side\\n"
           "\\tmerge = refs/heads/main\\n"
           "[user]\\n\\temail = hasconfig-upstream@example.com\\n' > '" +
           inc + "' && " + h +
           "config 'includeIf.hasconfig:remote.*.url:https://example.com/**.path' '" + inc + "'");
        check(git_out(hc, {"for-each-ref", "--format=%(upstream)", "refs/heads/main"}) ==
                  "refs/remotes/origin/main",
              "hasconfig parity: git sees the upstream an includeIf hasconfig: sets");
        auto c = repo::open(hc);
        check(c.has_value(), "hasconfig parity: the repository opens");
        if (c)
        {
            check(!c->upstream_in_process("main") &&
                      c->upstream_ref("main") == "refs/remotes/origin/main" &&
                      c->upstream_of("side") == "origin/side" && c->upstream_ref("none").empty(),
                  "hasconfig parity: upstreams, from git when libgit2 can't read the config");
            const std::string labels = labels_text(c->refs());
            check(labels == labels_text(c->refs_by_git()) &&
                      labels.find("refs/heads/side side 1 up=refs/remotes/origin/side") !=
                          std::string::npos,
                  "hasconfig parity: the log's labels carry the upstreams");
            if (labels != labels_text(c->refs_by_git()))
                std::printf("ours:\n%sgit:\n%s", labels.c_str(),
                            labels_text(c->refs_by_git()).c_str());
            const current_state s = current_against_upstream(hc);
            check(s.branch == "main" && s.upstream == "origin/main" && s.behind == 1 &&
                      s.ahead == 0,
                  "hasconfig parity: the branch hint (upstream origin/main, behind 1)");
            const auto ff = fast_forward_targets(hc);
            check(ff.size() == 1 && ff[0].branch == "side" &&
                      ff[0].upstream == "refs/remotes/origin/side",
                  "hasconfig parity: the sync fast-forwards a branch tracking through it");
            const ref_list_result browsed = list_refs(hc);
            const auto side =
                std::ranges::find(browsed.refs, std::string("refs/heads/side"), &ref_entry::full);
            check(side != browsed.refs.end() && side->upstream.find("origin/side") == 0,
                  "hasconfig parity: Browse References' upstream");
            const auto history = load_branch_history(*c, "refs/heads/side", "refs/heads/main");
            check(history && history->upstream == "refs/remotes/origin/side" &&
                      history->push_remote == "origin" && history->push_ref == "refs/heads/side",
                  "hasconfig parity: a history edit's upstream and force push");
            // Two .merge entries: the upstream is the first's, as git's @{u};
            // and no force push, as git push refuses one (the lease's
            // upstream and the push's branch can't be told apart).
            const auto split = load_branch_history(*c, "refs/heads/split", "refs/heads/main");
            check(split &&
                      split->upstream ==
                          git_out(hc, {"rev-parse", "--symbolic-full-name", "split@{u}"}) &&
                      split->upstream == "refs/remotes/origin/side" &&
                      force_push_args(
                          history_edit{.moves = {{"refs/heads/split", split->tip, split->tip}},
                                       .lease = split->upstream_tip,
                                       .push_remote = split->push_remote,
                                       .push_ref = split->push_ref})
                          .empty(),
                  "hasconfig parity: two .merge entries: @{u}'s upstream, no force push");
            // A commit made in process signs as git would: the included
            // address (or the environment's, which git var takes first).
            const std::string ident = git_out(hc, {"var", "GIT_COMMITTER_IDENT"});
            const size_t at = ident.find('<'), end = ident.find('>');
            const std::string email =
                at < end && end != std::string::npos ? ident.substr(at + 1, end - at - 1) : "";
            sh("printf x > '" + hc + "/f.txt' && " + h + "add f.txt");
            const auto made = staged_commit(*c);
            check(made && !email.empty() &&
                      git_out(hc, {"log", "-1", "--format=%ce", made->hex()}) == email,
                  "hasconfig parity: a commit made in process has git's committer");

            // Without git: every label and row still there, the upstreams
            // that only git could say left out.
            const std::string path = rap::sys::env("PATH").value_or("");
            const std::string nowhere = root + "/parity-hasconfig-no-git";
            fs::create_directories(rap::sys::path_from_utf8(nowhere));
            set_env("PATH", nowhere);
            const std::string bare_labels = labels_text(c->refs());
            const ref_list_result rows = list_refs(hc);
            set_env("PATH", path);
            check(bare_labels.find("refs/heads/side side 1 up= ") != std::string::npos &&
                      bare_labels.find("refs/remotes/origin/main") != std::string::npos,
                  "hasconfig, no git: the log's labels, without the upstreams");
            check(rows.error.empty() &&
                      std::ranges::count_if(rows.refs, [](const ref_entry& e)
                                            { return e.full.starts_with("refs/heads/"); }) == 3 &&
                      std::ranges::find(rows.refs, std::string("refs/heads/side"),
                                        &ref_entry::full) != rows.refs.end(),
                  "hasconfig, no git: Browse References' rows");
        }
    }

    // Without git: the same answers, nothing run.
    {
        const std::string path = rap::sys::env("PATH").value_or("");
        const std::string nowhere = root + "/parity-no-git";
        fs::create_directories(rap::sys::path_from_utf8(nowhere));
        set_env("PATH", nowhere);
        check(!recheck_git(), "no git: git isn't found with PATH stripped of it");
        check(labels_text(r->refs()) == labels, "no git: the log's labels");
        check(current_against_upstream(dir).behind == 2 && fetch_all_remotes(dir).size() == 1 &&
                  config_values(dir, "user.email") == emails,
              "no git: the branch hint, remotes and config");
        check(fast_forward_targets(dir).empty() &&
                  local_tips(dir, {"origin"}).at("origin").size() == 3,
              "no git: the sync check's reads");
        set_env("PATH", path);
        check(recheck_git(), "no git: found again with PATH back");
    }

    // How to install git, by distribution.
    auto help = [](std::string_view os_release)
    { return linux_git_install_help(os_release).command; };
    check(help("ID=ubuntu\nID_LIKE=debian\n") == "sudo apt install git" &&
              help("ID=linuxmint\nID_LIKE=\"ubuntu debian\"\n") == "sudo apt install git" &&
              help("ID=\"fedora\"\n") == "sudo dnf install git" &&
              help("ID=\"centos\"\nVERSION_ID=\"7\"\n") == "sudo yum install git" &&
              help("ID=\"rhel\"\nVERSION_ID=\"9.2\"\n") == "sudo dnf install git" &&
              help("ID=\"rocky\"\nID_LIKE=\"rhel centos fedora\"\nVERSION_ID=\"9.3\"\n") ==
                  "sudo dnf install git" &&
              help("ID=arch\n") == "sudo pacman -S git" &&
              help("ID=endeavouros\nID_LIKE=arch\n") == "sudo pacman -S git" &&
              help("ID=manjaro\nID_LIKE=arch\n") == "sudo pacman -S git" &&
              help("ID=\"opensuse-tumbleweed\"\nID_LIKE=\"opensuse suse\"\n") ==
                  "sudo zypper install git" &&
              help("ID=alpine\n") == "sudo apk add git" &&
              help("ID=void\n") == "sudo xbps-install git" &&
              help("ID=gentoo\n") == "sudo emerge dev-vcs/git",
          "git install help: the command for each distribution");
    check(help("ID=nixos\n").empty() &&
              linux_git_install_help("ID=nixos\n").text.find("configuration.nix") !=
                  std::string::npos &&
              help("ID=weird\n").empty() && !linux_git_install_help("").text.empty(),
          "git install help: NixOS's note, and a generic line for the rest");
}

// The dialogs' reads in process against git's: ref names and their checks,
// short names, version order, merge bases, stashes, tag messages, commit
// bodies, Browse References' list, a tree's files and the index.
void libgit2_dialog_parity_tests(const std::string& root)
{
    using namespace tortilla;
    namespace fs = std::filesystem;
    const std::string dir = root + "/parity-dialogs", wt = root + "/parity-dialogs-wt";
    const std::string g = "git -C '" + dir + "' ";
    sh("git init -q -b main '" + dir + "' && " + g + "config user.name Tester && " + g +
       "config user.email t@example.com && " + g + "config core.autocrlf false");
    sh("mkdir -p '" + dir + "/src/deep' && printf 'a\\n' > '" + dir +
       "/src/deep/a.txt' && printf 'b\\n' > '" + dir + "/b.txt' && " + g + "add -A && " + g +
       "commit -qm 'First line\nof the subject\n\n\nBody one\n\nBody two'");
    sh(g + "commit -q --allow-empty -m second && " + g +
       "tag -a -m 'Release notes\n\nMore' v1.9 HEAD~1 && " + g + "tag v1.10 HEAD && " + g +
       "tag v1.2 HEAD && " + g + "branch -q v1.2 HEAD~1 && " + g + "branch -q 'ünï/cödé' HEAD && " +
       g + "branch -q side HEAD~1 && " + g + "checkout -q side && " + g +
       "commit -q --allow-empty -m on-side && " + g + "checkout -q main");
    sh(g + "config branch.side.description 'Side work\nsecond line'");
    auto r = repo::open(dir);
    check(r.has_value(), "dialog parity: the repository opens");
    if (!r) return;

    // Names: valid or not, as check-ref-format says.
    bool names_agree = true;
    for (const char* n :
         {"main", "feature/x", "a..b", "a.lock", "-dash", "HEAD",    "x/",  "/x",
          "a b",  "a~b",       "a^b",  "a:b",    "a?b",   "a*b",     "a[b", "a\\b",
          "@",    "a@{b",      "ünï",  "a/.b",   "a//b",  ".hidden", "x.",  "ok-1.2_3"})
    {
        const bool git_branch = run_git(dir, {"check-ref-format", "--branch", n}).ok();
        const bool git_ref =
            run_git(dir, {"check-ref-format", std::string("refs/heads/") + n}).ok();
        if (valid_branch_name(n) != git_branch ||
            valid_ref_name(std::string("refs/heads/") + n) != git_ref)
        {
            names_agree = false;
            std::printf("  name %s: libgit2 %d/%d git %d/%d\n", n, valid_branch_name(n),
                        valid_ref_name(std::string("refs/heads/") + n), git_branch, git_ref);
        }
    }
    check(names_agree, "dialog parity: branch and ref names, as check-ref-format");
    for (const char* full :
         {"refs/heads/main", "refs/heads/nope", "refs/tags/v1.9", "main", "HEAD"})
        check(ref_exists(dir, full) ==
                  run_git(dir, {"show-ref", "--verify", "--quiet", full}, git_output::stdout_only)
                      .ok(),
              (std::string("dialog parity: show-ref --verify ") + full).c_str());

    // Short names (a branch and a tag both v1.2), full names, version order.
    std::string ours, theirs = git_out(dir, {"for-each-ref", "--format=%(refname:short)"});
    // (Held: a range-for over *temporary() dangles before C++23 on GCC 14.)
    const auto all_refs = r->refs_under({});
    for (const repo::listed_ref& l : all_refs.value_or(std::vector<repo::listed_ref>{}))
        ours += (ours.empty() ? "" : "\n") + r->short_ref_name(l.full_name);
    check(ours == theirs, "dialog parity: short names, as %(refname:short)");
    if (ours != theirs) std::printf("libgit2:\n%s\ngit:\n%s\n", ours.c_str(), theirs.c_str());
    for (const char* n : {"main", "HEAD", "v1.9", "side", "ünï/cödé"})
        check(r->full_ref_name(n) == git_out(dir, {"rev-parse", "--symbolic-full-name", n}),
              (std::string("dialog parity: rev-parse --symbolic-full-name ") + n).c_str());
    check(r->full_ref_name(r->head_id()->hex()).empty(), "dialog parity: a hash is no ref");
    {
        std::vector<std::string> tags;
        for (const repo::listed_ref& l :
             r->refs_under({"refs/tags/"}).value_or(std::vector<repo::listed_ref>{}))
            tags.push_back(l.full_name);
        std::ranges::stable_sort(tags, version_less);
        std::string sorted;
        for (const std::string& t : tags) sorted += (sorted.empty() ? "" : "\n") + t;
        check(sorted == git_out(dir, {"for-each-ref", "--sort=version:refname",
                                      "--format=%(refname)", "refs/tags"}),
              "dialog parity: tags in version order");
        check(version_less("v1.9", "v1.10") && version_less("1.01", "1.1") &&
                  version_less("a", "b") && !version_less("v2", "v2") && version_less("x9", "x10"),
              "version order: numbers by value, fractions first");
    }

    // Ancestry, commit text, tags, stashes.
    const oid head = *r->head_id(), side = *r->resolve("side");
    check(r->merge_base(head, side)->hex() == git_out(dir, {"merge-base", "main", "side"}),
          "dialog parity: merge-base");
    check(r->short_id(head) == git_out(dir, {"log", "-1", "--format=%h"}), "dialog parity: %h");
    const oid first = *r->resolve("HEAD~1");
    check(trimmed(commit_body(r->lookup(first)->message)) ==
                  git_out(dir, {"log", "-1", "--format=%b", "HEAD~1"}) &&
              r->lookup(first)->summary == git_out(dir, {"log", "-1", "--format=%s", "HEAD~1"}),
          "dialog parity: a commit's subject and body, as %s and %b");
    check(r->tag_message("v1.9") &&
              trimmed(*r->tag_message("v1.9")) ==
                  git_out(dir, {"tag", "-l", "--format=%(contents)", "v1.9"}) &&
              !r->tag_message("v1.10"),
          "dialog parity: an annotated tag's message, none for a lightweight one");
    check(trimmed(r->branches_containing(first)) ==
              git_out(dir, {"branch", "-a", "--contains", first.hex()}),
          "dialog parity: branches containing a commit, as git branch -a --contains");
    sh("printf 'changed\\n' > '" + dir + "/b.txt' && " + g +
       "stash push -q -m 'first stash' && printf 'again\\n' > '" + dir + "/b.txt' && " + g +
       "stash push -q");
    {
        std::string listed;
        for (const repo::stash_entry& s : r->stashes())
            listed += (listed.empty() ? "" : "\n") + s.selector + '\t' + s.id.hex() + '\t' +
                      s.subject + '\t' + (s.base ? s.base->hex() : "");
        // %P's first parent: the commit it was made on.
        std::string expected;
        for (const std::string& line :
             lines_of(git_out(dir, {"stash", "list", "--format=%gd%x09%H%x09%gs%x09%P"})))
            expected += (expected.empty() ? "" : "\n") + line.substr(0, line.rfind('\t') + 41);
        check(listed == expected && r->stashes().size() == 2, "dialog parity: the stash list");
    }

    // Browse References: every field, and the merged filters.
    auto entries = [](const ref_list_result& l)
    {
        std::string out;
        for (const ref_entry& e : l.refs)
            out += e.full + '|' + e.hash + '|' + e.type + '|' + e.upstream + '|' + e.subject + '|' +
                   e.author + '|' + std::to_string(e.author_date) + '|' + e.committer + '|' +
                   std::to_string(e.commit_date) + '|' + e.description + '\n';
        return out;
    };
    const std::string listed = entries(list_refs(dir));
    std::string expected;
    for (std::string line : lines_of(git_out(
             dir,
             {"for-each-ref",
              "--format=%(refname)|%(objectname)|%(objecttype)||%(subject)|"
              "%(if)%(authorname)%(then)%(authorname)|%(authordate:unix)|%(committername)|%("
              "committerdate:unix)"
              "%(else)%(taggername)|%(taggerdate:unix)|%(taggername)|%(taggerdate:unix)%(end)|"})))
    {
        if (line.starts_with("refs/heads/side|")) line += "Side work second line";
        expected += line + '\n';
    }
    check(listed == expected, "dialog parity: Browse References' refs, as for-each-ref");
    if (listed != expected) std::printf("libgit2:\n%sgit:\n%s", listed.c_str(), expected.c_str());
    auto names = [](const ref_list_result& l)
    {
        std::string out;
        for (const ref_entry& e : l.refs) out += e.full + '\n';
        return out;
    };
    check(
        names(list_refs(dir, merged_filter::merged)) ==
                git_out(dir, {"for-each-ref", "--merged", "HEAD", "--format=%(refname)"}) + '\n' &&
            names(list_refs(dir, merged_filter::unmerged)) ==
                git_out(dir, {"for-each-ref", "--no-merged", "HEAD", "--format=%(refname)"}) + '\n',
        "dialog parity: merged and unmerged refs, as --merged/--no-merged HEAD");

    // A tree's files, the index, a worktree's exclude file.
    {
        std::string files;
        for (const std::string& f : tree_files(*r, first).value_or(std::vector<std::string>{}))
            files += (files.empty() ? "" : "\n") + f;
        check(files == git_out(dir, {"ls-tree", "-r", "--name-only", "--full-tree", first.hex()}),
              "dialog parity: a tree's files, as ls-tree -r");
        check(any_tracked(dir, {"src"}) == true && any_tracked(dir, {"src/deep/a.txt"}) == true &&
                  any_tracked(dir, {"sr"}) == false &&
                  any_tracked(dir, {"nope", "b.txt"}) == true &&
                  git_out(dir, {"ls-files", "--", "sr"}).empty(),
              "dialog parity: tracked paths, as ls-files");
        sh(g + "worktree add -q '" + wt + "' side 2>/dev/null");
        auto w = repo::open(wt);
        check(w && fs::equivalent(fs::path(w->common_dir()) / "info",
                                  fs::path(git_out(wt, {"rev-parse", "--path-format=absolute",
                                                        "--git-path", "info/exclude"}))
                                      .parent_path()),
              "dialog parity: a worktree's info/exclude is the main one's");
    }

    // includeIf hasconfig: libgit2 skips it, so git is asked.
    const std::string extra = root + "/parity-hasconfig.cfg";
    sh("printf '[user]\\n\\temail = hasconfig@example.com\\n' > '" + extra + "' && " + g +
       "remote add origin https://example.com/x.git && " + g +
       "config 'includeIf.hasconfig:remote.*.url:https://example.com/**.path' '" + extra + "'");
    std::string all;
    for (const std::string& e : config_values(dir, "user.email"))
        all += (all.empty() ? "" : "\n") + e;
    check(all == git_out(dir, {"config", "--get-all", "user.email"}) &&
              all.find("hasconfig@") != std::string::npos,
          "dialog parity: an includeIf hasconfig config, through git");
}

// The settings file as a separate reader sees it.
std::map<std::string, std::string> settings_on_disk(const std::filesystem::path& file)
{
    std::map<std::string, std::string> out;
    std::ifstream in(file, std::ios::binary);
    tortilla::settings_key_reader format;
    for (std::string line; std::getline(in, line);)
    {
        if (format.read_header(line)) continue;
        while (!line.empty() && line.back() == '\r') line.pop_back();
        if (size_t eq = line.find('='); eq != std::string::npos)
            out[format.key(std::string_view(line).substr(0, eq))] = format.value(line.substr(eq + 1));
    }
    return out;
}

void write_text(const std::filesystem::path& file, const std::string& text)
{
    if (std::FILE* f = rap::sys::fopen(file, "wb"))
    {
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
    }
}

// `tortilla-tests --settings-child <file> <tag> <count>`: another Tortilla
// process saving to the same settings file. Says it's ready, waits for the
// go, then saves `count` keys of its own and adds `count` entries to a
// shared history, one save each.
int settings_child(char** argv)
{
    namespace fs = std::filesystem;
    const fs::path file = rap::sys::path_from_utf8(argv[2]);
    const std::string tag = argv[3];
    const int count = std::atoi(argv[4]);
    auto& st = tortilla::settings::get();


    st.use_file(file);
    fs::path ready = file;
    ready += rap::sys::path_from_utf8(".ready-" + tag);
    write_text(ready, "");
    fs::path go = file;
    go += rap::sys::path_from_utf8(".go");
    for (int i = 0; !fs::exists(go); ++i)
    {
        if (i == 3000) return 3;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    for (int i = 0; i < count; ++i)
    {
        st.set(tag + ".key" + std::to_string(i), std::to_string(i));
        st.add_to_history("shared.history", tag + "-" + std::to_string(i), 1000);
        const auto report = st.take_save_report();
        if (report.failed())
        {
            std::fprintf(stderr, "settings child save failed: %s\n", report.message.c_str());
            return 4;
        }
    }
    return 0;
}

void settings_key_cases(const std::string& scratch)
{
    namespace fs = std::filesystem;
    using tortilla::encode_settings_key;
    const std::string marker(tortilla::k_settings_format_marker);
    const std::string header = marker + "\n";
    const auto dir = rap::sys::path_from_utf8(scratch) / "settings-keys";
    fs::create_directories(dir);
    const auto file = dir / "prefs";
    const std::string legacy = "legacy.key=raw%3D=value\nlegacy%3Dkey=literal\n"
                               "log.refHistory./repo%20name=percent\nlog.refHistory./repo name=space\n";
    write_text(file, legacy);
    auto& st = tortilla::settings::get();
    st.use_file(file);
    check(st.value("legacy.key") == "raw%3D=value" && st.value("legacy%3Dkey") == "literal" &&
              !st.contains("legacy=key") && st.value("log.refHistory./repo%20name") == "percent" &&
              st.value("log.refHistory./repo name") == "space" && slurp(file) == legacy,
          "settings keys: unmarked percent and space repo names load literally and reads do not migrate");
    tortilla::settings_changes empty;
    check(st.apply(empty).committed() && slurp(file) == legacy,
          "settings keys: an empty transaction is not a format-migration save");
    st.set("legacy.key", "raw%3D=value");  // explicit same-value save still upgrades legacy format
    st.use_file(file);
    check(slurp(file).starts_with(header) && st.value("legacy%3Dkey") == "literal" &&
              st.value("log.refHistory./repo%20name") == "percent" &&
              st.value("log.refHistory./repo name") == "space",
          "settings keys: same-value save migrates literal legacy keys losslessly before reload");

    const std::vector<std::string> keys = {
        "log.refHistory./repo=a", "log.refHistory./repo=b", "literal%3D", "literal%253D",
        "equals=percent%", "line\nfeed", "carriage\rreturn", "both\r\n=%"};
    const std::string value = "\r\nvalue%3D=a%25\tplain\n\r";
    for (const auto& key : keys) st.set(key, value);  // each save rereads the previous one
    st.set("unrelated", "kept");
    st.use_file(file);
    const auto disk = settings_on_disk(file);
    const std::string raw = slurp(file);
    bool exact = st.value("legacy.key") == "raw%3D=value" && disk.contains("legacy.key") &&
                 disk.at("legacy.key") == "raw%3D=value";
    for (const auto& key : keys)
        exact = exact && st.value(key) == value && disk.contains(key) && disk.at(key) == value &&
                raw.find(encode_settings_key(key) + "=" + tortilla::encode_settings_value(value) + "\n") != std::string::npos;
    check(exact && !st.contains("log.refHistory./repo") &&
              st.value("log.refHistory./repo=a") == value &&
              st.value("log.refHistory./repo=b") == value,
          "settings keys: consecutive disjoint repo= writes and percent/newline keys survive reread exactly, multiline values preserved");
    check(raw.find("repo%3Da=") != std::string::npos && raw.find("repo%3Db=") != std::string::npos &&
              raw.find("literal%253D=") != std::string::npos &&
              raw.starts_with(header) && raw.find(marker, marker.size()) == std::string::npos &&
              std::count(raw.begin(), raw.end(), '\n') == int(keys.size() + 7) &&
              st.value("log.refHistory./repo%20name") == "percent" &&
              st.value("log.refHistory./repo name") == "space",
          "settings keys: repeated saves emit one first marker and preserve literal legacy percent keys");
    tortilla::settings_key_reader marked;
    marked.read_header(marker);
    for (const auto& [encoded, decoded] : std::vector<std::pair<std::string, std::string>>{
             {"%253D", "%3D"}, {"%25253D", "%253D"}, {"%3d%0a%0D%25", "=\n\r%"},
             {"bad%", "bad%"}, {"bad%2", "bad%2"}, {"bad%Q1", "bad%Q1"},
             {"legacy", "legacy"}, {"legacy%41", "legacyA"}})
        check(marked.key(encoded) == decoded,
              "settings keys: marked files decode once, accept hex case, leave malformed escapes literal");
    check(marked.value("%253D=%0D%0A") == "%3D=\r\n" &&
              tortilla::encode_settings_value("%=\r\n") == "%25=%0D%0A",
          "settings values: decode once, preserve equals, encode record delimiters");
    tortilla::settings_key_reader unmarked;
    unmarked.read_header("# ordinary legacy comment");
    unmarked.read_header(marker);  // a later marker cannot change the version
    check(encode_settings_key("shell.top") == "shell.top" &&
              marked.key("shell%2Etop") == "shell.top" && unmarked.key("shell%2Etop") == "shell%2Etop" &&
              unmarked.value("%3D=%0A") == "%3D=%0A",
          "settings keys: shared file-manager reader decodes only marked keys and ordinary menu keys stay unchanged");

    for (const auto& [prefix, encoded] : std::vector<std::pair<std::string, bool>>{
             {header, true}, {marker + "\r\n", true}, {header + header, true},
             {"\n" + header, false}, {"# comment\n" + header, false},
             {"plain=old\n" + header, false}, {marker + " \n", false},
             {" " + header, false}, {std::string("\xEF\xBB\xBF") + header, false},
             {marker + "\r\r\n", false}, {"#tortilla-settings 3\n", false}})
    {
        const std::string original = prefix + "key%20name=raw%3D=value\r\n";
        write_text(file, original);
        st.use_file(file);
        const std::string key = encoded ? "key name" : "key%20name";
        const std::string expected_value = encoded ? "raw==value" : "raw%3D=value";
        check(st.value(key) == expected_value &&
                  !st.contains(encoded ? "key%20name" : "key name") && slurp(file) == original,
              "settings keys: only exact first-line marker selects decoding, with one CRLF terminator");
        st.set("unrelated", "keep");
        st.set("unrelated", "again");
        st.use_file(file);
        const auto saved = slurp(file);
        check(saved.starts_with(header) && saved.find(marker, marker.size()) == std::string::npos &&
                  st.value(key) == expected_value,
              "settings keys: marked and legacy header variants save with one canonical marker and no key loss");
    }
    write_text(file, marker);  // exact first line is valid at EOF without LF
    st.use_file(file);
    tortilla::settings_key_reader eof;
    check(eof.read_header(marker) && !st.contains("key name") && slurp(file) == marker,
          "settings keys: marker-only EOF is a valid read without rewriting");
    write_text(file, "");
    st.use_file(file);
    check(st.apply(empty).committed() && slurp(file).empty(), "settings keys: reading/empty transaction keeps an empty legacy file");
    tortilla::settings_changes remove_absent;
    remove_absent.remove("absent");
    check(st.apply(remove_absent).committed() && slurp(file) == header + tortilla::settings_generation_line(1),
          "settings keys: explicit unchanged empty-document save writes one format marker");
}

#ifdef _WIN32
struct security_snapshot
{
    std::vector<unsigned char> acl, owner;
    bool protected_acl = false;
};

void settings_windows_security_cases(const std::filesystem::path& root)
{
    namespace fs = std::filesystem;
    auto& st = tortilla::settings::get();
    const auto file = root / "security-prefs";
    st.use_file(file);
    tortilla::settings_changes changes;
    changes.set("secure", "first");
    wchar_t volume[MAX_PATH];
    DWORD flags = 0;
    const bool volume_known = GetVolumePathNameW(root.c_str(), volume, MAX_PATH) &&
        GetVolumeInformationW(volume, nullptr, 0, nullptr, nullptr, &flags, nullptr, 0);
    check(volume_known, "settings security: filesystem capabilities queried");
    if (!volume_known) return;
    if (!(flags & FILE_PERSISTENT_ACLS))
    {
        const auto refused = st.apply(changes);
        check(refused.failed() && !fs::exists(file),
              "settings security: filesystem without ACLs cannot create secret settings");
        std::printf("settings security: exact ACL assertions skipped (filesystem has no persistent ACLs)\n");
        return;
    }
    check(bool(st.apply(changes).committed()), "settings security: initial owner-only file saved");
    auto security = [&](HANDLE handle) -> std::optional<security_snapshot>
    {
        PACL acl = nullptr;
        PSID owner = nullptr;
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        const DWORD e = GetSecurityInfo(handle, SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION | OWNER_SECURITY_INFORMATION,
            &owner, nullptr, &acl, nullptr, &descriptor);
        if (e != ERROR_SUCCESS) return {};
        security_snapshot out;
        if (acl && owner)
        {
            const auto* data = reinterpret_cast<unsigned char*>(acl);
            out.acl.assign(data, data + acl->AclSize);
            data = reinterpret_cast<unsigned char*>(owner);
            out.owner.assign(data, data + GetLengthSid(owner));
            SECURITY_DESCRIPTOR_CONTROL control{};
            DWORD revision = 0;
            GetSecurityDescriptorControl(descriptor, &control, &revision);
            out.protected_acl = (control & SE_DACL_PROTECTED) != 0;
        }
        LocalFree(descriptor);
        return out.acl.empty() || out.owner.empty() ? std::nullopt : std::optional<security_snapshot>(std::move(out));
    };
    auto file_security = [&]() -> std::optional<security_snapshot>
    {
        HANDLE h = CreateFileW(file.c_str(), READ_CONTROL,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return {};
        auto out = security(h);
        CloseHandle(h);
        return out;
    };
    auto initial = file_security();
    bool owner_only = false;
    if (initial)
    {
        auto* acl = reinterpret_cast<PACL>(initial->acl.data());
        void* raw = nullptr;
        if (acl->AceCount == 1 && GetAce(acl, 0, &raw))
        {
            auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(raw);
            owner_only = ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
                EqualSid(&ace->SidStart, initial->owner.data()) &&
                (ace->Mask & FILE_ALL_ACCESS) == FILE_ALL_ACCESS;
        }
    }
    check(initial && initial->protected_acl && owner_only,
          "settings security: first save grants only its owner full access in a protected DACL");
    if (!initial) return;
    // Explicit restrictive DACL distinct from inherited parent permissions.
    auto* user = initial->owner.data();
    std::vector<unsigned char> restrictive(sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + GetLengthSid(user));
    auto* acl = reinterpret_cast<PACL>(restrictive.data());
    bool configured = InitializeAcl(acl, DWORD(restrictive.size()), ACL_REVISION) &&
                      AddAccessAllowedAceEx(acl, ACL_REVISION, 0, FILE_ALL_ACCESS, user);
    DWORD configured_error = configured ? ERROR_SUCCESS : GetLastError();
    HANDLE writable = CreateFileW(file.c_str(), WRITE_DAC,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (writable != INVALID_HANDLE_VALUE)
    {
        const DWORD result = SetSecurityInfo(writable, SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
            nullptr, nullptr, acl, nullptr);
        if (result != ERROR_SUCCESS) configured_error = result;
        configured = configured && result == ERROR_SUCCESS;
        CloseHandle(writable);
    }
    else { configured_error = GetLastError(); configured = false; }
    if (!configured && (configured_error == ERROR_ACCESS_DENIED ||
                        configured_error == ERROR_PRIVILEGE_NOT_HELD))
        std::printf("settings security: manual ACL mutation unavailable (%lu); testing verified explicit owner-only source ACL\n",
                    configured_error);
    else
    {
        check(configured, "settings security: explicit restrictive source ACL configured");
        if (!configured) return;
    }
    const auto before = file_security();
    int observed = 0;
    bool temp_private = true;
    tortilla::settings_temp_created_for_tests([&](std::intptr_t raw) {
        ++observed;
        const auto temp = security(reinterpret_cast<HANDLE>(raw));
        temp_private = temp_private && before && temp && temp->protected_acl &&
                       temp->acl == before->acl && temp->owner == before->owner;
    });
    const auto stream = fs::path(file.native() + L":notes");
    if (flags & FILE_NAMED_STREAMS) write_text(stream, "retained ADS");
    const bool hidden = SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_HIDDEN) != 0;
    changes.set("secure", "updated");
    const auto saved = st.apply(changes);
    tortilla::settings_temp_created_for_tests({});
    const auto after = file_security();
    check(saved.committed() && hidden && observed == 1 && temp_private && before && after &&
              after->acl == before->acl && after->owner == before->owner &&
              (GetFileAttributesW(file.c_str()) & FILE_ATTRIBUTE_HIDDEN),
          "settings security: temp is restrictive at creation, replacement preserves DACL/owner/hidden");
    if (flags & FILE_NAMED_STREAMS)
        check(slurp(stream) == "retained ADS", "settings security: replacement preserves original named stream");
    observed = 0;
    tortilla::settings_temp_created_for_tests([&](std::intptr_t) { ++observed; });
    const auto old_bytes = slurp(file);
    const bool readonly = SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_READONLY) != 0;
    changes.set("secure", "must fail");
    const auto refused = st.apply(changes);
    tortilla::settings_temp_created_for_tests({});
    check(readonly && refused.failed() && !refused.message.empty() && observed == 0 && slurp(file) == old_bytes &&
              (GetFileAttributesW(file.c_str()) & FILE_ATTRIBUTE_READONLY),
          "settings security: read-only fails before temp creation without clearing attributes");
    SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_HIDDEN);
    if (flags & FILE_SUPPORTS_HARD_LINKS)
    {
        const auto alias = root / "security-alias";
        std::error_code ec;
        fs::create_hard_link(file, alias, ec);
        check(!ec, "settings security: hardlink fixture created");
        changes.set("secure", "new object");
        check(st.apply(changes).committed() && slurp(alias) == old_bytes && slurp(file) != slurp(alias),
              "settings security: atomic replacement leaves other hardlink aliases on old object");
    }
    const auto other = root / "different-file";
    write_text(other, "different=object\n");
    const auto untouched = slurp(file);
    const auto other_bytes = slurp(other);
    observed = 0;
    tortilla::settings_temp_created_for_tests([&](std::intptr_t) { ++observed; });
    st.set_lock_wait(std::chrono::milliseconds(50));
    tortilla::settings_final_path_for_tests(other);
    const auto mismatch = st.apply(changes);
    tortilla::settings_final_path_for_tests();
    st.set_lock_wait(std::chrono::milliseconds(5000));
    tortilla::settings_temp_created_for_tests({});
    check(mismatch.failed() && !mismatch.message.empty() && observed == 0 &&
              slurp(file) == untouched && slurp(other) == other_bytes,
          "settings identity: mismatching candidate refuses save before any temp writes");
    tortilla::settings_final_path_for_tests({}, true);
    changes.set("opened-fallback", "identity checked");
    const auto fallback = st.apply(changes);
    tortilla::settings_final_path_for_tests();
    check(fallback.committed() && st.value("opened-fallback") == "identity checked",
          "settings identity: opened-name fallback succeeds only after reopening same volume/file ID");
    for (bool existed : {false, true})
    {
        const auto mode_file = root / (existed ? "mode-existing" : "mode-first-save");
        if (existed) write_text(mode_file, "previous=read\n");
        st.use_file(mode_file);
        tortilla::settings_temp_created_for_tests([&](std::intptr_t) {
            if (existed) fs::remove(mode_file);
            else write_text(mode_file, "external=unread\n");
        });
        const auto refused_mode_change = st.apply(changes);
        tortilla::settings_temp_created_for_tests({});
        check(refused_mode_change.failed() && (existed ? !fs::exists(mode_file) :
                  slurp(mode_file) == "external=unread\n"),
              "settings replacement: frozen mode never recreates removed file or overwrites newly appeared file");
    }
    st.use_file(file);
    changes.set("permission-probe", "must not publish");
    const auto before_unprotected = slurp(file);
    observed = 0;
    tortilla::settings_temp_created_for_tests([&](std::intptr_t) { ++observed; });
    tortilla::settings_fail_next(tortilla::settings_test_failure::unprotected_temp);
    const auto unprotected = st.apply(changes);
    tortilla::settings_temp_created_for_tests({});
    check(unprotected.failed() && unprotected.message.find("permissions") != std::string::npos && observed == 0 &&
              slurp(file) == before_unprotected,
          "settings security: unverifiable temp protection fails before writing secret bytes");
    changes.set("encrypted-probe", "must not publish");
    const auto before_encrypted = slurp(file);
    observed = 0;
    tortilla::settings_temp_created_for_tests([&](std::intptr_t) { ++observed; });
    tortilla::settings_fail_next(tortilla::settings_test_failure::encrypted_target);
    const auto encrypted = st.apply(changes);
    tortilla::settings_temp_created_for_tests({});
    check(encrypted.failed() && encrypted.message.find("encrypted") != std::string::npos && observed == 0 &&
              slurp(file) == before_encrypted,
          "settings security: encrypted attribute policy fails before any plaintext temp is created");
    // Another completed writer replaces the actual object after our resolution
    // but before lock acquisition; retry must reread its unrelated values.
    for (bool existed : {false, true})
    {
        const auto race = root / (existed ? "identity-race-existing" : "identity-race-first");
        if (existed) write_text(race, "unrelated=old\n");
        st.use_file(race);
        int attempts = 0;
        bool changed = false;
        tortilla::settings_before_lock_for_tests([&] {
            ++attempts;
            const auto next = fs::path(race.native() + L".other-writer");
            write_text(next, "unrelated=other-writer\n");
            changed = MoveFileExW(next.c_str(), race.c_str(),
                                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
            tortilla::settings_before_lock_for_tests([&] { ++attempts; });
        });
        tortilla::settings_changes mine;
        mine.set("mine", "serialized");
        const auto raced = st.apply(mine);
        tortilla::settings_before_lock_for_tests({});
        st.use_file(race);
        check(raced.committed() && changed && attempts == 2 && st.value("unrelated") == "other-writer" &&
                  st.value("mine") == "serialized",
              "settings identity: pre-lock native replacement retries once and merges unrelated writer keys");
    }
    {
        const auto race = root / "identity-race-deadline";
        write_text(race, "unrelated=keep\n");
        st.use_file(race);
        int attempts = 0;
        std::function<void()> churn;
        churn = [&] {
            ++attempts;
            const auto next = fs::path(race.native() + L".other-writer");
            write_text(next, "unrelated=keep\n");
            MoveFileExW(next.c_str(), race.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            if (attempts < 10) tortilla::settings_before_lock_for_tests(churn);
        };
        tortilla::settings_before_lock_for_tests(churn);
        st.set_lock_wait(std::chrono::milliseconds(100));
        const auto started = std::chrono::steady_clock::now();
        const auto raced = st.save_on_close(changes);
        const auto elapsed = std::chrono::steady_clock::now() - started;
        tortilla::settings_before_lock_for_tests({});
        st.set_lock_wait(std::chrono::milliseconds(5000));
        (void)st.take_save_report();
        check(raced.failed() && attempts < 10 && elapsed < std::chrono::milliseconds(400) &&
                  slurp(race) == "unrelated=keep\n",
              "settings identity: repeated replacement shares one close deadline rather than resetting it");
    }
    st.use_file(file);
    st.set("unrelated-recovery", "keep across rollback");
    const auto canonical = tortilla::settings_lock_file(file).native();
    const fs::path target(canonical.substr(0, canonical.size() - 5));
    const auto backup_names = tortilla::settings_backup_files(target);
    write_text(backup_names.front(), "preexisting recovery sentinel\n");
    int recovery_case = 0;
    for (auto failure : {tortilla::settings_test_failure::partial_replace_retained,
                         tortilla::settings_test_failure::partial_replace_2,
                         tortilla::settings_test_failure::partial_replace})
    {
        const auto old = slurp(file);
        tortilla::settings_changes attempted;
        attempted.set("recovery-attempt", "must not commit");
        tortilla::settings_fail_next(failure);
        const auto partial = st.apply(attempted);
        bool retained = false;
        for (const auto& name : tortilla::settings_temp_files(target))
            if (fs::exists(name))
            {
                retained = slurp(name).find("recovery-attempt=must not commit\n") != std::string::npos &&
                           partial.message.find(rap::sys::path_to_utf8(name)) != std::string::npos;
                fs::remove(name);
            }
        check(partial.failed() && retained && fs::exists(file) && slurp(file) == old &&
                  st.value("recovery-attempt").empty() &&
                  st.value("unrelated-recovery") == "keep across rollback",
              "settings recovery: documented1176/1177 or defensive1176 namespace transition keeps/restores last-good target");
        tortilla::settings_changes next;
        next.set("after-recovery", std::to_string(++recovery_case));
        check(st.apply(next).committed() && st.value("unrelated-recovery") == "keep across rollback" &&
                  st.value("recovery-attempt").empty() &&
                  slurp(backup_names.front()) == "preexisting recovery sentinel\n",
              "settings recovery: subsequent save keeps unrelated keys and never overwrites a preexisting backup");
    }
    tortilla::settings_changes backup_retry;
    backup_retry.set("backup-retry", "reserved again");
    tortilla::settings_fail_next(tortilla::settings_test_failure::backup_retry);
    check(st.apply(backup_retry).committed() && st.value("backup-retry") == "reserved again" &&
              slurp(backup_names.front()) == "preexisting recovery sentinel\n",
          "settings recovery: sharing retry recreates a lost protected reservation without overwriting foreign backups");
    st.add_to_history("native-retry-history", "earlier", 1000);
    tortilla::settings_changes history_retry;
    history_retry.add_to_history("native-retry-history", "after-1175", 1000);
    tortilla::settings_fail_next(tortilla::settings_test_failure::remove_replaced_retry);
    const auto history_saved=st.apply(history_retry);
    st.use_file(file);
    check(history_saved.committed()&&st.history("native-retry-history")==
              std::vector<std::string>{"after-1175","earlier"}&&
              st.value("unrelated-recovery")=="keep across rollback"&&
              slurp(backup_names.front())=="preexisting recovery sentinel\n",
          "settings recovery: native1175 retries with a new owned reservation and commits every history entry");
    tortilla::settings_changes published;
    published.set("published-before-cleanup-error", "yes");
    tortilla::settings_fail_next(tortilla::settings_test_failure::backup_cleanup);
    const auto cleanup = st.apply(published);
    check(cleanup.committed() && cleanup.has_cleanup_warning() && cleanup.message.find("Settings saved") != std::string::npos &&
              st.value("published-before-cleanup-error") == "yes" &&
              slurp(file).find("published-before-cleanup-error=yes\n") != std::string::npos,
          "settings recovery: successful publish plus cleanup error reports truth and caches committed bytes");
    for (const auto& name : backup_names) if (fs::exists(name)) fs::remove(name);

}
#endif

void settings_generation_cases(const std::string& scratch)
{
    namespace fs=std::filesystem;
    auto file=rap::sys::path_from_utf8(scratch)/"settings-generation";
    write_text(file,"legacy=value\n");
    auto& st=tortilla::settings::get();st.use_file(file);
    tortilla::settings_changes change;change.set("legacy","value");
    check(st.apply(change).committed()&&tortilla::settings_document_generation(slurp(file))==1,
          "settings generation: legacy same-value format migration publishes generation one");
    const auto first=slurp(file);
    check(st.apply(change).committed()&&slurp(file)==first,
          "settings generation: no-op does not increment or rewrite");
    change.set("next","published");
    check(st.apply(change).committed()&&tortilla::settings_document_generation(slurp(file))==2,
          "settings generation: actual publication increments metadata under lock");
    write_text(file,std::string(tortilla::k_settings_format_marker)+"\n"+
                    tortilla::settings_generation_line(UINT64_MAX)+"legacy=value\n");
    st.use_file(file);const auto overflow=st.apply(change);
    check(overflow.failed()&&tortilla::settings_document_generation(slurp(file))==UINT64_MAX,
          "settings generation: overflow refuses publication without changing old bytes");
#ifndef _WIN32
    const auto receipt=fs::path(file.string()+".recovery.424242.0123456789abcdef0123456789abcdef.receipt");
    write_text(receipt,"#tortilla-settings-recovery 1\n");
    const auto before=slurp(file);const auto pending=st.apply(change);
    check(pending.failed()&&pending.message.find("recovery pending")!=std::string::npos&&slurp(file)==before,
          "settings recovery: POSIX refuses unverifiable native pending receipts instead of publishing a delta");
    fs::remove(receipt);
#endif
}

#ifdef _WIN32
void settings_pending_recovery_cases(const std::filesystem::path& root)
{
    namespace fs=std::filesystem;
    auto& st=tortilla::settings::get();
    fs::create_directories(root/"recovery");
    auto initialize=[&](const fs::path& file) {
        st.use_file(file);tortilla::settings_changes values;
        values.set("unrelated.one","preserve all");values.set("unrelated.two","line\npercent%3D");
        values.set("shell.noMenu","blocked\tother");
        check(st.apply(values).committed(),"settings recovery: complete original document initialized");
        st.set("second-generation","known");
    };
    auto fail_rollback=[&] {
        tortilla::settings_changes attempted;attempted.set("uncommitted","must not appear");
        tortilla::settings_recovery_fail_restore_for_tests(true);
        tortilla::settings_fail_next(tortilla::settings_test_failure::partial_replace_2);
        return st.apply(attempted);
    };
    // Both receipt publication stages remain outside the discoverable namespace.
    // Enumeration/open races restart the SAME discovery, for readers and writers.
    for (int mode=0;mode<6;++mode)
    {
        const auto raced=root/("receipt-interleave-"+std::to_string(mode));
        initialize(raced);const auto expected=slurp(raced);
        const auto temp=fs::path(raced.native()+L".candidate.tmp");
        const auto backup=fs::path(raced.native()+L".candidate.bak");
        write_text(temp,std::string(tortilla::k_settings_format_marker)+"\n"+
            tortilla::settings_generation_line(*tortilla::settings_document_generation(expected)+1)+"attempt=unpublished\n");
        write_text(backup,"");
        bool partial_hidden=false,complete_hidden=false;
        tortilla::settings_recovery_before_publish_for_tests([&](const fs::path& pending,const fs::path& published,bool complete) {
            const auto view=tortilla::inspect_settings_recovery(raced);
            const auto bytes=tortilla::read_settings_document(raced);
            const bool invisible=fs::exists(pending)&&!fs::exists(published)&&view.records.empty()&&bytes&&*bytes==expected;
            (complete?complete_hidden:partial_hidden)=invisible;
        });
        auto record=tortilla::begin_settings_recovery(raced,raced,backup,temp);
        check(record&&partial_hidden&&complete_hidden,
              "settings receipts: partial and flushed private temp stay invisible until atomic publication");
        if(!record)continue;
        HANDLE held=INVALID_HANDLE_VALUE;std::thread release;
        fs::path hidden;bool interleaved=false;
        if(mode)
            tortilla::settings_recovery_after_enumerate_for_tests([&](const fs::path& path) {
                interleaved=true;
                if(mode<=2||mode==5)
                {
                    held=CreateFileW(path.c_str(),GENERIC_READ,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
                    if(held!=INVALID_HANDLE_VALUE)release=std::thread([&] {
                        std::this_thread::sleep_for(std::chrono::milliseconds(mode==5?150:20));CloseHandle(held);
                    });
                }
                else {hidden=fs::path(path.native()+L".hidden");fs::rename(path,hidden);}
            });
        bool good=false;
        if(mode==2||mode==4||mode==5)
        {
            tortilla::settings_changes change;change.set("after-interleave","merged");
            if(mode==5)st.set_lock_wait(std::chrono::milliseconds(30));
            const auto started=std::chrono::steady_clock::now();
            const auto saved=mode==5?st.save_on_close(change):st.apply(change);
            const auto elapsed=std::chrono::steady_clock::now()-started;
            st.set_lock_wait(std::chrono::milliseconds(5000));
            good=mode==5?(saved.failed()&&elapsed<std::chrono::milliseconds(120)&&slurp(raced)==expected):
                (saved.committed()&&st.value("unrelated.one")=="preserve all"&&st.value("after-interleave")=="merged");
            if(mode==5)(void)st.take_save_report();
        }
        else
        {
            auto bytes=tortilla::read_settings_document(raced);
            good=bytes&&*bytes==expected;
        }
        if(release.joinable())release.join();
        check(good&&(!mode||interleaved)&&(!(mode==1||mode==2||mode==5)||held!=INVALID_HANDLE_VALUE),
              "settings receipts: reader/writer retries sharing or vanished discovery without empty or lost values");
        tortilla::settings_recovery_after_enumerate_for_tests({});
        if(!hidden.empty())fs::remove(hidden);
        tortilla::finish_settings_recovery(*record);
        fs::remove(temp);fs::remove(backup);
    }
    // DeleteFile can leave an enumerated receipt pending deletion (5/303),
    // or unlink its name immediately (2). Both must return the whole target.
    for (int mode=0;mode<5;++mode)
    {
        const auto raced=root/("receipt-delete-pending-"+std::to_string(mode));
        initialize(raced);const auto expected=slurp(raced);
        const auto temp=fs::path(raced.native()+L".candidate.tmp");
        const auto backup=fs::path(raced.native()+L".candidate.bak");
        write_text(temp,std::string(tortilla::k_settings_format_marker)+"\n"+
            tortilla::settings_generation_line(*tortilla::settings_document_generation(expected)+1)+"attempt=unpublished\n");
        write_text(backup,"");
        auto record=tortilla::begin_settings_recovery(raced,raced,backup,temp);
        check(bool(record),"settings receipts: delete-pending fixture publishes a verified receipt");
        if(!record)continue;
        HANDLE held=INVALID_HANDLE_VALUE;std::thread release;
        std::atomic<bool> release_held{false};
        bool interleaved=false,deleted=false,refused_open=false;
        unsigned opens=0,discoveries=0;
        DWORD delete_error=ERROR_SUCCESS,probe_error=ERROR_SUCCESS;
        PSECURITY_DESCRIPTOR original=nullptr;PACL original_acl=nullptr;
        DWORD changed_acl=ERROR_SUCCESS;
        const auto receipt=record->receipts.front();
        if(mode==0)
            tortilla::settings_recovery_receipt_open_error_for_tests([&](const fs::path&) -> uint32_t {
                // Do not release before the first real open has failed. A
                // second open proves discovery retried; disappearance from
                // enumeration instead lets the complete read release below.
                if(++opens>=2)release_held=true;
                return ERROR_SUCCESS;
            });
        if(mode==0)
            tortilla::settings_recovery_after_enumerate_for_tests([&](const fs::path& path) {
                interleaved=true;++discoveries;
                held=CreateFileW(path.c_str(),GENERIC_READ,
                    FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);
                if(held==INVALID_HANDLE_VALUE)return;
                deleted=bool(DeleteFileW(path.c_str()));
                if(!deleted)delete_error=GetLastError();
                HANDLE probe=CreateFileW(path.c_str(),GENERIC_READ|READ_CONTROL,
                    FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);
                if(probe==INVALID_HANDLE_VALUE)
                {
                    probe_error=GetLastError();
                    refused_open=probe_error==ERROR_ACCESS_DENIED||probe_error==ERROR_DELETE_PENDING||
                                 probe_error==ERROR_FILE_NOT_FOUND;
                }
                else CloseHandle(probe);
                release=std::thread([&] {
                    while(!release_held)std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    CloseHandle(held);
                });
            });
        std::function<void(const fs::path&)> count_discovery;
        if(mode==1||mode==2||mode==4)
        {
            // Keep the receipt discoverable for a deterministic deadline test,
            // and cover both new codes even if real DeleteFile unlinks at once.
            count_discovery=[&](const fs::path&) {
                ++discoveries;
                tortilla::settings_recovery_after_enumerate_for_tests(count_discovery);
            };
            tortilla::settings_recovery_after_enumerate_for_tests(count_discovery);
            tortilla::settings_recovery_receipt_open_error_for_tests([&](const fs::path&) -> uint32_t {
                ++opens;
                return mode==1||opens==1?(mode==2?ERROR_DELETE_PENDING:ERROR_ACCESS_DENIED):ERROR_SUCCESS;
            });
        }
        else if(mode==3)
        {
            // An openable receipt with an invalid DACL is terminal, not a
            // transient open failure. Restore its DACL for normal cleanup.
            changed_acl=GetNamedSecurityInfoW(const_cast<wchar_t*>(receipt.c_str()),SE_FILE_OBJECT,
                DACL_SECURITY_INFORMATION,nullptr,nullptr,&original_acl,nullptr,&original);
            if(changed_acl==ERROR_SUCCESS)
                changed_acl=SetNamedSecurityInfoW(const_cast<wchar_t*>(receipt.c_str()),SE_FILE_OBJECT,
                    DACL_SECURITY_INFORMATION|PROTECTED_DACL_SECURITY_INFORMATION,nullptr,nullptr,nullptr,nullptr);
            tortilla::settings_recovery_receipt_open_error_for_tests([&](const fs::path&) -> uint32_t {
                ++opens;return ERROR_SUCCESS;
            });
        }
        const auto started=std::chrono::steady_clock::now();
        const auto wait=std::chrono::milliseconds(mode==1?30:1000);
        auto bytes=tortilla::read_settings_document(raced,started+wait);
        const auto elapsed=std::chrono::steady_clock::now()-started;
        release_held=true;
        tortilla::settings_recovery_receipt_open_error_for_tests({});
        tortilla::settings_recovery_after_enumerate_for_tests({});
        const bool held_valid=held!=INVALID_HANDLE_VALUE;
        if(release.joinable())release.join();
        else if(held!=INVALID_HANDLE_VALUE)CloseHandle(held);
        const auto elapsed_ms=std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
        bool good=false;
        if(mode==0)
        {
            good=interleaved&&held_valid&&deleted&&refused_open&&opens>=1&&bytes&&*bytes==expected;
            check(good,"settings receipts: real deletion after enumeration returns a whole document");
        }
        else if(mode==1)
        {
            good=opens>=2&&discoveries==opens&&!bytes&&
                 bytes.error().find("CreateFileW:")!=std::string::npos&&
                 elapsed>=wait&&elapsed<std::chrono::seconds(1)&&slurp(raced)==expected;
            check(good,"settings receipts: persistent open denial fails closed within the original short deadline");
        }
        else if(mode==2||mode==4)
        {
            good=opens>=2&&discoveries==opens&&bytes&&*bytes==expected;
            check(good,mode==2?"settings receipts: explicit ERROR_DELETE_PENDING retries complete inspection":
                              "settings receipts: explicit ERROR_ACCESS_DENIED retries complete inspection");
        }
        else
        {
            good=changed_acl==ERROR_SUCCESS&&opens==1&&!bytes&&
                 bytes.error().find("receipt owner/ACL is not private")!=std::string::npos;
            check(good,"settings receipts: invalid private ACL is refused without retry or empty fallback");
            if(original)
            {
                check(SetNamedSecurityInfoW(const_cast<wchar_t*>(receipt.c_str()),SE_FILE_OBJECT,
                      DACL_SECURITY_INFORMATION|PROTECTED_DACL_SECURITY_INFORMATION,
                      nullptr,nullptr,original_acl,nullptr)==ERROR_SUCCESS,
                      "settings receipts: restore private ACL after refusal fixture");
                LocalFree(original);
            }
        }
        if(!good)
            std::printf("  receipt fixture: mode=%d interleaved=%d held=%d deleted=%d delete_error=%lu "
                        "probe_error=%lu opens=%u discoveries=%u read=%d elapsed_ms=%lld error=%s\n",
                        mode,int(interleaved),int(held_valid),int(deleted),delete_error,probe_error,
                        opens,discoveries,int(bool(bytes)),static_cast<long long>(elapsed_ms),
                        bytes?"":bytes.error().c_str());
        tortilla::finish_settings_recovery(*record);
        fs::remove(temp);fs::remove(backup);
    }
    const auto file=root/"recovery/settings";
    initialize(file);const auto original=slurp(file);
    const auto failed=fail_rollback();
    auto view=tortilla::inspect_settings_recovery(file);
    check(failed.failed()&&!fs::exists(file)&&view.phase==tortilla::settings_recovery_phase::recoverable&&
              !view.readable.empty()&&slurp(view.readable)==original,
          "settings recovery: failed native rollback leaves durable verified last-good fallback");
    // The app startup/use_file path and shared shell verifier must see the
    // complete old document without mutating/deleting recovery files.
    const auto receipt_count=view.records.size();
    st.use_file(file);
    check(st.value("unrelated.one")=="preserve all"&&st.value("unrelated.two")=="line\npercent%3D"&&
              st.value("shell.noMenu")=="blocked\tother"&&!fs::exists(file)&&
              tortilla::inspect_settings_recovery(file).records.size()==receipt_count,
          "settings recovery: read-only app/shared-shell fallback reads all verified backup values");
    tortilla::settings_changes delta;delta.set("next-delta","merged after recovery");
    tortilla::settings_recovery_fail_restore_for_tests(true);
    const auto blocked=st.apply(delta);
    check(blocked.failed()&&blocked.message.find("recovery pending")!=std::string::npos&&!fs::exists(file)&&
              slurp(view.readable)==original,
          "settings recovery: another failed restore refuses a delta against an empty document");
    // Receipts from any PID are found; PID is not a freshness ranking.
    for(const auto& record:view.records)
        for(const auto& receipt:record.receipts)
            if(fs::exists(receipt))
            {
                auto name=receipt.filename().native();const auto at=name.find(L".recovery.");
                const auto end=name.find(L'.',at+10);
                name.replace(at+10,end-(at+10),L"424242");
                fs::rename(receipt,receipt.parent_path()/name);
            }
    const auto restored=st.apply(delta);st.use_file(file);
    check(restored.committed()&&st.value("unrelated.one")=="preserve all"&&
              st.value("unrelated.two")=="line\npercent%3D"&&st.value("shell.noMenu")=="blocked\tother"&&
              st.value("next-delta")=="merged after recovery"&&st.value("uncommitted").empty()&&
              tortilla::inspect_settings_recovery(file).records.empty(),
          "settings recovery: next save recovers any-PID last-good state before merging every unrelated key");
    // Unknown legacy data is not proven older just because its generation is 0.
    fail_rollback();write_text(file,"external=unknown legacy\n");
    const auto unknown=st.apply(delta);
    check(unknown.failed()&&unknown.message.find("recovery pending")!=std::string::npos&&
              slurp(file)=="external=unknown legacy\n",
          "settings recovery: unknown unmarked external target is never rolled back or overwritten");
    fs::remove(file);check(st.apply(delta).committed(),"settings recovery: known backup remains recoverable after external target removed");
    // A strictly older explicit generation can be replaced by proved last-good.
    fail_rollback();
    write_text(file,std::string(tortilla::k_settings_format_marker)+"\n"+tortilla::settings_generation_line(0)+"older=value\n");
    tortilla::settings_changes newer;newer.set("after-older","yes");
    check(st.apply(newer).committed()&&st.value("unrelated.one")=="preserve all"&&st.value("older").empty(),
          "settings recovery: explicit older generation is restored first, then the requested delta merges");
    // Two privately verified complete backups at the same generation must
    // never be selected by PID or directory enumeration order.
    {
        const auto conflict=root/"recovery/conflict";
        const auto temp_a=fs::path(conflict.native()+L".A.tmp"), temp_b=fs::path(conflict.native()+L".B.tmp");
        const auto backup_a=fs::path(conflict.native()+L".A.bak"), backup_b=fs::path(conflict.native()+L".B.bak");
        const auto header=std::string(tortilla::k_settings_format_marker)+"\n";
        const auto old_a=header+tortilla::settings_generation_line(5)+"unrelated=A\n";
        const auto old_b=header+tortilla::settings_generation_line(5)+"unrelated=B\n";
        write_text(conflict,old_a);write_text(temp_a,header+tortilla::settings_generation_line(6)+"next=A\n");
        write_text(backup_a,"");
        auto receipt_a=tortilla::begin_settings_recovery(conflict,conflict,backup_a,temp_a);
        bool made=bool(receipt_a)&&MoveFileExW(conflict.c_str(),backup_a.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH);
        write_text(conflict,old_b);write_text(temp_b,header+tortilla::settings_generation_line(6)+"next=B\n");
        write_text(backup_b,"");
        auto receipt_b=tortilla::begin_settings_recovery(conflict,conflict,backup_b,temp_b);
        made=made&&bool(receipt_b)&&MoveFileExW(conflict.c_str(),backup_b.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH);
        st.use_file(conflict);const auto refused=st.apply(delta);
        check(made&&refused.failed()&&!fs::exists(conflict)&&slurp(backup_a)==old_a&&slurp(backup_b)==old_b&&
                  refused.message.find("disagree")!=std::string::npos,
              "settings recovery: equal-generation conflicting verified backups refuse a write without choosing a PID");
        if(receipt_a)tortilla::finish_settings_recovery(*receipt_a);
        if(receipt_b)tortilla::finish_settings_recovery(*receipt_b);
        for(const auto& path:{backup_a,backup_b,temp_a,temp_b})fs::remove(path);
        st.use_file(file);
    }
    // Capture document bytes before either namespace transition. Both actual
    // app parsing and the shared shell-reader entry point must consume exactly
    // those bytes even when an unverified file reuses the old selected name.
    for(int mode=0;mode<3;++mode)
        for(bool app_reader:{false,true})
        {
            const auto raced=root/"recovery"/("reader-handoff-"+std::to_string(mode)+(app_reader?"-app":"-shared"));
            initialize(raced);const auto expected=slurp(raced);
            const auto temp=fs::path(raced.native()+L".reader.tmp"), backup=fs::path(raced.native()+L".reader.bak");
            const auto generation=*tortilla::settings_document_generation(expected);
            write_text(temp,std::string(tortilla::k_settings_format_marker)+"\n"+
                       tortilla::settings_generation_line(generation+1)+"different=attempted\n");
            write_text(backup,"");
            std::optional<tortilla::settings_recovery_record> record;
            bool prepared=true,moved=false;
            if(mode!=2)
            {
                auto intent=tortilla::begin_settings_recovery(raced,raced,backup,temp);
                prepared=bool(intent);if(intent)record=std::move(*intent);
            }
            if(mode==0)
                prepared=prepared&&MoveFileExW(raced.c_str(),backup.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH);
            tortilla::settings_recovery_after_inspect_for_tests([&] {
                if(mode==2)
                {
                    auto intent=tortilla::begin_settings_recovery(raced,raced,backup,temp);
                    prepared=prepared&&bool(intent);if(intent)record=std::move(*intent);
                }
                if(mode==0)
                {
                    moved=MoveFileExW(backup.c_str(),raced.c_str(),MOVEFILE_WRITE_THROUGH)!=0;
                    write_text(backup,"unverified=reused backup pathname\n");
                }
                else
                {
                    moved=MoveFileExW(raced.c_str(),backup.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)!=0;
                    if(mode==1)write_text(raced,"unverified=reused target pathname\n");
                }
            });
            bool exact=false;
            if(app_reader)
            {
                st.use_file(raced);
                exact=st.value("unrelated.one")=="preserve all"&&st.value("unrelated.two")=="line\npercent%3D"&&
                      st.value("shell.noMenu")=="blocked\tother"&&st.value("unverified").empty();
            }
            else
            {
                auto bytes=tortilla::read_settings_document(raced);
                exact=bytes&&*bytes==expected;
            }
            tortilla::settings_recovery_after_inspect_for_tests({});
            check(prepared&&moved&&exact,
                  "settings reader: app/shared parser keeps captured whole bytes across backup/target moves and ordinary ENOENT");
            if(mode==0)fs::remove(backup);
            else
            {
                if(fs::exists(raced))fs::remove(raced);
                MoveFileExW(backup.c_str(),raced.c_str(),MOVEFILE_WRITE_THROUGH);
            }
            if(record)tortilla::finish_settings_recovery(*record);
            fs::remove(temp);
        }
    st.use_file(file);
    // Native aliases need a second receipt so a now-dangling alias can locate
    // the canonical backup without a Windows symlink target handwalker.
    const auto alias=root/"recovery-alias";std::error_code ec;
    fs::create_symlink(file,alias,ec);
    if(!ec)
    {
        st.use_file(alias);
        check(st.value("unrelated.one")=="preserve all"&&st.value("unrelated.two")=="line\npercent%3D",
              "settings reader: configured final symlink with no pending receipt follows native target");
        const auto alias_failed=fail_rollback();
        auto alias_view=tortilla::inspect_settings_recovery(alias);
        check(alias_failed.failed()&&!fs::exists(file)&&alias_view.records.size()==1&&
                  alias_view.records.front().receipts.size()==2&&slurp(alias_view.readable)==slurp(alias_view.records.front().backup),
              "settings recovery: dangling configured alias finds dual complete canonical-bound receipts");
        st.use_file(alias);
        tortilla::settings_changes alias_delta;alias_delta.set("alias-delta","saved");
        check(st.value("unrelated.one")=="preserve all"&&st.apply(alias_delta).committed()&&
                  st.value("unrelated.two")=="line\npercent%3D"&&
                  tortilla::inspect_settings_recovery(alias).records.empty()&&
                  tortilla::inspect_settings_recovery(file).records.empty(),
              "settings recovery: alias save restores canonical target and cleans both receipt copies");
        const auto second_alias=root/"recovery-alias-two";
        fs::create_symlink(file,second_alias,ec);
        check(!ec,"settings recovery: second native alias created");
        if(!ec)
        {
            tortilla::settings_changes first;first.set("first-alias","published");
            tortilla::settings_fail_next(tortilla::settings_test_failure::backup_cleanup);
            const auto warning=st.apply(first);
            auto pending=tortilla::inspect_settings_recovery(alias);
            bool renamed=true;
            for(const auto& record:pending.records)
                for(const auto& receipt:record.receipts)
                    if(fs::exists(receipt))
                    {
                        auto name=receipt.filename().native();const auto at=name.find(L".recovery.");
                        const auto end=name.find(L'.',at+10);name.replace(at+10,end-(at+10),L"424242");
                        std::error_code rename_error;fs::rename(receipt,receipt.parent_path()/name,rename_error);
                        renamed=renamed&&!rename_error;
                    }
            st.use_file(second_alias);
            tortilla::settings_changes second;second.set("second-alias","merged");
            const auto saved=st.apply(second);
            check(warning.has_cleanup_warning()&&renamed&&saved.committed()&&
                      st.value("first-alias")=="published"&&st.value("second-alias")=="merged"&&
                      st.value("unrelated.one")=="preserve all"&&
                      tortilla::inspect_settings_recovery(file).records.empty()&&
                      tortilla::inspect_settings_recovery(alias).records.empty()&&
                      tortilla::inspect_settings_recovery(second_alias).records.empty(),
                  "settings recovery: second alias reconciles canonical any-PID cleanup receipts before next generation");
            tortilla::settings_changes before_repoint;
            before_repoint.set("published-before-repoint","keep");
            tortilla::settings_fail_next(tortilla::settings_test_failure::backup_cleanup);
            const auto pending_warning=st.apply(before_repoint);
            const auto unchanged=slurp(file);
            const auto new_target=root/"repointed-missing-target";
            fs::remove(second_alias);
            fs::create_symlink(new_target,second_alias,ec);
            tortilla::settings_changes after_repoint;
            after_repoint.set("wrong-old-target-delta","must never appear");
            const auto repointed=st.apply(after_repoint);
            check(pending_warning.has_cleanup_warning()&&!ec&&repointed.failed()&&
                      !repointed.message.empty()&&slurp(file)==unchanged&&!fs::exists(new_target)&&
                      fs::is_symlink(second_alias)&&
                      settings_on_disk(file).at("published-before-repoint")=="keep"&&
                      !settings_on_disk(file).contains("wrong-old-target-delta"),
                  "settings recovery: repointed dangling alias after cleanup warning never publishes a delta to its former target");
        }
    }
    else
    {
        check(ec.value()==ERROR_PRIVILEGE_NOT_HELD,"settings recovery: alias fixture skips only missing symlink privileges");
        std::printf("settings recovery: alias receipt case skipped (symlink privileges unavailable)\n");
    }
    (void)st.take_save_report();
}
#endif

#ifndef _WIN32
#ifdef __linux__
void settings_linux_acl_cases(const std::filesystem::path& root)
{
    namespace fs=std::filesystem;fs::create_directories(root);
    auto& st=tortilla::settings::get();const auto failure=root/"acl-failure";
    write_text(failure,"secret=unchanged\n");st.use_file(failure);bool empty=false;
    tortilla::settings_temp_created_for_tests([&](std::intptr_t fd){struct stat temp{};empty=::fstat(int(fd),&temp)==0&&temp.st_size==0;});
    tortilla::settings_changes change;change.set("delta","unpublished");
    tortilla::settings_fail_next(tortilla::settings_test_failure::acl);const auto refused=st.apply(change);
    tortilla::settings_temp_created_for_tests({});bool clean=true;
    for(const auto& temp:tortilla::settings_temp_files(failure))clean=clean&&!fs::exists(temp);
    check(refused.failed()&&refused.message.find(rap::sys::path_to_utf8(failure))!=std::string::npos&&
              empty&&clean&&slurp(failure)=="secret=unchanged\n"&&!st.contains("delta"),
          "settings Linux ACL: failed preservation refuses publication and removes empty temp even without ACL support");

    // Linux UAPI ACL xattr v2: header, then little-endian tag/permissions/id.
    // https://github.com/torvalds/linux/blob/master/include/uapi/linux/posix_acl_xattr.h
    auto acl_blob=[](uint32_t uid,uint16_t owner,uint16_t mask){
        std::vector<char> bytes;auto put=[&](uint32_t n,int size){for(int i=0;i<size;++i)bytes.push_back(char(n>>(8*i)));};
        put(2,4);auto entry=[&](uint16_t tag,uint16_t perm,uint32_t id){put(tag,2);put(perm,2);put(id,4);};
        entry(1,owner,UINT32_MAX);entry(2,4,uid);entry(4,0,UINT32_MAX);entry(16,mask,UINT32_MAX);entry(32,0,UINT32_MAX);return bytes;};
    auto read_fd=[](int fd)->std::pair<int,std::vector<char>>{
        const auto size=::fgetxattr(fd,"system.posix_acl_access",nullptr,0);
        if(size<0)return {errno,{}};if(size>65536)return {E2BIG,{}};
        std::vector<char> bytes(size);const auto count=::fgetxattr(fd,"system.posix_acl_access",bytes.data(),bytes.size());
        if(count<0)return {errno,{}};if(count!=size)return {ERANGE,{}};return {0,std::move(bytes)};};
    auto read_path=[&](const fs::path& path){int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC);
        if(fd<0)return std::pair<int,std::vector<char>>{errno,{}};auto result=read_fd(fd);::close(fd);return result;};
    auto mask=[](const std::pair<int,std::vector<char>>& acl)->int{
        if(acl.first)return -1;for(size_t at=4;at+8<=acl.second.size();at+=8)
            if(static_cast<unsigned char>(acl.second[at])==16)return static_cast<unsigned char>(acl.second[at+2]);return -1;};
    const auto directory=root/"inherit";fs::create_directory(directory);
    const auto plain=directory/"plain",extended=directory/"extended";
    for(const auto& file:{plain,extended}){write_text(file,"secret=keep\n");::chmod(file.c_str(),0640);}
    const uint32_t named=::getuid()==65534?65532:65534;
    const auto inherited=acl_blob(named,7,7),original=acl_blob(named-1,6,4);
    if(::setxattr(directory.c_str(),"system.posix_acl_default",inherited.data(),inherited.size(),0)!=0)
    {
        const int e=errno;
        if(e==ENOTSUP)std::printf("settings Linux ACL: named-user/default-ACL fixture skipped (filesystem ACLs unsupported)\n");
        else check(false,"settings Linux ACL: supported default ACL fixture can be installed");
        return;
    }
    bool prepared=::removexattr(plain.c_str(),"system.posix_acl_access")==0||errno==ENODATA;
    prepared=prepared&&::setxattr(extended.c_str(),"system.posix_acl_access",original.data(),original.size(),0)==0;
    check(prepared,"settings Linux ACL: originals with absent and distinct named-user ACLs prepared");
    if(!prepared)return;
    const auto probe=directory/"probe";int fd=::open(probe.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    const auto disabled=fd<0?std::pair<int,std::vector<char>>{errno,{}}:read_fd(fd);
    const bool widened=fd>=0&&::fchmod(fd,0640)==0;
    const auto activated=fd<0?std::pair<int,std::vector<char>>{errno,{}}:read_fd(fd);
    if(fd>=0)::close(fd);fs::remove(probe);
    check(mask(disabled)==0&&widened&&mask(activated)==4,
          "settings Linux ACL: real default named-user grant is masked at0600 and activated by naive0640 chmod");
    for(const auto& file:{plain,extended})
    {
        const auto expected=read_path(file);st.use_file(file);bool masked=false;
        tortilla::settings_temp_created_for_tests([&](std::intptr_t created){struct stat temp{};
            masked=::fstat(int(created),&temp)==0&&temp.st_size==0&&mask(read_fd(int(created)))==0;});
        tortilla::settings_changes delta;delta.set("added","saved");const auto saved=st.apply(delta);
        tortilla::settings_temp_created_for_tests({});
        check(saved.committed()&&masked&&read_path(file)==expected&&st.value("secret")=="keep"&&st.value("added")=="saved",
              "settings Linux ACL: published ACL exactly matches original absent/present ACL without inherited grants");
    }
}
#endif
void settings_posix_identity_cases(const std::filesystem::path& root)
{
    namespace fs=std::filesystem;
    fs::create_directories(root);
#ifdef __linux__
    settings_linux_acl_cases(root/"access-acl");
#endif
    auto& st=tortilla::settings::get();
    const auto file=root/"group-failure";
    write_text(file,"secret=unchanged\n");::chmod(file.c_str(),0640);
    struct stat before{},after{};::stat(file.c_str(),&before);
    bool empty=false,private_mode=false;
    tortilla::settings_temp_created_for_tests([&](std::intptr_t fd) {
        struct stat temp{};
        empty=::fstat(int(fd),&temp)==0&&temp.st_size==0;
        private_mode=empty&&(temp.st_mode&0777)==0600;
    });
    st.use_file(file);tortilla::settings_changes change;change.set("delta","not published");
    tortilla::settings_fail_next(tortilla::settings_test_failure::group);
    const auto refused=st.apply(change);
    tortilla::settings_temp_created_for_tests({});
    const bool same=::stat(file.c_str(),&after)==0&&before.st_uid==after.st_uid&&
        before.st_gid==after.st_gid&&before.st_mode==after.st_mode;
    bool clean=true;for(const auto& temp:tortilla::settings_temp_files(file))clean=clean&&!fs::exists(temp);
    check(refused.failed()&&refused.message.find(rap::sys::path_to_utf8(file))!=std::string::npos&&
              empty&&same&&slurp(file)=="secret=unchanged\n"&&clean&&!st.contains("delta"),
          "settings POSIX: failed group change preserves original identity/mode/bytes and removes its empty temp");
    if(private_mode)check(true,"settings POSIX: group-change failure occurs while temp is still private0600");
    else std::printf("settings POSIX: private0600 mode assertion skipped (filesystem mode enforcement unavailable); empty fail-closed temp verified\n");

    // Exercise genuine setgid inheritance where the filesystem and current
    // credentials permit it; the injected failure above needs no extra group.
    const auto directory=root/"setgid";fs::create_directory(directory);
    const auto grouped=directory/"settings";write_text(grouped,"unrelated=keep\n");
    ::chmod(grouped.c_str(),0640);struct stat original{};::stat(grouped.c_str(),&original);
    std::optional<gid_t> other;
    const int count=::getgroups(0,nullptr);std::vector<gid_t> groups(count>0?count:0);
    if(count>0&&::getgroups(count,groups.data())==count)
        for(gid_t group:groups)if(group!=original.st_gid){other=group;break;}
    if(!other&&::geteuid()==0)other=original.st_gid==0?1:0;
    bool supported=other&&::chown(directory.c_str(),static_cast<uid_t>(-1),*other)==0&&
        ::chmod(directory.c_str(),02770)==0;
    const auto probe=directory/"probe";
    if(supported)
    {
        write_text(probe,"");struct stat inherited{};
        supported=::stat(probe.c_str(),&inherited)==0&&inherited.st_gid==*other&&inherited.st_gid!=original.st_gid;
        fs::remove(probe);
    }
    if(supported)
    {
        st.use_file(grouped);bool inherited=false;
        tortilla::settings_temp_created_for_tests([&](std::intptr_t fd){struct stat temp{};
            inherited=::fstat(int(fd),&temp)==0&&temp.st_gid==*other&&(temp.st_mode&0777)==0600&&temp.st_size==0;});
        tortilla::settings_changes delta;delta.set("added","saved");const auto saved=st.apply(delta);
        tortilla::settings_temp_created_for_tests({});struct stat published{};
        check(saved.committed()&&inherited&&::stat(grouped.c_str(),&published)==0&&
                  published.st_uid==original.st_uid&&published.st_gid==original.st_gid&&(published.st_mode&07777)==(original.st_mode&07777)&&
                  st.value("unrelated")=="keep"&&st.value("added")=="saved",
              "settings POSIX: inherited setgid group is restored before original0640 permissions and contents");
    }
    else std::printf("settings POSIX: real differing-group setgid fixture skipped (group/inheritance capability unavailable)\n");

    const auto old_target=root/"wait-old",new_target=root/"wait-new",alias=root/"wait-alias";
    write_text(old_target,"old=keep\n");write_text(new_target,"new=keep\n");
    std::error_code ec;fs::create_symlink(old_target,alias,ec);
    if(ec){std::printf("settings POSIX: lock-wait alias repoint skipped (symlinks unavailable)\n");return;}
    st.use_file(alias);auto held=std::make_unique<tortilla::settings_lock_holder>(old_target);
    if(!held->held()){std::printf("settings POSIX: lock-wait alias repoint skipped (writer locking unavailable)\n");return;}
    const auto unchanged=slurp(old_target);std::atomic<bool> ready=false,done=false;
    tortilla::settings::saved saved;
    std::thread writer([&]{tortilla::settings_before_lock_for_tests([&]{ready=true;});
        tortilla::settings_changes delta;delta.set("pending","new target only");saved=st.apply(delta);done=true;});
    for(int i=0;i<1000&&!ready;++i)std::this_thread::sleep_for(std::chrono::milliseconds(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));const bool waited=ready&&!done;
    fs::remove(alias);fs::create_symlink(new_target,alias,ec);held.reset();writer.join();
    check(waited&&!ec&&saved.committed()&&slurp(old_target)==unchanged&&
              settings_on_disk(new_target)==std::map<std::string,std::string>{{"new","keep"},{"pending","new target only"}},
          "settings POSIX: alias repointed while writer waits on old lock restarts and changes only new target");
}
#endif

// Windows delegates link/parent substitution to the same native open as readers.
void settings_path_cases(const std::string& scratch)
{
    namespace fs = std::filesystem;
#ifdef _WIN32
    const auto root = fs::absolute(rap::sys::path_from_utf8(scratch) / "settings-native-paths");
    fs::create_directories(root / "base");
    fs::create_directories(root / "elsewhere/child");
    settings_windows_security_cases(root);
    settings_pending_recovery_cases(root);
    auto& st = tortilla::settings::get();
    tortilla::settings_changes changes;
    changes.set("saved", "yes");
    const auto plain = root / "first-save/sub/prefs";
    st.use_file(plain);
    check(st.apply(changes).committed() && fs::is_regular_file(plain),
          "settings native: missing plain first-save suffix is created");
    // An existing file resolves without requesting read or write permissions;
    // its final extended path remains usable by all later file operations.
    st.use_file(plain);
    changes.set("saved", "again");
    check(st.apply(changes).committed() && st.value("saved") == "again",
          "settings native: existing file uses native final path for replacement");

    std::error_code ec;
    fs::create_directory_symlink(root / "elsewhere/child", root / "base/jump", ec);
    if (ec)
    {
        check(ec.value() == ERROR_PRIVILEGE_NOT_HELD,
              "settings native: link fixture failure is only skipped for missing symlink privileges");
        if (ec.value() == ERROR_PRIVILEGE_NOT_HELD)
            std::printf("settings native: link/parent and dangling cases skipped (symlink privilege unavailable)\n");
        return;
    }
    fs::create_symlink(L"jump\\..\\prefs", root / "base/settings", ec);
    check(!ec, "settings native: relative file-link fixture created");
    if (ec) return;
    auto native_read = [&](const fs::path& file) -> std::optional<std::string>
    {
        HANDLE h = CreateFileW(file.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE) return {};
        char data[256];
        DWORD read = 0;
        const bool ok = ReadFile(h, data, sizeof data, &read, nullptr) != 0;
        CloseHandle(h);
        return ok ? std::optional<std::string>(std::string(data, read)) : std::nullopt;
    };
    for (const auto& input : {root / "base/settings", root / "base/jump/../prefs"})
    {
        write_text(root / "base/prefs", "kept=base\n");
        write_text(root / "elsewhere/prefs", "kept=elsewhere\n");
        const auto native = native_read(input);
        check(native && (*native == "kept=base\n" || *native == "kept=elsewhere\n"),
              "settings native: OS chooses one distinct existing candidate");
        if (!native) continue;
        const bool base = *native == "kept=base\n";
        const auto selected = root / (base ? "base/prefs" : "elsewhere/prefs");
        const auto other = root / (base ? "elsewhere/prefs" : "base/prefs");
        const auto untouched = slurp(other);
        st.use_file(input);
        const bool reader_matches = st.value("kept") == (base ? "base" : "elsewhere");
        const auto saved = st.apply(changes);
        check(saved.committed() && reader_matches && slurp(other) == untouched &&
                  slurp(selected).find("saved=again\n") != std::string::npos &&
                  tortilla::settings_lock_file(input) == tortilla::settings_lock_file(selected),
              "settings native: link/parent save changes only native-opened target, sharing its lock");
    }
    fs::create_symlink("future", root / "base/dangling", ec);
    check(!ec, "settings native: dangling file-link fixture created");
    if (ec) return;
    fs::create_directory_symlink(root / "missing-dir", root / "dangling-dir", ec);
    check(!ec, "settings native: dangling intermediate directory-link fixture created");
    if (ec) return;
    auto entries = [&] {
        std::vector<fs::path> out;
        for (const auto& item : fs::recursive_directory_iterator(root)) out.push_back(item.path());
        std::sort(out.begin(), out.end());
        return out;
    };
    for (const auto& input : {root / "base/dangling", root / "dangling-dir/prefs"})
    {
        const auto before = entries();
        st.use_file(input);
        const auto saved = st.apply(changes);
        check(saved.failed() && !saved.message.empty() && before == entries() &&
                  !fs::exists(root / "base/future") && !fs::exists(root / "missing-dir"),
              "settings native: dangling reparse path fails before lock/temp/target writes");
    }
#else
    settings_posix_identity_cases(fs::absolute(rap::sys::path_from_utf8(scratch)/"settings-posix-identity"));
    struct path_case
    {
        const char* name;
        fs::path input, expected;
        bool pure = false, accepted = true, links = false;
    };
    constexpr bool native_plain_parent = false;
    const fs::path native_directory_parent = "elsewhere/prefs";
    const std::vector<path_case> cases = {
        {"POSIX root parent", "/../x", "/x", true},
        {"POSIX repeated parent", "/dir/../../x", "/x", true},
        {"existing directory parent", "base/existing/../prefs", "base/prefs"},
        {"directory link parent", "base/link/../prefs", native_directory_parent, false, true, true},
        {"relative link parent", "base/settings", "elsewhere/prefs", false, true, true},
        {"absolute link", "base/absolute", "elsewhere/prefs", false, true, true},
        {"absolute directory link resets depth", "base/absolute-dir/../../prefs", "prefs", false, true, true},
        {"absolute link target resets depth before parent", "base/absolute-parent", "prefs", false, true, true},
        {"dangling final link", "base/dangling", "elsewhere/future", false, true, true},
        {"missing link target before parent", "base/bad-missing", "base/prefs", false, false, true},
        {"missing plain component before parent", "base/missing/../prefs", "base/prefs", false, native_plain_parent},
        {"non-directory link target before parent", "base/bad-file", "base/prefs", false, false, true},
        {"non-directory plain component before parent", "base/not-directory/../prefs", "base/prefs", false, native_plain_parent},
        {"missing link target parent", "base/missing-parent", "base/missing/prefs", false, false, true},
        {"self link", "base/self", "base/prefs", false, false, true},
        {"mutual links", "base/one", "base/prefs", false, false, true},
        {"plain first-save suffix", "base/new/sub/prefs", "base/new/sub/prefs"},
    };
    auto& st = tortilla::settings::get();
    for (size_t index = 0; index < cases.size(); ++index)
    {
        const auto& c = cases[index];
        const std::string label = std::string("settings path table: ") + c.name;
        if (c.pure)
        {
            const auto parts = tortilla::split_settings_path(c.input);
            tortilla::settings_path_cursor cursor(parts.root);
            for (const auto& part : parts.components) cursor.step(part);
            check(cursor.path().native() == c.expected.native(), label.c_str());
            continue;
        }
        const auto root = rap::sys::path_from_utf8(scratch) / "settings-path-cases" /
                          std::to_string(index);
        fs::create_directories(root / "base/existing");
        fs::create_directories(root / "elsewhere/child");
        for (const auto& p : {root / "prefs", root / "base/prefs", root / "elsewhere/prefs"})
            write_text(p, "kept=1\n");
        write_text(root / "base/not-directory", "ordinary file\n");
        bool links = true;
        auto link = [&](const fs::path& to, const fs::path& name, bool directory = false)
        {
            std::error_code ec;
            if (directory) fs::create_directory_symlink(to, root / name, ec);
            else fs::create_symlink(to, root / name, ec);
            links = links && !ec;
        };
        link("../elsewhere/child", "base/link", true);
        link("link/../prefs", "base/settings");
        link(root / "elsewhere/prefs", "base/absolute");
        link(root / "elsewhere/child", "base/absolute-dir", true);
        link(root / "elsewhere/child/../../prefs", "base/absolute-parent");
        link("../elsewhere/future", "base/dangling");
        link("missing/../prefs", "base/bad-missing");
        link("not-directory/../prefs", "base/bad-file");
        link("missing/prefs", "base/missing-parent");
        link("self", "base/self");
        link("two", "base/one");
        link("one", "base/two");
        if (c.links && !links)
        {
            check(true, (label + " (symlinks unavailable)").c_str());
            continue;
        }
        auto entries = [&]
        {
            std::vector<fs::path> out;
            for (const auto& e : fs::recursive_directory_iterator(root)) out.push_back(e.path());
            std::sort(out.begin(), out.end());
            return out;
        };
        const auto before = entries();
        const auto expected = root / c.expected;
        const bool read_existing = fs::exists(expected);
        st.use_file(root / c.input);
        const bool read_right = !read_existing || st.value("kept") == "1";
        tortilla::settings_changes changes;
        changes.set("case", std::to_string(index));
        const auto saved = st.apply(changes);
        if (c.accepted)
            check(saved.committed() && read_right && st.value("case") == std::to_string(index) &&
                      slurp(expected).find("case=" + std::to_string(index) + "\n") != std::string::npos &&
                      tortilla::settings_lock_file(root / c.input) == tortilla::settings_lock_file(expected),
                  label.c_str());
        else
            check(saved.failed() && !saved.message.empty() && !st.contains("case") && before == entries() &&
                      slurp(root / "prefs") == "kept=1\n" &&
                      slurp(root / "base/prefs") == "kept=1\n" &&
                      slurp(root / "elsewhere/prefs") == "kept=1\n",
                  label.c_str());
    }
    // POSIX retains its established policy of creating a dangling final link's
    // target. Repointing still must not publish through the former target.
    const auto repoint_root=fs::absolute(rap::sys::path_from_utf8(scratch)/"settings-repoint");
    fs::create_directories(repoint_root);
    const auto old_target=repoint_root/"old",new_target=repoint_root/"new",alias=repoint_root/"alias";
    write_text(old_target,"unrelated=keep\n");
    std::error_code link_error;fs::create_symlink(old_target,alias,link_error);
    if(link_error)check(true,"settings POSIX: repoint fixture skipped (symlinks unavailable)");
    else
    {
        st.use_file(alias);tortilla::settings_changes first;first.set("before-repoint","published");
        tortilla::settings_fail_next(tortilla::settings_test_failure::cleanup_warning);
        const auto warning=st.apply(first);const auto unchanged=slurp(old_target);
        fs::remove(alias);fs::create_symlink(new_target,alias);
        tortilla::settings_changes second;second.set("after-repoint","new target only");
        const auto saved=st.apply(second);
        check(warning.has_cleanup_warning()&&saved.committed()&&slurp(old_target)==unchanged&&
                  settings_on_disk(new_target)==std::map<std::string,std::string>{{"after-repoint","new target only"}},
              "settings POSIX: repointed dangling alias follows existing first-save policy without changing the former target");
    }
#endif
}

// Settings saved by several processes at once, read by another meanwhile,
// and saves that fail.
void settings_across_processes(const std::string& scratch)
{
    const std::string settings_header = std::string(tortilla::k_settings_format_marker) + "\n";
    settings_key_cases(scratch);
    settings_generation_cases(scratch);
    settings_path_cases(scratch);
    namespace fs = std::filesystem;
    const fs::path dir = rap::sys::path_from_utf8(scratch) / "settings-shared";
    fs::create_directories(dir);
    auto& st = tortilla::settings::get();

// Two processes, each with a snapshot from before the other's saves:
    // neither's keys or history entries are lost, and a reader (as the
    // shell extension reads) only ever sees a whole document. The first
    // and last keys mark one.
    {
        const fs::path file = dir / "two";
        write_text(file, "!first=1\n~last=1\n");
        const int count = 40;
        const std::string exe = rap::sys::path_to_utf8(rap::sys::executable_path());
        std::atomic<bool> stop{false};
        // Each child saves through a link of its own to the one file, where
        // links can be made: the two still share one lock.
        std::error_code ec;
        const fs::path link_a = dir / "two-link-a", link_b = dir / "two-link-b";
        fs::create_symlink("two", link_a, ec);
        if (!ec) fs::create_symlink("two", link_b, ec);
        const bool linked = !ec;
        // Exercise the shared app/shell reader, including its verified
        // recovery snapshot handoff while both writers replace the file.
        std::atomic<int> reads{0}, torn{0}, unopened{0};
        std::string reader_error;
        std::thread reader(
            [&]
            {
                while (!stop)
                {
                    auto text = tortilla::read_settings_document(file);
                    if (text)
                    {
                        ++reads;
                        std::string_view document(*text);
                        if (document.starts_with(settings_header)) document.remove_prefix(settings_header.size());
                        if (document.starts_with(tortilla::k_settings_generation_prefix))
                        {
                            const auto end = document.find('\n');
                            if (end != document.npos) document.remove_prefix(end + 1);
                        }
                        if (!document.starts_with("!first=1\n") || !document.ends_with("~last=1\n")) ++torn;
                    }
                    else
                    {
                        ++unopened;
                        reader_error = text.error();
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            });
        std::vector<int> exits(2, -1);
        std::vector<std::string> outputs(2);
        std::vector<std::thread> children;
        for (int c = 0; c < 2; ++c)
            children.emplace_back(
                [&, c]
                {
                    const fs::path through = !linked ? file : c ? link_b : link_a;
                    const std::vector<std::string> args = {"--settings-child",
                                                           rap::sys::path_to_utf8(through),
                                                           c ? "b" : "a", std::to_string(count)};
                    if (auto r = rap::sys::process::run(exe, args))
                    {
                        exits[c] = r->exit_code;
                        outputs[c] = r->output;
                    }
                });
        // The children name their ready files after the path they were
        // given, and wait for its go file.
        const fs::path ready_a = linked ? dir / "two-link-a.ready-a" : dir / "two.ready-a";
        const fs::path ready_b = linked ? dir / "two-link-b.ready-b" : dir / "two.ready-b";
        for (int i = 0; i < 3000 && !(fs::exists(ready_a) && fs::exists(ready_b)); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        for (const fs::path& go : {dir / "two.go", dir / "two-link-a.go", dir / "two-link-b.go"})
            write_text(go, "");
        for (std::thread& t : children) t.join();
        stop = true;
        reader.join();
        for (const std::string& o : outputs)
            if (!o.empty()) std::fputs(o.c_str(), stdout);

        const auto saved = settings_on_disk(file);
        bool keys = saved.count("!first") && saved.count("~last");
        for (const char* tag : {"a", "b"})
            for (int i = 0; i < count; ++i)
            {
                auto it = saved.find(std::string(tag) + ".key" + std::to_string(i));
                keys = keys && it != saved.end() && it->second == std::to_string(i);
            }
        check(exits[0] == 0 && exits[1] == 0 && keys &&
                  (!linked || (fs::is_symlink(link_a) && fs::is_symlink(link_b))),
              linked ? "settings: two processes saving at once, through two links to one file, "
                       "both keep their keys"
                     : "settings: two processes saving at once both keep their keys (no links "
                       "here)");
        std::vector<std::string> entries = tortilla::history_entries(
            saved.count("shared.history") ? saved.at("shared.history") : std::string());
        std::sort(entries.begin(), entries.end());
        std::vector<std::string> want;
        for (const char* tag : {"a", "b"})
            for (int i = 0; i < count; ++i)
                want.push_back(std::string(tag) + "-" + std::to_string(i));
        std::sort(want.begin(), want.end());
        check(entries == want, "settings: two processes adding to one history both keep theirs");
        const std::string seen = "settings: a reader meanwhile only ever sees a whole document (" +
                                 std::to_string(reads) + " read, " + std::to_string(torn) +
                                 " in part, " + std::to_string(unopened) + " not opened)";
        if (!reader_error.empty()) std::printf("  shared settings reader: %s\n", reader_error.c_str());
        check(reads > 0 && torn == 0 && unopened == 0, seen.c_str());
        bool leftovers = false;
        for (const auto& e : fs::directory_iterator(dir))
            if (e.path().extension() == ".tmp") leftovers = true;
        check(!leftovers, "settings: no temporary files left behind");
    }

    // A change made from a snapshot that another process has since moved
    // on from: it applies to the file as it is, keeping the other's keys,
    // even a value this process's copy already had. A long value (a
    // history, the accounts) another key's save writes back whole.
    {
        const fs::path file = dir / "stale";
        write_text(file, "x=1\n");
        st.use_file(file);
        const std::string long_value(5000, 'v');
        write_text(file, "elsewhere=1\nlong=" + long_value + "\nx=2\n");  // another process's save
        st.set("x", "1");
        check(settings_on_disk(file) == std::map<std::string, std::string>{{"elsewhere", "1"},
                                                                           {"long", long_value},
                                                                           {"x", "1"}} &&
                  st.value("elsewhere") == "1" && st.value("long") == long_value,
              "settings: a save from a stale copy keeps others' changes, long ones whole");
    }

    // Changes saved together: in order, as one update.
    {
        const fs::path file = dir / "together";
        write_text(file, "gone=1\nh=x\n");
        st.use_file(file);
        tortilla::settings_changes c;
        c.set("w.size", "1,2");
        c.set_numbers("w.position", {3.4f, 5.6f});
        c.remove("gone");
        c.add_to_history("h", "y");
        c.set("later", "a");
        c.set("later", "b");
        check(st.apply(c).committed() &&
                  settings_on_disk(file) ==
                      std::map<std::string, std::string>{
                          {"h", "y\tx"}, {"later", "b"}, {"w.position", "3,6"}, {"w.size", "1,2"}},
              "settings: changes saved together, in order");
    }

    // A save that can't be written leaves the file as it was, and this
    // process's copy too; the next save that can, saves.
    {
        const fs::path file = dir / "fails";
        write_text(file, "");
        st.use_file(file);
        st.set("kept", "1");
        const std::string before = slurp(file);
        // Every name the update could be written to is taken.
        const std::vector<fs::path> temps = tortilla::settings_temp_files(file);
        for (const fs::path& t : temps) fs::create_directory(t);
        tortilla::settings_changes c;
        c.set("lost", "1");
        c.add_to_history("h", "e");
        const tortilla::settings::saved saved = st.apply(c);
        st.remove("kept");
        check(saved.failed() && !saved.message.empty() && before == settings_header + tortilla::settings_generation_line(1) + "kept=1\n" && slurp(file) == before &&
                  st.value("lost").empty() && st.history("h").empty() && st.value("kept") == "1",
              "settings: a failed save keeps the last good file, and the copy of it");
        for (const fs::path& t : temps) fs::remove(t);
        st.set("lost", "1");
        check(settings_on_disk(file) ==
                  std::map<std::string, std::string>{{"kept", "1"}, {"lost", "1"}},
              "settings: the next save after a failed one saves");
    }

    // Failures after creation must never promote partial/new contents, must
    // clean their own temporary, and must retain the first useful reason.
    for (auto fault : {tortilla::settings_test_failure::flush,
                       tortilla::settings_test_failure::close,
                       tortilla::settings_test_failure::replace})
    {
        const fs::path file = dir / "io-fails";
        write_text(file, "kept=1\n");
        st.use_file(file);
        tortilla::settings_changes c;
        c.set("lost", "1");
        tortilla::settings_fail_next(fault);
        const auto saved = st.apply(c);
        bool clean = true;
        for (const auto& temp : tortilla::settings_temp_files(file))
            clean = clean && !fs::exists(temp);
        check(saved.failed() && saved.message.find(std::generic_category().message(EIO)) != std::string::npos &&
                  slurp(file) == "kept=1\n" &&
                  st.value("kept") == "1" && !st.contains("lost") && clean,
              fault == tortilla::settings_test_failure::flush
                  ? "settings: flush failure preserves file/copy, reports reason and removes temp"
              : fault == tortilla::settings_test_failure::close
                  ? "settings: close failure preserves file/copy, reports reason and removes temp"
                  : "settings: replace failure preserves file/copy, reports reason and removes temp");
        check(st.apply(c).committed() && st.value("lost") == "1",
              "settings: a save succeeds after an I/O failure");
    }

    // Convenience calls cannot return an error: retain it for the next window
    // and log immediately, without changing the previous saved value.
    {
        const fs::path file = dir / "reported";
        write_text(file, "kept=1\n");
        st.use_file(file);
        (void)st.take_save_report();
        tortilla::settings_fail_next(tortilla::settings_test_failure::close);
        st.set("lost", "1");
        check(!st.take_save_report().message.empty() && st.take_save_report().message.empty() &&
                  slurp(file) == "kept=1\n" && !st.contains("lost"),
              "settings: convenience save failures are retained until reported once");
    }
#ifndef _WIN32
    {
        const fs::path file = dir / "no-lock-records";
        write_text(file, "kept=1\n");
        st.use_file(file);
        tortilla::settings_changes c;
        c.set("lost", "1");
        tortilla::settings_fail_next(tortilla::settings_test_failure::no_locks);
        const auto saved = st.apply(c);
        check(saved.failed() && !saved.message.empty() && slurp(file) == "kept=1\n" &&
                  !st.contains("lost"),
              "settings: ENOLCK fails the save rather than proceeding unlocked");
    }
#endif

    // Whatever is already at a temporary file's name (a link to someone's
    // file, here) is passed over and left as it was: not written through,
    // not installed as the settings, not removed.
    {
        const fs::path file = dir / "planted";
        write_text(file, "a=1\n");
        st.use_file(file);
        const fs::path victim = dir / "planted-victim";
        write_text(victim, "mine\n");
        const fs::path first = tortilla::settings_temp_files(file).front();
        std::error_code ec;
        fs::create_symlink(victim, first, ec);
        if (ec)
            check(true,
                  "settings: a link at a temporary file's name is left alone (no links here)");
        else
        {
            const bool saved_ok = bool(st.apply(
                []
                {
                    tortilla::settings_changes c;
                    c.set("b", "2");
                    return c;
                }()).committed());
            check(saved_ok && slurp(victim) == "mine\n" && fs::is_symlink(first) &&
                      !fs::is_symlink(file) && slurp(file) == settings_header + tortilla::settings_generation_line(1) + "a=1\nb=2\n",
                  "settings: a link at a temporary file's name is left alone");
            fs::remove(first);
        }
    }

    // A lock that can't be taken fails the save, and nothing is written:
    // one whose file can't be opened (a folder in its place), and one
    // another writer holds past the wait, for every writer waiting on it.
    {
        const fs::path file = dir / "locked";
        write_text(file, "a=1\n");
        st.use_file(file);
        const fs::path lock = tortilla::settings_lock_file(file);
        fs::create_directory(lock);
        tortilla::settings_changes c;
        c.set("b", "2");
        const tortilla::settings::saved saved = st.apply(c);
        check(saved.failed() && !saved.message.empty() && slurp(file) == "a=1\n" && st.value("b").empty(),
              "settings: a save whose lock can't be opened saves nothing");
        fs::remove(lock);

        tortilla::settings_lock_holder other(file);
        if (!other.held())
            check(true, "settings: a save waits for a held lock, then fails (no locks here)");
        else
        {
            st.set_lock_wait(std::chrono::milliseconds(300));
            const auto start = std::chrono::steady_clock::now();
            std::atomic<int> failed{0};
            std::vector<std::thread> writers;
            for (int i = 0; i < 2; ++i)
                writers.emplace_back(
                    [&, i]
                    {
                        tortilla::settings_changes w;
                        w.set("w" + std::to_string(i), "1");
                        if (!st.apply(w).committed()) ++failed;
                    });
            for (std::thread& t : writers) t.join();
            const auto waited = std::chrono::steady_clock::now() - start;
            st.set_lock_wait(std::chrono::milliseconds(5000));
            check(failed == 2 && waited < std::chrono::seconds(3) && slurp(file) == "a=1\n",
                  "settings: saves wait for a held lock, then fail, saving nothing");
        }
    }
    // Free again: saves.
    {
        const fs::path file = dir / "locked";
        st.use_file(file);
        st.set("b", "2");
        check(slurp(file) == settings_header + tortilla::settings_generation_line(1) + "a=1\nb=2\n", "settings: the lock let go, saves save");
    }
    (void)st.take_save_report();  // expected convenience failures above were observed
}

}  // namespace

// Draws nothing; text is 7 px a character, for label layout.
class null_painter : public rap::painter
{
public:
    rap::color resolve(const rap::paint&) const override { return {}; }
    void line(rap::point_f, rap::point_f, const rap::paint&, float, rap::line_cap) override {}
    void curve(rap::point_f, rap::point_f, rap::point_f, rap::point_f, const rap::paint&,
               float) override
    {
    }
    void circle(rap::point_f, float, std::optional<rap::paint>, std::optional<rap::paint>) override
    {
    }
    void rect(rap::rect_f, float, std::optional<rap::paint>, std::optional<rap::paint>) override {}
    void polygon(const std::vector<rap::point_f>&, std::optional<rap::paint>,
                 std::optional<rap::paint>, float) override
    {
    }
    void arc(rap::point_f, float, float, float, const rap::paint&, float, rap::line_cap) override {}
    void image(const rap::image&, rap::rect_f, rap::rect_f, rap::filter, float) override {}
    float device_scale() const override { return 1; }
    void push_clip(rap::rect_f) override {}
    void pop_clip() override {}
    void text(rap::point_f, const std::string&, const rap::text_style&) override {}
    rap::size_f measure(const std::string& s, const rap::text_style&) const override
    {
        return {7.0f * s.size(), 14};
    }
};

// A repository made with --object-format=sha256: its ids, refs, history and
// changes as git has them.
void sha256_repository_tests(const std::string& root)
{
    using namespace tortilla;
    check(is_full_hex(std::string(40, 'a')) && is_full_hex(std::string(64, '0')) &&
              !is_full_hex(std::string(41, 'a')) && !is_full_hex(std::string(64, 'A')) &&
              !is_full_hex(std::string(63, 'f') + "g"),
          "sha256: a whole hash is 40 or 64 lowercase hex digits");
    {
        oid a, b;
        a.size = b.size = oid::sha256_size;
        a.bytes[31] = 0xab;
        check(a.hex().size() == 64 && a.hex().ends_with("ab") && a.hex(8) == "00000000" &&
                  !(a == b) && oid{}.hex() == std::string(40, '0') && !(oid{} == b),
              "sha256: an oid knows its size, and a SHA-256 one isn't a SHA-1 one");
    }
    check(is_empty_tree(k_empty_tree_sha1) && is_empty_tree(k_empty_tree_sha256) &&
              empty_tree(true) == k_empty_tree_sha256 && empty_tree(false) == k_empty_tree_sha1,
          "sha256: each format's empty tree");

    const std::string dir = root + "/sha256";
    const std::string g = "git -C '" + dir + "' ";
    sh("git init -q --object-format=sha256 -b main '" + dir + "' && " + g +
       "config user.name Tester && " + g + "config user.email t@example.com");
    sh("printf 'a\\nb\\n' > '" + dir + "/f.txt' && " + g + "add -A && " + g + "commit -qm one");
    sh("printf 'a\\nc\\n' > '" + dir + "/f.txt' && " + g + "commit -qam two && " + g +
       "tag -a -m 'A tag' v1 && " + g + "branch -q side HEAD~1");
    check(git_out(dir, {"rev-parse", "--show-object-format"}) == "sha256",
          "sha256: git made a SHA-256 repository");
    auto r = repo::open(dir);
    if (!libgit2_sha256)
    {
        // A libgit2 without SHA-256 can't read it: say so, not libgit2's words.
        check(!r && r.error().find("SHA-256") != std::string::npos && !repo_is_sha256(dir),
              "sha256: without libgit2's SHA-256, a clear refusal");
        return;
    }
    check(repo_is_sha256(dir) && !repo_is_sha256(root + "/parity-dialogs"),
          "sha256: the repository's format, opened on its own");
    check(r.has_value(), "sha256: the repository opens");
    if (!r) return;
    check(r->sha256(), "sha256: repo::sha256");
    const std::string head = git_out(dir, {"rev-parse", "HEAD"});
    check(head.size() == 64 && r->head_id() && r->head_id()->sha256() &&
              r->head_id()->hex() == head,
          "sha256: HEAD's whole id");
    check(r->resolve("HEAD~1") &&
              r->resolve("HEAD~1")->hex() == git_out(dir, {"rev-parse", "HEAD~1"}),
          "sha256: rev-parse");
    check(r->short_id(*r->head_id()) == git_out(dir, {"log", "-1", "--format=%h"}),
          "sha256: the short id, as %h");

    const ref_map refs = r->refs(), by_git = r->refs_by_git();
    auto labelled = [&](const ref_map& m, const std::string& rev, const std::string& name)
    {
        auto it = m.find(*r->resolve(rev));
        return it != m.end() &&
               std::ranges::any_of(it->second, [&](const ref& x) { return x.full_name == name; });
    };
    check(labelled(refs, "HEAD", "refs/heads/main") && labelled(refs, "HEAD", "refs/tags/v1") &&
              labelled(refs, "HEAD~1", "refs/heads/side"),
          "sha256: refs label their commits");
    check(labelled(by_git, "HEAD", "refs/heads/main") && labelled(by_git, "HEAD", "refs/tags/v1") &&
              labelled(by_git, "HEAD~1", "refs/heads/side"),
          "sha256: refs through git for-each-ref");

    std::vector<std::string> walked;
    auto walk = [&](walk_options o)
    {
        walked.clear();
        return r->walk(o,
                       [&](commit&& c)
                       {
                           walked.push_back(c.id.hex());
                           return true;
                       });
    };
    check(walk({}) && walked.size() == 2 && walked[0] == head &&
              walked[1] == git_out(dir, {"rev-parse", "HEAD~1"}),
          "sha256: the history");
    check(walk({.paths = {"f.txt"}, .follow = true}) && walked.size() == 2 && walked[0] == head,
          "sha256: a file's history, through git log");

    std::vector<file_change> changed;
    auto collect =
        repo::change_steps{.listed = [&](const std::vector<file_change>& c) { changed = c; }};
    check(r->changes(*r->head_id(), collect) && changed.size() == 1 && changed[0].path == "f.txt" &&
              changed[0].status == 'M',
          "sha256: a commit's changes");
    changed.clear();
    check(r->changes_between(empty_tree(true), head, collect) && changed.size() == 1 &&
              changed[0].status == 'A',
          "sha256: changes from the empty tree");

    const auto blamed = parse_blame(git_out(dir, {"blame", "--porcelain", "--", "f.txt"}) + "\n");
    check(blamed.size() == 2 && blamed[0].commit &&
              blamed[0].commit->hash == git_out(dir, {"rev-parse", "HEAD~1"}) && blamed[1].commit &&
              blamed[1].commit->hash == head,
          "sha256: blame's 64-digit headers");
}

int main(int argc, char** argv)
{
    if (argc == 5 && std::string_view(argv[1]) == "--settings-child") return settings_child(argv);
    if (const int child = tortilla::test::azure_credential_child(argc, argv); child >= 0) return child;
    if (argc < 2)
    {
        std::fprintf(stderr, "usage: %s <empty scratch dir>\n", argv[0]);
        return 2;
    }
    // The settings the tests read and write: their own, never the user's.
    tortilla::settings::get().use_file(rap::sys::path_from_utf8(argv[1]) / "tortilla-settings");

    // Settings read on workers (the forge accounts, sync's choices) while
    // the UI thread writes them: each read whole, never torn or half-made.
    {
        auto& st = tortilla::settings::get();
        const std::string a(200, 'a'), b(300, 'b');
        std::atomic<bool> stop{false};
        std::atomic<int> torn{0};
        std::vector<std::thread> readers;
        for (int t = 0; t < 4; ++t)
            readers.emplace_back(
                [&]
                {
                    while (!stop)
                    {
                        const std::string v = st.value("test.race");
                        if (!v.empty() && v != a && v != b) ++torn;
                        for (const std::string& e : st.history("test.list"))
                            if (e.empty()) ++torn;
                        (void)tortilla::saved_accounts();
                    }
                });
        for (int i = 0; i < 300; ++i)
        {
            st.set("test.race", i % 2 ? a : b);
            st.set("test.key" + std::to_string(i % 20), std::to_string(i));
            if (i % 3 == 0) st.remove("test.race");
            st.add_to_history("test.list", std::to_string(i), 5);
        }
        stop = true;
        for (std::thread& t : readers) t.join();
        check(torn == 0 && st.history("test.list").size() == 5 &&
                  st.history("test.list").front() == "299",
              "settings: read on workers while written");
        for (int i = 0; i < 20; ++i) st.remove("test.key" + std::to_string(i));
        st.remove("test.race");
        st.remove("test.list");
    }
    settings_across_processes(argv[1]);
    tortilla::settings::get().use_file(rap::sys::path_from_utf8(argv[1]) / "tortilla-settings");

    // Several branches started from github/master all track it: its label
    // shows once, after the branch of its own name, not after each of them.
    {
        using tortilla::ref, tortilla::ref_kind;
        auto local = [](std::string n, std::string up)
        {
            return ref{.name = n,
                       .full_name = "refs/heads/" + n,
                       .kind = ref_kind::local_branch,
                       .upstream = std::move(up)};
        };
        const std::string up = "refs/remotes/github/master";
        const std::vector<ref> refs{
            local("bss", up),
            ref{.name = "github/master", .full_name = up, .kind = ref_kind::remote_branch},
            local("light", up), local("master", up), local("print", up)};
        null_painter p;
        std::vector<tortilla::label_box> boxes;
        tortilla::paint_ref_labels(p, refs, 0, 20, {}, &boxes, {}, {});
        std::vector<std::string> names;
        for (const auto& b : boxes) names.push_back(b.ref.name);
        check(names == std::vector<std::string>{"bss", "light", "master", "github/master", "print"},
              "a shared upstream's label: once, after the branch of its name");
    }

    // FIPS 180-4's examples, and a message over one block's padding room.
    check(tortilla::sha256_hex("") ==
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "sha256 of nothing");
    check(tortilla::sha256_hex("abc") ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "sha256 of abc");
    check(tortilla::sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
          "sha256 of 448 bits");

    // A revision's files in the temporary folder keep their folders: two
    // config.h from one commit don't overwrite each other.
    {
        namespace fs = std::filesystem;
        const fs::path root = tortilla::tortilla_temp_dir();
        const std::string hash = "0123456789abcdef0123456789abcdef01234567";
        const fs::path dir = tortilla::revision_temp_dir();
        const fs::path a = tortilla::revision_temp_path(dir, hash, "src/config.h");
        const fs::path b = tortilla::revision_temp_path(dir, hash, "tests/config.h");
        check(!root.empty() && !dir.empty() && dir.parent_path() == root &&
                  a == dir / "01234567" / "src" / "config.h" &&
                  b == dir / "01234567" / "tests" / "config.h",
              "revision temp path: <temp>/tortilla/<its folder>/<hash>/<repo path>");
        check(tortilla::revision_temp_path(dir, "origin/main", "a.txt") ==
                      dir / "origin_main" / "a.txt" &&
                  tortilla::revision_temp_path({}, hash, "a.txt").empty(),
              "revision temp path: a ref name is one folder; none without a folder");
        // A name that could land anywhere else is refused, not trimmed into
        // another file's name.
        check(tortilla::revision_temp_path(dir, hash, "../x/./y").empty() &&
                  tortilla::revision_temp_path(dir, hash, "x/../../y").empty() &&
                  tortilla::revision_temp_path(dir, hash, "/etc/y").empty() &&
                  tortilla::revision_temp_path(dir, hash, "a//b").empty() &&
                  tortilla::revision_temp_path(dir, hash, "").empty(),
              "revision temp path: none for a name outside the revision's folder");
#ifdef _WIN32
        // Legal in a git tree, a drive and a root here: once it replaced the
        // whole temporary folder.
        check(tortilla::revision_temp_path(dir, "deadbeef", "C:\\audit-escape.txt").empty() &&
                  tortilla::revision_temp_path(dir, "deadbeef", "C:audit.txt").empty() &&
                  tortilla::revision_temp_path(dir, "deadbeef", "a\\..\\..\\x.txt").empty() &&
                  tortilla::revision_temp_path(dir, "deadbeef", "a.txt:stream").empty() &&
                  tortilla::revision_temp_path(dir, "deadbeef", "sub/nul.txt").empty(),
              "revision temp path: no drive, \\, stream or device name on Windows");
#endif
        // The rules themselves, either system's, wherever the tests run.
        using tortilla::entry_path;
        using tortilla::path_rules;
        const auto win = path_rules::windows, posix = path_rules::posix;
        check(!entry_path("C:\\audit-escape.txt", win) && !entry_path("C:x", win) &&
                  !entry_path("\\\\server\\share\\x", win) && !entry_path("a\\b", win) &&
                  !entry_path("a.txt:s", win) && !entry_path("CON", win) &&
                  !entry_path("sub/Nul.txt", win) && !entry_path("com1.log", win) &&
                  !entry_path("lpt9", win) && !entry_path("a./b", win) && !entry_path("b ", win) &&
                  !entry_path("a*b", win) && !entry_path("a\x01", win),
              "entry path: Windows' drives, \\, streams, devices, dropped dots and spaces refused");
#ifndef _WIN32
        check(entry_path("C:\\x.txt", posix) == fs::path("C:\\x.txt") &&
                  entry_path("a:b/con", posix) == fs::path("a:b") / "con",
              "entry path: elsewhere \\, : and device names are just characters");
#endif
        for (const auto rules : {win, posix})
            check(!entry_path("", rules) && !entry_path("/x", rules) && !entry_path("..", rules) &&
                      !entry_path("a/../b", rules) && !entry_path("./a", rules) &&
                      !entry_path("a//b", rules) && !entry_path("a/.", rules) &&
                      entry_path("a/b.txt", rules) == fs::path("a") / "b.txt" &&
                      entry_path("a/b/", rules) == fs::path("a") / "b" &&
                      entry_path("console.txt", rules) == fs::path("console.txt"),
                  "entry path: roots, .., . and empty parts refused, a folder's / kept");

        // Writing a revision's file follows no link already in the
        // temporary tree: one planted there can't send it elsewhere.
        {
            const fs::path victim = fs::path(rap::sys::path_from_utf8(argv[1])) / "victim";
            fs::create_directories(victim);
            std::error_code lec;
            fs::create_directories(root / "feedface", lec);
            fs::create_directory_symlink(victim, root / "feedface" / "dir", lec);
            fs::create_symlink(victim / "file.txt", root / "feedface" / "file.txt", lec);
            if (!lec)
            {
                check(!tortilla::write_temp_file(root / "feedface" / "dir" / "f.txt", "x") &&
                          !fs::exists(victim / "f.txt"),
                      "temp file: not written through a linked folder");
                check(tortilla::write_temp_file(root / "feedface" / "file.txt", "x") &&
                          !fs::exists(victim / "file.txt") &&
                          !fs::is_symlink(fs::symlink_status(root / "feedface" / "file.txt")),
                      "temp file: a link where it goes is replaced, its target untouched");
            }
            else
                std::printf("skip symbolic links: %s\n", lec.message().c_str());
            check(!tortilla::write_temp_file(
                      fs::path(rap::sys::path_from_utf8(argv[1])) / "out.txt", "x") &&
                      !tortilla::write_temp_file(root / ".." / "tortilla-escape-test.txt", "x") &&
                      !fs::exists(fs::path(rap::sys::path_from_utf8(argv[1])) / "out.txt"),
                  "temp file: nowhere outside the temporary folder");
            fs::remove_all(root / "feedface", lec);
        }
        check(tortilla::write_temp_file(a, "one") && tortilla::write_temp_file(b, "two"),
              "revision temp files written, folders made");
        auto read = [](const fs::path& p)
        {
            std::ifstream in(p, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        check(read(a) == "one" && read(b) == "two", "same-named revision files kept apart");
        std::error_code ec;
        fs::remove_all(dir, ec);

        // Each viewer (an Open here, from the repository browser or the
        // changed files) has a folder of its own: the same revision's file
        // opened twice is two files, the second never rewriting the first.
        {
            const fs::path one = tortilla::write_revision_file(hash, "src/a.txt", "one");
            const fs::path two = tortilla::write_revision_file(hash, "src/a.txt", "two");
            const fs::path one_dir = one.parent_path().parent_path().parent_path(),
                           two_dir = two.parent_path().parent_path().parent_path();
            check(!one.empty() && !two.empty() && one != two && one_dir != two_dir &&
                      one_dir.parent_path() == root &&
                      one == one_dir / "01234567" / "src" / "a.txt" && read(one) == "one" &&
                      read(two) == "two",
                  "revision file: each Open its own folder, the file keeping its name");
            check(tortilla::write_revision_file(hash, "../x", "x").empty(),
                  "revision file: none for a name outside its folder");
            fs::remove_all(one_dir, ec);
            fs::remove_all(two_dir, ec);
        }

        // Folders left by a crash (or by a program a file was opened in) go
        // at startup once a day old; a fresh one, and anything not named as
        // ours, stays.
        {
            const fs::path stale = tortilla::revision_temp_dir();
            const fs::path fresh = tortilla::revision_temp_dir();
            const fs::path other = root / "rev-not-ours";
            fs::create_directories(other, ec);
            tortilla::write_temp_file(stale / "01234567" / "a.txt", "x");
            const auto old = fs::file_time_type::clock::now() - std::chrono::hours(48);
            fs::last_write_time(stale, old, ec);
            fs::last_write_time(other, old, ec);
            // Held and as old: a comparison whose tool is still open, which
            // another Tortilla's startup mustn't take from it. And one whose
            // owner crashed: its lock left, no one holding it.
            auto lock_of = [](fs::path p) { return p += ".lock"; };
            auto live = std::make_unique<tortilla::temp_dir>(tortilla::revision_dir_prefix);
            const fs::path live_dir = live->path();
            const fs::path abandoned_dir = tortilla::revision_temp_dir();
            std::ofstream(lock_of(abandoned_dir)).put('x');  // as a crash leaves it: unheld
            tortilla::write_temp_file(live_dir / "01234567" / "a.txt", "x");
            tortilla::write_temp_file(abandoned_dir / "01234567" / "a.txt", "x");
            fs::last_write_time(live_dir, old, ec);
            fs::last_write_time(abandoned_dir, old, ec);
            check(!live_dir.empty() && fs::exists(lock_of(live_dir)) &&
                      fs::exists(lock_of(abandoned_dir)),
                  "temp dir: held by a lock beside it");
            tortilla::sweep_temp_dirs();
            check(!stale.empty() && !fs::exists(stale) && fs::is_directory(fresh) &&
                      fs::is_directory(other),
                  "temp sweep: a day-old revision folder removed, others kept");
            check(fs::exists(live_dir / "01234567" / "a.txt") && fs::exists(lock_of(live_dir)),
                  "temp sweep: a day-old folder still held (a tool open) kept");
            check(!fs::exists(abandoned_dir) && !fs::exists(lock_of(abandoned_dir)),
                  "temp sweep: as old, its owner gone (lock unheld): removed, its lock too");
            live.reset();
            check(!fs::exists(live_dir) && !fs::exists(lock_of(live_dir)),
                  "temp dir: its folder and lock gone with its owner");
            fs::remove_all(fresh, ec);
            fs::remove_all(other, ec);
        }

        // A lock that can't be taken (no descriptors left): no folder at
        // all, rather than one a sweep could take from its user.
        {
            auto ours = [&]
            {
                std::set<fs::path> found;
                for (const auto& e : fs::directory_iterator(root, ec))
                    if (e.path().filename().string().starts_with("rev-")) found.insert(e.path());
                return found;
            };
            const std::set<fs::path> before = ours();
            tortilla::temp_dir::fail_locks_for_tests(true);
            fs::path unlocked;
            {
                tortilla::temp_dir d(tortilla::revision_dir_prefix);
                unlocked = d.path();
            }
            const std::set<fs::path> during = ours();
            tortilla::temp_dir::fail_locks_for_tests(false);
            check(unlocked.empty() && during == before,
                  "temp dir: none, no folder left, when its lock can't be taken");
            tortilla::temp_dir after(tortilla::revision_dir_prefix);
            check(!after.path().empty(), "temp dir: made again once locks work");
        }

        // Two names asked for at once are two files.
        check(tortilla::unique_temp_path("x", ".txt") != tortilla::unique_temp_path("x", ".txt"),
              "unique temp paths differ");

        // A scratch folder of its own, made new, and gone with its owner
        // (Review Patch's previews): whatever was written in it too.
        {
            fs::path kept;
            {
                tortilla::temp_dir one("scratch-test"), two("scratch-test");
                kept = one.path();
                check(!one.path().empty() && one.path() != two.path() &&
                          fs::is_directory(one.path()) && fs::is_empty(one.path()) &&
                          one.path().parent_path() == root,
                      "temp dir: a new, empty folder of its own in the temporary folder");
                fs::create_directories(one.path() / "sub");
                tortilla::write_temp_file(one.path() / "sub" / "f.txt", "x");
            }
            check(!kept.empty() && !fs::exists(kept), "temp dir: removed with its owner");
        }

        // A pathspec file holds the paths NUL-separated, git reads them back
        // (names with spaces and outside ASCII too), and it goes with the
        // last copy.
        const std::vector<std::string> names{"plain.txt", "with space.txt", "caf\xc3\xa9.txt",
                                             "\xe6\x97\xa5\xe6\x9c\xac/\xe8\xaa\x9e.txt"};
        fs::path list_path;
        {
            auto list = tortilla::pathspec_file::write(names);
            check(list != nullptr, "pathspec file written");
            if (list)
            {
                list_path = list->path();
                std::string joined;
                for (const std::string& n : names) joined += n + '\0';
                check(read(list_path) == joined, "pathspec file: the paths, NUL-separated");
                const std::string repo = std::string(argv[1]) + "/pathspec";
                sh("git init -q -b main '" + repo + "' && mkdir -p '" + repo +
                   "/\xe6\x97\xa5\xe6\x9c\xac'");
                for (const std::string& n : names) sh("echo x > '" + repo + "/" + n + "'");
                sh("echo x > '" + repo + "/other.txt'");
                std::vector<std::string> add{"add", "-f"};
                for (std::string& arg : list->arguments()) add.push_back(std::move(arg));
                check(tortilla::run_git(repo, add).ok(), "git add --pathspec-from-file");
                const tortilla::git_result staged = tortilla::run_git(
                    repo, {"-c", "core.quotepath=false", "diff", "--cached", "--name-only", "-z"},
                    tortilla::git_output::stdout_only);
                std::vector<std::string> got;
                for (size_t at = 0; at < staged.output.size();)
                {
                    size_t end = staged.output.find('\0', at);
                    if (end == std::string::npos) end = staged.output.size();
                    got.push_back(staged.output.substr(at, end - at));
                    at = end + 1;
                }
                std::vector<std::string> want = names;
                std::ranges::sort(want);
                std::ranges::sort(got);
                check(got == want, "pathspec file: git staged exactly those paths");
            }
        }
        check(!list_path.empty() && !fs::exists(list_path),
              "pathspec file removed with its last copy");

        // Repository-relative paths: '/', "" for the top, none outside, and
        // names beyond ASCII as UTF-8 (never the code page).
        const std::string wt = std::string(argv[1]) + "/relative";
        sh("mkdir -p '" + wt + "/sub/\xc3\xa9t\xc3\xa9' && touch '" + wt +
           "/sub/\xc3\xa9t\xc3\xa9/\xe6\x97\xa5.txt'");
        check(tortilla::repo_relative(wt, wt) == std::string(), "repo relative: the top is \"\"");
        check(tortilla::repo_relative(wt, wt + "/sub/") == std::string("sub"),
              "repo relative: no trailing slash");
        check(tortilla::repo_relative(wt, wt + "/sub/\xc3\xa9t\xc3\xa9/\xe6\x97\xa5.txt") ==
                  std::string("sub/\xc3\xa9t\xc3\xa9/\xe6\x97\xa5.txt"),
              "repo relative: non-ASCII names kept as UTF-8");
        check(tortilla::repo_relative(wt, wt + "/sub/../sub/x") == std::string("sub/x"),
              "repo relative: .. resolved");
        check(!tortilla::repo_relative(wt, std::string(argv[1])).has_value() &&
                  !tortilla::repo_relative(wt, wt + "/../elsewhere").has_value(),
              "repo relative: outside the working tree is none");

        // A selected link is the link, wherever it points (or doesn't): its
        // folders are resolved, never the entry itself. Skipped where the
        // system won't make links (Windows without the privilege).
        const std::string lt = std::string(argv[1]) + "/links";
        sh("git init -q -b main '" + lt + "' && git -C '" + lt +
           "' config core.autocrlf false && mkdir -p '" + lt + "/sub' && echo t > '" + lt +
           "/target.txt' && echo x > '" + lt + "/sub/x.txt' && echo o > '" + argv[1] +
           "/outside.txt'");
        std::error_code lec;
        const fs::path lp = rap::sys::path_from_utf8(lt);
        fs::create_symlink("target.txt", lp / "link.txt", lec);
        if (!lec)
        {
            fs::create_symlink(fs::path(rap::sys::path_from_utf8(argv[1])) / "outside.txt",
                               lp / "ext.txt", lec);
            fs::create_symlink("nowhere.txt", lp / "dangling.txt", lec);
            fs::create_directory_symlink("sub", lp / "dirlink", lec);
            fs::create_directory_symlink(".", lp / "self", lec);
            fs::create_directory_symlink(lp, fs::path(rap::sys::path_from_utf8(argv[1])) / "alias",
                                         lec);
            const std::string alias = std::string(argv[1]) + "/alias";
            check(!lec && tortilla::repo_relative(lt, lt + "/link.txt") == std::string("link.txt"),
                  "repo relative: a link to a file is the link, not its target");
            check(tortilla::repo_relative(lt, lt + "/ext.txt") == std::string("ext.txt") &&
                      tortilla::repo_relative(lt, lt + "/dangling.txt") ==
                          std::string("dangling.txt"),
                  "repo relative: links outside and to nothing are the links");
            check(tortilla::repo_relative(lt, lt + "/dirlink") == std::string("dirlink") &&
                      tortilla::repo_relative(lt, lt + "/dirlink/") == std::string("dirlink") &&
                      tortilla::repo_relative(lt, lt + "/self") == std::string("self"),
                  "repo relative: a link to a folder is the link");
            check(tortilla::repo_relative(lt, lt + "/dirlink/x.txt") == std::string("sub/x.txt"),
                  "repo relative: through a linked folder, the file it reaches");
            check(tortilla::repo_relative(lt, alias) == std::string() &&
                      tortilla::repo_relative(lt, alias + "/sub/x.txt") ==
                          std::string("sub/x.txt") &&
                      tortilla::repo_relative(alias, lt + "/link.txt") == std::string("link.txt"),
                  "repo relative: the working tree by another name");

            // Remove's git half (git rm --cached, keep local) on the
            // selected link: the link leaves the index, its target stays.
            const std::string g = "git -C '" + lt + "' -c user.name=Ada -c user.email=ada@x ";
            sh(g + "add target.txt link.txt sub && " + g + "commit -qm links");
            const auto rel = tortilla::repo_relative(lt, lt + "/link.txt");
            tortilla::run_git(
                lt, tortilla::literal_paths({"rm", "-r", "-q", "--cached", "--ignore-unmatch", "--",
                                             rel.value_or("link.txt")}));
            check(tortilla::run_git(lt, {"ls-files"}, tortilla::git_output::stdout_only).output ==
                          "sub/x.txt\ntarget.txt\n" &&
                      read_bytes(lt + "/target.txt") == "t\n" &&
                      fs::is_symlink(fs::symlink_status(lp / "link.txt")),
                  "repo relative: Remove (keep local) stops tracking the link, not its target");
        }
        else
            std::printf("skip symbolic links: %s\n", lec.message().c_str());
    }

    // trimmed() takes strings and views alike.
    {
        const std::string s = " \t a b \r\n";
        const std::string_view v = s;
        check(tortilla::trimmed(s) == "a b" && tortilla::trimmed(v) == "a b" &&
                  tortilla::trimmed("   ") == "" && tortilla::trimmed("") == "" &&
                  tortilla::trimmed_view(v).data() == s.data() + 3,
              "trimmed: strings and views, all white space, a view of the original");
        check(tortilla::ascii_lower("AbC-\xc3\x89") == "abc-\xc3\x89",
              "ascii_lower keeps non-ASCII bytes");
        std::string r = "%base %bname %base";
        tortilla::replace_all(r, "%base", "%base%base");
        check(r == "%base%base %bname %base%base", "replace_all doesn't rescan what it put in");
    }

    // A checkbox clicked (or Space) in Browse References or the Commit
    // list: the selection takes the row's new state, from that row alone;
    // outside the selection, the row alone changes.
    {
        const auto in = tortilla::box_clicked({1, 3, 4}, 3, false);
        check(in.rows == std::vector<size_t>{1, 3, 4} && in.on,
              "box in the selection: all of it, checked");
        const auto mixed = tortilla::box_clicked({1, 3, 4}, 4, true);
        check(mixed.rows == std::vector<size_t>{1, 3, 4} && !mixed.on,
              "box in a mixed selection: the clicked row's state decides (cleared)");
        const auto out = tortilla::box_clicked({1, 3}, 2, false);
        check(out.rows == std::vector<size_t>{2} && out.on,
              "box outside the selection: that row alone");
        const auto none = tortilla::box_clicked({}, 0, true);
        check(none.rows == std::vector<size_t>{0} && !none.on,
              "box with nothing selected: that row");
    }

    // The log's and Browse References' search syntax.
    {
        using tortilla::search_term;
        const auto q = tortilla::parse_search_query(R"(  !fix -"wip ""x""" +ok "open)");
        check(q.invert && q.terms == std::vector<search_term>{{"fix", false},
                                                              {"wip \"x\"", true},
                                                              {"ok", false},
                                                              {"open", false}},
              "search query: !, -, +, quoted phrases, doubled quotes, an unclosed quote");
        check(tortilla::parse_search_query("   ").terms.empty() &&
                  !tortilla::parse_search_query("a!").invert,
              "search query: blank, and ! only leading");
        check(tortilla::ref_filter_matches("main -old", "refs/heads/Main") &&
                  !tortilla::ref_filter_matches("main -old", "refs/heads/main-old") &&
                  tortilla::ref_filter_matches("!feature", "refs/heads/main"),
              "ref filter: through the shared parser");
    }

    // URL histories: newest first, no repeats, the newest kept.
    {
        check(tortilla::history_entries("a\t\tb\t") == std::vector<std::string>{"a", "b"},
              "history: entries, empty ones skipped");
        check(tortilla::history_with("a\tb\tc", "b", 25) == "b\ta\tc",
              "history: a repeat moves to the front");
        check(tortilla::history_with("a\tb\tc", "d", 3) == "d\ta\tb",
              "history: the oldest dropped");
        check(tortilla::history_with("", "x", 25) == "x", "history: the first entry");
        // Appearance's stored values, both ways.
        check(tortilla::appearance_from("") == rap::color_scheme::system &&
                  tortilla::appearance_from("light") == rap::color_scheme::light &&
                  tortilla::appearance_from("dark") == rap::color_scheme::dark &&
                  tortilla::appearance_from("purple") == rap::color_scheme::system,
              "appearance: stored values read");
        check(tortilla::appearance_value(rap::color_scheme::dark) == "dark" &&
                  tortilla::appearance_value(rap::color_scheme::light) == "light" &&
                  tortilla::appearance_value(rap::color_scheme::system).empty(),
              "appearance: values stored");
    }
    check(tortilla::sha256_hex(std::string(1000, 'a')) ==
              "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3",
          "sha256 of 1000 bytes");

    // JSON, as the forges answer.
    {
        using tortilla::json::value;
        const std::string reply = R"( {"login": "ada", "id": 42, "admin": false, "name": null,
            "bio": "tab\there \"q\" \u00e9 \ud83c\udf2e", "list": [1, [2, {"x": "]"}], "three"],
            "esc\u0061ped": 7, "neg": -3.5e2, "empty": {}, "none": []} )";
        const auto j = tortilla::json::parse(reply);
        check(j && j->kind() == value::type::object, "json: an object parses");
        check(j && (*j)["login"].str() == "ada" && (*j)["login"].str_is("ada"),
              "json: a string member");
        check(j && (*j)["id"].integer() == 42 && !(*j)["neg"].integer(),
              "json: integers, and a non-integer");
        check(j && !(*j)["admin"].boolean(true) && (*j)["name"].is_null() && (*j)["name"],
              "json: false and null");
        check(j && !(*j)["nothing"] && (*j)["nothing"].str("x") == "x", "json: a missing member");
        check(j && (*j)["bio"].str() == "tab\there \"q\" \xc3\xa9 \xf0\x9f\x8c\xae",
              "json: escapes and a surrogate pair to UTF-8");
        check(j && (*j)["list"][1][1]["x"].str() == "]" && (*j)["list"][2].str() == "three" &&
                  !(*j)["list"][3],
              "json: nested arrays, a bracket in a string");
        check(j && (*j)["escaped"].integer() == 7, "json: an escaped key");
        int n = 0;
        if (j)
            for (value e : (*j)["list"].elements()) n += e ? 1 : 0;
        int members = 0;
        if (j)
            for (auto [key, v] : j->members()) members += !key.empty() && v ? 1 : 0;
        check(n == 3 && members == 10, "json: elements and members in order");
        check(j && (*j)["empty"].members().begin() == (*j)["empty"].members().end() &&
                  (*j)["none"].elements().begin() == (*j)["none"].elements().end(),
              "json: empty object and array");
        bool bad = false;
        for (const char* text : {"", "{", "{\"a\":}", "[1,]", "{\"a\" 1}", "\"\\x\"", "01", "1.",
                                 "tru", "[1] 2", "\"a\nb\"", "{\"a\":1,}"})
            bad |= tortilla::json::parse(text).has_value();
        check(!bad, "json: malformed text refused");
        check(tortilla::json::parse(std::string(300, '[') + std::string(300, ']')) == std::nullopt,
              "json: nesting too deep refused");
        check(tortilla::json::quoted("a\"b\\c\nd\x01") == R"("a\"b\\c\nd\u0001")", "json: quoting");
        // parse() views the text: it must outlive the value.
        const std::string text = tortilla::json::quoted("x\ty\"\x1f");
        const auto round = tortilla::json::parse(text);
        check(round && round->str() == "x\ty\"\x1f", "json: quoted reads back");
    }

    // A remote's URL to its account, by host.
    {
        using tortilla::forge_account;
        using tortilla::forge_kind;
        const std::vector<forge_account> accounts{
            {.kind = forge_kind::github, .host = "github.com", .login = "ada"},
            {.kind = forge_kind::gitea, .host = "git.example.org:3000", .login = "bob"}};
        auto login = [&](std::string_view url)
        {
            const auto a = tortilla::account_for_url(url, accounts);
            return a ? a->login : std::string("-");
        };
        check(login("https://github.com/x/y.git") == "ada" &&
                  login("git@github.com:x/y.git") == "ada" &&
                  login("ssh://git@GitHub.com/x/y") == "ada" &&
                  login("https://ada:tok@github.com:443/x") == "ada",
              "forge: https, scp-style and ssh URLs find the account");
        check(login("https://git.example.org:3000/x/y") == "bob" &&
                  login("https://GIT.example.org:3000/x/y") == "bob",
              "forge: a host with a port, by its name and port");
        // An ssh remote's port is ssh's: its forge is the web's default port,
        // so not the account at :3000.
        check(login("ssh://git@git.example.org:2222/x/y") == "-" &&
                  tortilla::repo_of_url("ssh://git@git.example.org:2222/x/y")->host ==
                      "git.example.org",
              "forge: an ssh port isn't the web's");
        check(login("https://gitlab.com/x/y") == "-" && login("/srv/repo.git") == "-",
              "forge: no account for another host or a path");
        // A sign-in is for its web origin: forge.example (port 443) isn't
        // forge.example:8443, a different server; its token never goes there.
        {
            const std::vector<forge_account> on_443{
                {.kind = forge_kind::gitea, .host = "forge.example", .login = "ada"}};
            const std::vector<forge_account> said_443{
                {.kind = forge_kind::gitea, .host = "Forge.Example:443", .login = "ada"}};
            check(!tortilla::account_for_url("https://forge.example:8443/o/r.git", on_443) &&
                      !tortilla::account_for_url("https://forge.example:8443/o/r.git", said_443),
                  "forge: an account on :443 isn't one on :8443");
            check(tortilla::account_for_url("https://forge.example:443/o/r.git", on_443) &&
                      tortilla::account_for_url("https://forge.example/o/r.git", said_443) &&
                      tortilla::account_for_url("git@forge.example:o/r.git", said_443) &&
                      tortilla::web_origin("forge.example") ==
                          tortilla::web_origin("FORGE.example:443") &&
                      tortilla::web_origin("forge.example") !=
                          tortilla::web_origin("forge.example:8443"),
                  "forge: the default port and :443 are one origin");
            // Origins are rapport's (rap::sys::url_origin): a host that
            // isn't one has none, and matches no account, not even another
            // like it.
            {
                const std::vector<forge_account> odd{
                    {.kind = forge_kind::gitea, .host = "bad host", .login = "ada"},
                    {.kind = forge_kind::gitea, .host = "a..b", .login = "ada"}};
                check(tortilla::web_origin("bad host").empty() &&
                          tortilla::web_origin("a..b").empty() &&
                          tortilla::web_origin("forge.example.") ==
                              tortilla::web_origin("forge.example") &&
                          tortilla::web_origin("[::1]:8443") == "https://[::1]:8443" &&
                          !tortilla::account_for_url("https://a..b/o/r.git", odd) &&
                          !tortilla::account_for_url("git@a..b:o/r.git", odd),
                      "forge: a host that isn't one has no origin and no account");
            }
            // The request gate, with the network faked: the sentinel token,
            // given for forge.example, goes there and nowhere else.
            namespace fd = tortilla::forge_detail;
            std::vector<std::pair<std::string, bool>> asked;  // url, with the token
            fd::set_transport(
                [&](std::string_view, const std::string& url, std::string_view,
                    const rap::sys::http_options& o)
                {
                    bool token = false;
                    for (const auto& [name, value] : o.headers)
                        token |= value.find("AUDIT-SENTINEL") != std::string::npos;
                    asked.emplace_back(url, token);
                    return rap::sys::http_response{.status = 200, .body = "[]"};
                });
            fd::bind_token("AUDIT-SENTINEL", "forge.example");
            const auto there = tortilla::repo_of_url("https://forge.example:8443/o/r.git");
            const auto reply = tortilla::open_pull_requests(forge_kind::gitea, *there,
                                                            "AUDIT-SENTINEL", true, true);
            check(asked.empty() && !reply, "forge: a token isn't sent to another port");
            asked.clear();
            const auto home = tortilla::repo_of_url("https://forge.example:443/o/r.git");
            tortilla::open_pull_requests(forge_kind::gitea, *home, "AUDIT-SENTINEL", false, false);
            check(!asked.empty() &&
                      asked.front().first.starts_with("https://forge.example:443/api/v1/") &&
                      std::ranges::all_of(asked, [](const auto& a) { return a.second; }),
                  "forge: a token is sent to its own origin");
            asked.clear();
            tortilla::open_pull_requests(forge_kind::gitea, *home, "UNBOUND-TOKEN", false, false);
            check(asked.empty(), "forge: a token given for nowhere is sent nowhere");
            asked.clear();
            check(fd::token_allowed("AUDIT-SENTINEL", "https://forge.example/api/v1/x") &&
                      !fd::token_allowed("AUDIT-SENTINEL", "http://forge.example/api/v1/x") &&
                      !fd::token_allowed("AUDIT-SENTINEL", "https://forge.example.evil/x"),
                  "forge: the gate compares scheme, host and port");
            fd::bind_token("GH-SENTINEL", "github.com");
            check(fd::token_allowed("GH-SENTINEL", "https://api.github.com/graphql") &&
                      !fd::token_allowed("GH-SENTINEL", "https://uploads.github.com/x"),
                  "forge: github.com's token goes to its API host");
            fd::set_transport({});
        }
        check(tortilla::api_root(forge_kind::github, "github.com") == "https://api.github.com" &&
                  tortilla::api_root(forge_kind::github, "ghe.corp") == "https://ghe.corp/api/v3" &&
                  tortilla::api_root(forge_kind::gitlab, "gitlab.com") ==
                      "https://gitlab.com/api/v4" &&
                  tortilla::api_root(forge_kind::gitea, "codeberg.org") ==
                      "https://codeberg.org/api/v1",
              "forge: API roots");
        // API label shapes: GitHub/Gitea objects, GitLab names or details.
        {
            auto decode = [](std::string_view text)
            { return tortilla::forge_detail::decode_labels(*tortilla::json::parse(text)); };
            const auto github = decode(R"([{"name":"bug","color":"d73a4a"}])");
            const auto gitea = decode(R"([{"name":"ready","color":"#00FF11"}])");
            const auto gitlab = decode(R"(["frontend","needs review"])");
            const auto details = decode(R"([{"name":"area","color":"#abcdef"}])");
            const auto bad = decode(R"([{"name":"plain","color":"oops"},{"name":""}])");
            check(github.size() == 1 && github[0].name == "bug" && github[0].color &&
                      github[0].color->r == 0xd7 && github[0].color->b == 0x4a,
                  "forge labels: GitHub colour");
            check(gitea.size() == 1 && gitea[0].color && gitea[0].color->g == 255,
                  "forge labels: Gitea colour");
            check(gitlab.size() == 2 && gitlab[1].name == "needs review" && !gitlab[0].color,
                  "forge labels: GitLab names");
            check(details.size() == 1 && details[0].color && details[0].color->r == 0xab,
                  "forge labels: GitLab details");
            check(bad.size() == 1 && !bad[0].color && decode("null").empty(),
                  "forge labels: absent or malformed colour and empty labels");
        }
        // A remote's repository on its forge.
        {
            using tortilla::forge_repo;
            const auto https = tortilla::repo_of_url("https://github.com/ada/engine.git");
            const auto scp = tortilla::repo_of_url("git@gitlab.com:group/sub/engine.git");
            const auto ssh = tortilla::repo_of_url("ssh://git@git.corp:2222/ada/engine/");
            check(https && *https == forge_repo{"github.com", "ada", "engine"} && scp &&
                      *scp == forge_repo{"gitlab.com", "group/sub", "engine"} && ssh &&
                      *ssh == forge_repo{"git.corp", "ada", "engine"} &&
                      !tortilla::repo_of_url("/srv/git/engine") &&
                      !tortilla::repo_of_url("https://github.com/engine"),
                  "forge: a remote's repository, owner and name");
        }
        // What the Remotes page says of a remote, and whether it offers Sign
        // in... (a button for a private repository, a link for a public one).
        {
            using namespace tortilla;
            using offer = remote_sign_in::offer;
            check(known_forge("github.com") == forge_kind::github &&
                      known_forge("GitLab.com") == forge_kind::gitlab &&
                      known_forge("codeberg.org") == forge_kind::gitea &&
                      !known_forge("git.example.org"),
                  "remote sign-in: the forges known by their host's name");
            const forge_account ada{
                .kind = forge_kind::github, .host = "github.com", .login = "ada"};
            const auto off = describe_remote(false, nullptr, repo_seen::unknown, false);
            check(off.summary.empty() && off.text.empty() && off.sign_in == offer::none &&
                      off.mark == check_state::none,
                  "remote sign-in: nothing said of a remote that isn't on a forge");
            const auto in = describe_remote(true, &ada, repo_seen::shown, false);
            const auto in_unknown = describe_remote(true, &ada, repo_seen::unknown, true);
            check(in.summary == "ada" && in.mark == check_state::success &&
                      in.sign_in == offer::none && in.text.find("ada") != std::string::npos &&
                      in_unknown.mark == check_state::success && in_unknown.sign_in == offer::none,
                  "remote sign-in: signed in is a tick and the account, nothing offered");
            const auto blind = describe_remote(true, &ada, repo_seen::hidden, false);
            check(blind.mark == check_state::failure && blind.sign_in == offer::link &&
                      blind.text.find("can't see") != std::string::npos,
                  "remote sign-in: an account that gets a 404 can't see it");
            const auto hidden = describe_remote(true, nullptr, repo_seen::hidden, false);
            const auto shown = describe_remote(true, nullptr, repo_seen::shown, false);
            const auto asking = describe_remote(true, nullptr, repo_seen::unknown, true);
            const auto unknown = describe_remote(true, nullptr, repo_seen::unknown, false);
            check(hidden.summary == "Private" && hidden.sign_in == offer::button &&
                      hidden.text.starts_with("Private:") && hidden.mark == check_state::none,
                  "remote sign-in: private (a 404 as anyone) is the button");
            check(shown.summary == "Public" && shown.sign_in == offer::link &&
                      shown.text.starts_with("Public:"),
                  "remote sign-in: public is a link");
            check(asking.sign_in == offer::button && unknown.sign_in == offer::button &&
                      asking.summary == "Not signed in" && asking.text != unknown.text,
                  "remote sign-in: not known yet, or no answer, is the button");
        }
        // Which branches are pull requests' heads: the head repository's
        // remote branch (a fork's through the fork's remote); never a local one.
        {
            using namespace tortilla;
            const forge_repo base{"github.com", "org", "engine"},
                fork{"github.com", "ada", "engine"};
            const std::vector<forge_remote> remotes{{.name = "upstream", .repo = base},
                                                    {.name = "origin", .repo = fork}};
            std::vector<open_pr> prs;
            prs.push_back(
                {.pr = {.number = 7, .head = fork, .head_branch = "fix"}, .into = remotes[0]});
            prs.push_back(
                {.pr = {.number = 8, .head = base, .head_branch = "feat/x"}, .into = remotes[0]});
            const auto heads = match_pull_requests(remotes, prs);
            check(heads.size() == 2 && heads.at("refs/remotes/origin/fix").pr.number == 7 &&
                      heads.at("refs/remotes/upstream/feat/x").pr.number == 8,
                  "forge: pull requests' head branches, remote ones only");
        }
        // A PR's local branch: the one whose upstream is its head on the head
        // repository's remote, not one merely at its commit; deleted after the
        // merge from the base, and kept when that would lose work.
        {
            using namespace tortilla;
            const std::string dir = std::string(argv[1]) + "/pr-local";
            const std::string g = "git -C '" + dir + "' -c user.name=Ada -c user.email=a@b ";
            sh("git init -q -b main '" + dir + "' && " + g + "config core.autocrlf false");
            sh("printf 'one\\n' > '" + dir + "/f' && " + g + "add f && " + g + "commit -qm one");
            sh(g + "remote add upstream https://github.com/org/engine.git && " + g +
               "remote add origin https://github.com/ada/engine.git");
            sh(g + "update-ref refs/remotes/upstream/main HEAD && " + g +
               "update-ref refs/remotes/upstream/fix HEAD && " + g +
               "update-ref refs/remotes/origin/fix HEAD");
            auto track = [&](const std::string& b, const std::string& remote,
                             const std::string& on)
            {
                sh(g + "branch -q --no-track " + b + " HEAD 2>/dev/null || true");
                sh(g + "config branch." + b + ".remote " + remote + " && " + g + "config branch." +
                   b + ".merge refs/heads/" + on);
            };
            track("main", "upstream", "main");
            sh(g + "branch -q --no-track same HEAD");  // the same commit, no upstream
            track("theirs", "upstream", "fix");
            track("mine", "origin", "fix");
            const forge_repo base{"github.com", "org", "engine"},
                fork{"github.com", "ada", "engine"};
            const std::vector<forge_remote> remotes{{.name = "upstream", .repo = base},
                                                    {.name = "origin", .repo = fork}};
            const open_pr from_fork{
                .pr = {.number = 7, .head = fork, .head_branch = "fix", .base_branch = "main"},
                .into = remotes[0]};
            const open_pr from_base{
                .pr = {.number = 8, .head = base, .head_branch = "fix", .base_branch = "main"},
                .into = remotes[0]};
            open_pr elsewhere = from_fork;
            elsewhere.pr.head_branch = "same";
            const auto mine = pr_local_branch_of(dir, remotes, from_fork);
            const auto theirs = pr_local_branch_of(dir, remotes, from_base);
            check(mine && mine->name == "mine" && !mine->unpushed && !mine->checked_out &&
                      theirs && theirs->name == "theirs" &&
                      !pr_local_branch_of(dir, remotes, elsewhere),
                  "forge: a PR's local branch tracks its head on the head repository's remote");
            sh(g + "checkout -q mine && printf 'two\\n' > '" + dir + "/f' && " + g +
               "commit -qam two");
            const auto ahead = pr_local_branch_of(dir, remotes, from_fork);
            check(ahead && ahead->unpushed && ahead->checked_out,
                  "forge: a PR's local branch with commits its upstream doesn't have");
            check(!delete_pr_local_branch(dir, remotes, from_fork).empty() &&
                      current_branch(dir) == "mine",
                  "forge: a PR's local branch with unpushed commits stays");
            sh(g + "reset -q --hard refs/remotes/origin/fix && printf 'dirty\\n' > '" + dir +
               "/f'");
            check(!delete_pr_local_branch(dir, remotes, from_fork).empty() &&
                      current_branch(dir) == "mine" &&
                      git_out(dir, {"status", "--porcelain"}) == " M f",
                  "forge: a PR's checked-out branch with uncommitted changes stays");
            sh(g + "checkout -q -- f");
            // The base a commit behind its upstream: fast-forwarded on the way.
            sh(g + "update-ref refs/remotes/upstream/main $(" + g +
               "commit-tree -p HEAD -m three HEAD^{tree})");
            check(delete_pr_local_branch(dir, remotes, from_fork).empty() &&
                      current_branch(dir) == "main" && !ref_exists(dir, "refs/heads/mine") &&
                      resolve(dir, "main") == resolve(dir, "refs/remotes/upstream/main") &&
                      ref_exists(dir, "refs/heads/theirs"),
                  "forge: a PR's checked-out branch deleted from its base, fast-forwarded");
        }
        // A commit's author is a PR's, as far as can be told without the forge.
        {
            using tortilla::author_is;
            const tortilla::forge_account me{.login = "TurkeyMan", .name = "Manu Evans"};
            check(author_is("TurkeyMan", "Manu Evans", "turkeyman@gmail.com", {}) &&
                      author_is("ada", "Ada L", "12345+Ada@users.noreply.github.com", {}) &&
                      author_is("ada", "ada", "a@example.org", {}) &&
                      author_is("TurkeyMan", " manu evans ", "manu@work.example", me),
                  "forge: a commit's author is the PR's author");
            check(!author_is("TurkeyMan", "Ada L", "ada@example.org", me) &&
                      !author_is("ada", "Manu Evans", "manu@work.example", me) &&
                      !author_is("", "", "", {}) && !author_is("ada", "", "ada", {}),
                  "forge: a commit's author isn't the PR's author");
        }
        // GitHub's noreply addresses name the account: its picture without the API.
        {
            using tortilla::noreply_avatar_url;
            check(noreply_avatar_url("12345+ada@users.noreply.github.com", 96) ==
                          "https://avatars.githubusercontent.com/u/12345?s=96" &&
                      noreply_avatar_url(" 49699333+dependabot[bot]@Users.NoReply.GitHub.com ",
                                         192) ==
                          "https://avatars.githubusercontent.com/u/49699333?s=192",
                  "avatars: a noreply address with an id, by the id");
            check(noreply_avatar_url("ada-l@users.noreply.github.com", 96) ==
                      "https://github.com/ada-l.png?size=96",
                  "avatars: an older noreply address, by the login");
            check(noreply_avatar_url("ada@example.com", 96).empty() &&
                      noreply_avatar_url("@users.noreply.github.com", 96).empty() &&
                      noreply_avatar_url("x1+@users.noreply.github.com", 96).empty() &&
                      noreply_avatar_url("a/b@users.noreply.github.com", 96).empty() &&
                      noreply_avatar_url("ada@users.noreply.github.com.evil", 96).empty() &&
                      noreply_avatar_url("ada@xusers.noreply.github.com", 96).empty(),
                  "avatars: anything else isn't one");
        }
        // Which remote leads, for asking a forge about an author: the newest
        // default branch, each host once.
        {
            using namespace tortilla;
            const std::string dir = std::string(argv[1]) + "/leading";
            const std::string g = "git -C '" + dir + "' -c user.name=Ada -c user.email=a@b ";
            sh("git init -q -b main '" + dir + "'");
            auto commit_at = [&](const std::string& when)
            { sh("GIT_COMMITTER_DATE='" + when + "' " + g + "commit -q --allow-empty -m x"); };
            commit_at("2020-01-01T00:00:00Z");
            sh(g + "update-ref refs/remotes/old/master HEAD");
            commit_at("2021-01-01T00:00:00Z");
            sh(g + "update-ref refs/remotes/upstream/trunk HEAD && " + g +
               "symbolic-ref refs/remotes/upstream/HEAD refs/remotes/upstream/trunk");
            sh(g + "update-ref refs/remotes/origin/master HEAD");  // main, below, comes first
            commit_at("2022-01-01T00:00:00Z");
            sh(g + "update-ref refs/remotes/lab/main HEAD");
            sh(g + "update-ref refs/remotes/fork/main HEAD");
            commit_at("2019-01-01T00:00:00Z");
            sh(g + "update-ref refs/remotes/origin/main HEAD");
            auto on = [](std::string name, std::string host)
            {
                return forge_remote{
                    .name = std::move(name), .repo = {.host = host}, .account = {.host = host}};
            };
            const auto led =
                leading_remotes(dir, {on("never", "github.com"), on("origin", "github.com"),
                                      on("old", "codeberg.org"), on("upstream", "github.com"),
                                      on("lab", "gitlab.com"), on("fork", "gitlab.com")});
            std::string names;
            for (const forge_remote& r : led) names += r.name + " ";
            check(names == "lab upstream old ",
                  "avatars: leading remotes, newest first, a host once");
        }
        // The forges' times, to seconds since 1970.
        check(tortilla::parse_iso_time("1970-01-01T00:00:00Z") == 0 &&
                  tortilla::parse_iso_time("2026-10-21T10:44:02Z") == 1792579442 &&
                  tortilla::parse_iso_time("2016-08-11T11:28:34.085Z") == 1470914914 &&
                  tortilla::parse_iso_time("2026-11-02T03:19:43+01:00") == 1793585983 &&
                  tortilla::parse_iso_time("2024-02-29T23:59:59-05:30") == 1709270999,
              "forge: ISO 8601 times, with fractions and offsets");
        check(!tortilla::parse_iso_time("") && !tortilla::parse_iso_time("null") &&
                  !tortilla::parse_iso_time("2026-10-21") &&
                  !tortilla::parse_iso_time("2026-13-01T00:00:00Z") &&
                  !tortilla::parse_iso_time("2026-10-21T10:44:02") &&
                  !tortilla::parse_iso_time("2026-10-21T10:44:02Zx"),
              "forge: not a time, 0");
        // What a PR's mark means, as its tooltip says.
        {
            using namespace tortilla;
            const std::int64_t t0 = 1'800'000'000;
            auto run = [&](std::string name, check_state s, std::int64_t start, std::int64_t end)
            {
                return check_run{.name = std::move(name),
                                 .state = s,
                                 .started_at = start ? t0 + start : 0,
                                 .completed_at = end ? t0 + end : 0};
            };
            pull_request passed{.number = 870, .base_branch = "master"};
            passed.checks = check_state::success;
            passed.runs = {run("build", check_state::success, 10, 300),
                           run("lint", check_state::success, 12, 382),
                           run("skipped", check_state::success, 50, 40)};
            check(pr_tooltip(passed, t0 + 999) ==
                      "#870 · Checks passed in 6 min 12 s · Can be merged",
                  "pr tooltip: passed, how long, can be merged");
            pull_request review = passed;
            review.number = 869;
            review.runs = {run("build", check_state::success, 0 + 1, 301)};
            review.blocked = true;
            review.blocks = {merge_block::review_required};
            check(pr_tooltip(review, t0 + 999) ==
                      "#869 · Checks passed in 5 min · Needs an approving review",
                  "pr tooltip: passed, but needs a review");
            pull_request failed{.number = 866, .base_branch = "master"};
            failed.checks = check_state::failure;
            for (int i = 0; i < 7; ++i)
                failed.runs.push_back(run("ok " + std::to_string(i), check_state::success, 1, 2));
            failed.runs.push_back(run("build (windows)", check_state::failure, 1, 2));
            failed.runs.push_back(run("test (fedora arm64)", check_state::failure, 1, 2));
            check(pr_tooltip(failed, t0) ==
                      "#866 · 2 of 9 checks failed: build (windows), test (fedora arm64)",
                  "pr tooltip: which checks failed");
            pull_request running{.number = 867};
            running.checks = check_state::pending;
            running.runs = {
                run("a", check_state::pending, 60, 0), run("b", check_state::pending, 100, 0),
                run("c", check_state::pending, 0, 0), run("d", check_state::success, 30, 50)};
            check(pr_tooltip(running, t0 + 60 + 4 * 60 + 25) ==
                      "#867 · 3 checks running, for 4 min: a, b, c",
                  "pr tooltip: which are running, and for how long");
            pull_request none{.number = 805, .base_branch = "master"};
            none.conflicts = true;
            none.blocks = {merge_block::conflicts, merge_block::draft};
            check(pr_tooltip(none, t0) == "#805 · No checks · Conflicts with master "
                                          "· Draft",
                  "pr tooltip: no checks, conflicts, a draft");
            pull_request pipe{.number = 12, .pipeline = true};
            pipe.checks = check_state::failure;
            pipe.runs = {run("build", check_state::success, 1, 100),
                         run("test", check_state::failure, 100, 200),
                         run("deploy", check_state::none, 0, 0)};
            check(pr_tooltip(pipe, t0) == "#12 · Pipeline failed: 1 of 2 jobs: test",
                  "pr tooltip: a GitLab pipeline's failed jobs, skipped ones not counted");
            pipe.checks = check_state::success;
            pipe.runs = {run("Pipeline", check_state::success, 1, 2 * 3600 + 3 * 60 + 1)};
            check(pr_tooltip(pipe, t0) == "#12 · Pipeline passed in 2 h 3 min · Can be "
                                          "merged",
                  "pr tooltip: a pipeline's hours");
            pull_request many{.number = 1};
            many.checks = check_state::failure;
            for (int i = 0; i < 6; ++i)
                many.runs.push_back(run(std::string(1, char('a' + i)), check_state::failure, 0, 0));
            check(pr_tooltip(many, t0) == "#1 · 6 of 6 checks failed: a, b, c, d and 2 more",
                  "pr tooltip: a long list cut short");
            check(checks_text(passed, t0 + 999) == "Checks passed in 6 min 12 s" &&
                      merge_text(review) == "Needs an approving review" &&
                      merge_text(failed).empty(),
                  "pr tooltip: its parts, for the forge panel");
            // Asked as no one: what GitHub's list doesn't say isn't claimed.
            pull_request unknown{.number = 3, .merge_known = false, .checks_known = false};
            check(pr_tooltip(unknown, t0) == "#3", "pr tooltip: unknown checks and merge, unsaid");
            unknown.checks_known = true;
            unknown.checks = check_state::success;
            check(pr_tooltip(unknown, t0) == "#3 · Checks passed",
                  "pr tooltip: checks known, merge not: no \"Can be merged\"");
        }
        // GitHub's REST answers, as no one (cli/cli's, trimmed): its open
        // PRs, then the checks from its latest workflow runs.
        {
            using namespace tortilla;
            const std::string pulls = R"([
 {"url": "https://api.github.com/repos/cli/cli/pulls/14845", "id": 5038405753,
  "html_url": "https://github.com/cli/cli/pull/14845", "number": 14845, "state": "open",
  "title": "Skip token refresh when gh's state directory is not writable",
  "user": {"login": "babakks", "type": "User"}, "draft": false,
  "head": {"label": "cli:babakks/skip-refresh-ro-lock", "ref": "babakks/skip-refresh-ro-lock",
           "sha": "04c4ebf5a1bc61e4a2b97a8a1f4c22e5d0c31f6e",
           "repo": {"name": "cli", "full_name": "cli/cli", "owner": {"login": "cli"}}},
  "base": {"ref": "trunk", "sha": "93d24ce9ffefb6cc86bde89b50271457bb0ef9cb"}},
 {"url": "https://api.github.com/repos/cli/cli/pulls/14783", "id": 4987654321,
  "html_url": "https://github.com/cli/cli/pull/14783", "number": 14783, "state": "open",
  "title": "Verify release downloads", "user": {"login": "mrecachinas", "type": "User"},
  "draft": true,
  "head": {"label": "mrecachinas:release-download-verify", "ref": "release-download-verify",
           "sha": "654d851d00000000000000000000000000000000",
           "repo": {"name": "cli", "full_name": "mrecachinas/cli",
                    "owner": {"login": "mrecachinas"}}},
  "base": {"ref": "trunk", "sha": "93d24ce9ffefb6cc86bde89b50271457bb0ef9cb"}},
 {"number": 9, "html_url": "https://github.com/cli/cli/pull/9", "title": "Gone fork",
  "user": {"login": "x"}, "draft": false,
  "head": {"ref": "old", "sha": "1111111111111111111111111111111111111111", "repo": null},
  "base": {"ref": "trunk"}}
])";
            const forge_repo cli{"github.com", "cli", "cli"};
            const auto unknown = json::parse(R"({"status":"completed","conclusion":"future"})");
            check(unknown &&
                      forge_detail::github_rest_state(*unknown, check_state::none) ==
                          check_state::none &&
                      forge_detail::github_rest_state(*unknown, check_state::failure) ==
                          check_state::failure,
                  "github REST: an unknown conclusion keeps each caller's fallback");
            auto prs = parse_github_rest_pulls(pulls, cli);
            check(prs.size() == 3 && prs[0].number == 14845 &&
                      prs[0].url == "https://github.com/cli/cli/pull/14845" && prs[0].head == cli &&
                      prs[0].head_branch == "babakks/skip-refresh-ro-lock" &&
                      prs[0].base_branch == "trunk" && prs[0].author == "babakks" &&
                      prs[0].head_sha.starts_with("04c4ebf5") && !prs[0].draft &&
                      !prs[0].merge_known && !prs[0].checks_known && prs[0].blocks.empty(),
                  "github rest: a PR from the repository itself");
            check(prs.size() == 3 && prs[1].draft &&
                      prs[1].head == forge_repo{"github.com", "mrecachinas", "cli"} &&
                      prs[1].blocks == std::vector{merge_block::draft} &&
                      prs[2].head.owner.empty() && prs[2].head.name.empty(),
                  "github rest: a fork's draft, and a fork that's gone");
            const std::string runs = R"({"total_count": 5, "workflow_runs": [
 {"id": 5, "name": "Unit and Integration Tests", "workflow_id": 25016, "event": "pull_request",
  "head_sha": "04c4ebf5a1bc61e4a2b97a8a1f4c22e5d0c31f6e", "status": "completed",
  "conclusion": "success", "run_started_at": "2026-10-27T17:45:56Z",
  "updated_at": "2026-10-27T17:53:45Z"},
 {"id": 4, "name": "Lint", "workflow_id": 925645, "event": "pull_request",
  "head_sha": "04c4ebf5a1bc61e4a2b97a8a1f4c22e5d0c31f6e", "status": "completed",
  "conclusion": "success", "run_started_at": "2026-10-27T17:45:56Z",
  "updated_at": "2026-10-27T17:48:21Z"},
 {"id": 3, "name": "Lint", "workflow_id": 925645, "event": "pull_request",
  "head_sha": "04c4ebf5a1bc61e4a2b97a8a1f4c22e5d0c31f6e", "status": "completed",
  "conclusion": "failure", "run_started_at": "2026-10-27T16:00:00Z",
  "updated_at": "2026-10-27T16:01:00Z"},
 {"id": 2, "name": "Unit and Integration Tests", "workflow_id": 25016, "event": "pull_request",
  "head_sha": "654d851d00000000000000000000000000000000", "status": "in_progress",
  "conclusion": null, "run_started_at": "2026-10-28T02:11:58Z",
  "updated_at": "2026-10-28T02:12:00Z"},
 {"id": 1, "name": "Lint", "workflow_id": 925645, "event": "pull_request",
  "head_sha": "ffffffffffffffffffffffffffffffffffffffff", "status": "completed",
  "conclusion": "failure", "run_started_at": null, "updated_at": "2026-10-27T10:00:00Z"}
]})";
            apply_github_workflow_runs(runs, prs);
            check(prs[0].checks_known && prs[0].checks == check_state::success &&
                      prs[0].runs.size() == 2 && prs[0].runs[1].name == "Lint" &&
                      prs[0].runs[1].completed_at - prs[0].runs[1].started_at == 145,
                  "github rest: each workflow's latest run on a head, an older one passed over");
            check(prs[1].checks_known && prs[1].checks == check_state::pending &&
                      prs[1].runs.size() == 1 && prs[1].runs[0].completed_at == 0 &&
                      !prs[2].checks_known && prs[2].runs.empty(),
                  "github rest: a running one; a head without runs not known");
            const std::string check_runs = R"({"total_count": 2, "check_runs": [
 {"name": "build", "status": "completed", "conclusion": "failure",
  "started_at": "2026-10-27T10:00:00Z", "completed_at": "2026-10-27T10:05:00Z"},
 {"name": "docs", "status": "completed", "conclusion": "skipped",
  "started_at": "2026-10-27T10:00:00Z", "completed_at": "2026-10-27T10:00:00Z"}]})";
            check(apply_github_check_runs(check_runs, prs[2]) && prs[2].checks_known &&
                      prs[2].checks == check_state::failure && prs[2].runs.size() == 2 &&
                      prs[2].runs[1].state == check_state::success && !prs[2].runs[1].started_at,
                  "github rest: a head's own check runs");
            check(!apply_github_check_runs(R"({"message": "Not Found"})", prs[2]) &&
                      prs[2].runs.size() == 2,
                  "github rest: not check runs, left as it was");
        }
        // GitHub's anonymous allowance: what's asked, and when the next poll is.
        {
            using namespace tortilla;
            const std::int64_t now = 1'800'000'000;
            const rate_budget unheard, plenty{.remaining = 50, .reset_at = now + 1800},
                low{.remaining = 3, .reset_at = now + 1800},
                spent{.remaining = 0, .reset_at = now + 1800},
                reset{.remaining = 0, .reset_at = now - 1};
            check(budget_allows(unheard, 2, 2, now) && budget_allows(plenty, 1, 30, now) &&
                      !budget_allows(low, 2, 2, now) && budget_allows(low, 1, 2, now) &&
                      !budget_allows(spent, 1, 0, now) && budget_allows(reset, 2, 2, now),
                  "budget: what's left, less a reserve; full again once reset");
            check(anonymous_due(0, now, false, unheard) &&
                      !anonymous_due(now - 300, now, false, plenty) &&
                      anonymous_due(now - 600, now, false, plenty) &&
                      anonymous_due(now - 61, now, true, plenty) &&
                      !anonymous_due(now - 30, now, true, plenty) &&
                      !anonymous_due(0, now, true, spent),
                  "budget: anonymous GitHub every ten minutes, a minute after a refresh, "
                  "never while spent");
            check(poll_seconds(false, false, false, plenty, now) == 120 &&
                      poll_seconds(false, true, false, plenty, now) == 20 &&
                      poll_seconds(true, false, false, plenty, now) == 300 &&
                      poll_seconds(false, true, true, plenty, now) == 600 &&
                      poll_seconds(false, false, true, spent, now) == 1805 &&
                      poll_seconds(false, false, false, spent, now) == 120 &&
                      poll_seconds(false, false, true, reset, now) == 600,
                  "budget: the poll's pace, and waiting for the allowance to reset");
        }
        // The PR menu's Merge... and Close..., greyed with why for each tier.
        {
            using namespace tortilla;
            const forge_repo repo{"github.com", "org", "engine"};
            const forge_remote anonymous{
                .name = "origin",
                .repo = repo,
                .account = {.kind = forge_kind::github, .host = "github.com"}},
                signed_in{
                    .name = "origin",
                    .repo = repo,
                    .account = {.kind = forge_kind::github, .host = "github.com", .login = "Ada"}},
                codeberg{.name = "cb",
                         .repo = {"codeberg.org", "org", "engine"},
                         .account = {.kind = forge_kind::gitea, .host = "codeberg.org"}};
            const open_pr theirs{.pr = {.number = 1, .author = "bob"}, .into = anonymous},
                as_reader{.pr = {.number = 1, .author = "bob"}, .into = signed_in},
                own{.pr = {.number = 1, .author = "ada"}, .into = signed_in};
            auto a = pr_menu_for(theirs, repo_access::read);
            check(!a.can_merge && !a.can_close && a.merge == "_Merge... (sign in to GitHub)" &&
                      a.close == "_Close... (sign in to GitHub)",
                  "pr menu: not signed in, sign in to GitHub");
            auto r = pr_menu_for(as_reader, repo_access::read);
            check(!r.can_merge && !r.can_close && r.merge == "_Merge... (needs write access)" &&
                      r.close == "_Close... (needs write access)",
                  "pr menu: read access, needs write access");
            auto o = pr_menu_for(own, repo_access::read);
            check(!o.can_merge && o.can_close && o.close == "_Close...",
                  "pr menu: its author may close their own");
            auto t = pr_menu_for(as_reader, repo_access::triage);
            check(!t.can_merge && t.can_close, "pr menu: a triager may close, not merge");
            auto w = pr_menu_for(as_reader, repo_access::write);
            check(w.can_merge && w.can_close && w.merge == "_Merge..." && w.close == "_Close...",
                  "pr menu: write access, everything");
            check(pr_menu_for(as_reader, repo_access::unknown).can_merge,
                  "pr menu: access not heard yet, the dialog says");
            open_pr conflicted = as_reader;
            conflicted.pr.conflicts = true;
            auto c = pr_menu_for(conflicted, repo_access::write);
            check(!c.can_merge && c.can_close && c.merge == "_Merge... (conflicts)",
                  "pr menu: conflicts, as before");
            check(create_pr_blocker({anonymous}) == "sign in to GitHub" &&
                      create_pr_blocker({codeberg}) == "sign in to Codeberg" &&
                      create_pr_blocker({anonymous, signed_in}).empty() &&
                      create_pr_blocker({}).empty(),
                  "pr menu: Create pull request... until signed in");
            check(hint_text(anonymous) == "github.com/org/engine: sign in to see its pull requests",
                  "pr watch: a hidden repository's hint");
            check(known_forge("GitHub.com") == forge_kind::github &&
                      known_forge("codeberg.org") == forge_kind::gitea &&
                      known_forge("gitlab.com") == forge_kind::gitlab &&
                      !known_forge("git.example.org"),
                  "forge: the public forges asked as no one");
            const auto anon_headers = api_headers(forge_kind::gitea, "");
            check(std::ranges::none_of(anon_headers,
                                       [](const auto& h) { return h.first == "Authorization"; }) &&
                      std::ranges::any_of(api_headers(forge_kind::gitea, "t"),
                                          [](const auto& h) { return h.second == "token t"; }),
                  "forge: no Authorization as no one");
        }
        // The forge panel's build: failures first, a matrix's names, a log's tail.
        {
            using namespace tortilla;
            commit_ci ci;
            ci.workflows = {
                {.name = "Lint", .jobs = {{.name = "lint", .state = check_state::success}}},
                {.name = "Tests",
                 .jobs = {{.name = "build (ubuntu)", .state = check_state::success},
                          {.name = "build (windows)", .state = check_state::failure},
                          {.name = "build (macos)", .state = check_state::pending},
                          {.name = "docs", .state = check_state::failure}}},
                {.name = "Deploy", .jobs = {{.name = "deploy", .state = check_state::pending}}}};
            order_failures_first(ci);
            std::string order;
            for (const ci_workflow& w : ci.workflows)
            {
                order += w.name + ":";
                for (const ci_job& j : w.jobs) order += " " + j.name;
                order += "; ";
            }
            check(order == "Tests: build (windows) docs build (macos) build (ubuntu); Deploy: "
                           "deploy; Lint: lint; ",
                  "ci: failures first, then what runs, as listed otherwise");
            check(ci.state() == check_state::failure && !ci.empty() && commit_ci{}.empty() &&
                      commit_ci{}.state() == check_state::none,
                  "ci: the commit's state, combined");
            check(matrix_parts("build (fedora arm64)") ==
                          std::pair<std::string_view, std::string_view>{"build", "fedora arm64"} &&
                      matrix_parts("lint").second.empty() &&
                      matrix_parts("odd (x) y").first == "odd (x) y",
                  "ci: a matrix job's name and its variant");
            const std::string log = "2026-11-01T01:04:45.0326415Z ##[group]Run make\n"
                                    "2026-11-01T01:04:45.0326415Z make all\n"
                                    "2026-11-01T01:04:45.0326415Z ##[endgroup]\n"
                                    "2026-11-01T01:06:06.1477295Z builtin.c: undefined `drem'\n"
                                    "2026-11-01T01:06:06.1691857Z ##[error]Process completed with "
                                    "exit code 2.\n"
                                    "2026-11-01T01:06:06.1787025Z ##[group]Run upload\n"
                                    "2026-11-01T01:06:06.1787025Z uploading\n";
            check(log_tail(log, 2) == "builtin.c: undefined `drem'\nProcess completed with exit "
                                      "code 2.",
                  "ci: a GitHub log's tail ends at the error, without timestamps");
            check(log_tail("\x1b[0Ksection_start:1:step_script\r\x1b[0K$ make\n"
                           "\x1b[31;1mERROR: Job failed\x1b[0;m\n\n",
                           5) == "$ make\nERROR: Job failed",
                  "ci: a GitLab trace's tail, without colours or sections");
        }
        // Quick asks after running checks: how often, and which.
        {
            using namespace tortilla;
            using std::chrono::seconds;
            check(fast_interval(0, 600, true) == seconds(10) &&
                      fast_interval(240, 600, true) == seconds(9) &&
                      fast_interval(480, 600, true) == seconds(5) &&
                      fast_interval(9000, 600, true) == seconds(5),
                  "fast polls: the watched commit, gently, then faster near its expected end");
            check(fast_interval(0, 600, false) == seconds(30) &&
                      fast_interval(480, 600, false) == seconds(15) &&
                      fast_interval(100, 0, false) == seconds(20) &&
                      fast_interval(100, 0, true) == seconds(8),
                  "fast polls: the others more slowly; unknown times in between");
            const std::int64_t now = 10'000;
            std::vector<pending_head> pending;
            for (int i = 0; i < 25; ++i)
                pending.push_back(
                    {.sha = "pr" + std::to_string(i), .started_at = now - 60, .expected = 600});
            const pending_head shown{.sha = "shown", .started_at = now - 500, .expected = 600};
            auto plan = plan_fast_polls(pending, shown, now, true, 0);
            check(plan.size() == k_fast_poll_cap && plan[0].sha == "shown" && plan[0].watched &&
                      plan[0].interval == seconds(5) && plan[1].sha == "pr0" &&
                      plan[1].interval == seconds(30) && plan.back().sha == "pr18",
                  "fast polls: the watched first, then the newest PRs, twenty in all");
            plan = plan_fast_polls(pending, pending_head{.sha = "pr3"}, now, true, 0);
            check(plan.size() == k_fast_poll_cap && plan[0].sha == "pr3" &&
                      std::ranges::count(plan, std::string("pr3"), &fast_poll::sha) == 1,
                  "fast polls: a watched PR head once");
            check(plan_fast_polls(pending, std::nullopt, now, true, 0).size() == k_fast_poll_cap &&
                      plan_fast_polls({}, std::nullopt, now, true, 0).empty(),
                  "fast polls: none without running checks");
            check(plan_fast_polls(pending, shown, now, false, 31).size() == 1 &&
                      plan_fast_polls(pending, shown, now, false, 30).empty() &&
                      plan_fast_polls(pending, std::nullopt, now, false, 60).empty(),
                  "fast polls: without a token, only the watched one, while the budget lasts");
        }
        // Reviews summed up, each reviewer once by their latest say.
        {
            using namespace tortilla;
            using v = pr_review::verdict;
            const review_summary s = summarise_reviews({{"ada", v::approved},
                                                        {"bob", v::commented},
                                                        {"cy", v::changes_requested},
                                                        {"ada", v::commented},
                                                        {"dee", v::requested},
                                                        {"bob", v::approved},
                                                        {"cy", v::requested},
                                                        {"", v::approved}});
            using names = std::vector<std::string>;
            check(s.approved == names{"ada", "bob"} && s.changes_requested.empty() &&
                      s.commented.empty() && s.waiting == names{"cy", "dee"},
                  "reviews: latest say each; a comment keeps an approval, asking again waits");
        }
        // Which commits are a pull request's: its head's, not its base's.
        {
            const std::string dir = std::string(argv[1]) + "/pr-members";
            const std::string id = " -c user.name=Ada -c user.email=ada@example.com";
            tortilla::test::sh(
                "git init -q -b main '" + dir + "' && cd '" + dir + "' && git" + id +
                " commit -q --allow-empty -m base1 && git" + id +
                " commit -q --allow-empty -m base2 && git update-ref "
                "refs/remotes/origin/main HEAD && git checkout -q -b feature && git" +
                id + " commit -q --allow-empty -m one && git" + id +
                " commit -q --allow-empty -m two && git update-ref "
                "refs/remotes/fork/feature HEAD && git" +
                id + " commit -q --allow-empty -m local");
            auto rev = [&](const std::string& r)
            {
                std::string out =
                    tortilla::run_git(dir, {"rev-parse", r}, tortilla::git_output::stdout_only)
                        .output;
                while (!out.empty() && out.back() == '\n') out.pop_back();
                return out;
            };
            const auto commits = tortilla::pull_request_commits(dir, "refs/remotes/fork/feature",
                                                                "refs/remotes/origin/main");
            check(commits.size() == 2 && commits[0] == rev("HEAD~1") && commits[1] == rev("HEAD~2"),
                  "pr commits: its head first, then the middle");
            check(std::ranges::find(commits, rev("main")) == commits.end() &&
                      std::ranges::find(commits, rev("HEAD")) == commits.end(),
                  "pr commits: not the base's, nor a commit past the pushed head");
            check(tortilla::pull_request_commits(dir, "refs/remotes/fork/gone",
                                                 "refs/remotes/origin/main")
                      .empty(),
                  "pr commits: none for a missing ref");
            const std::vector<tortilla::forge_remote> remotes{{.name = "origin"}, {.name = "fork"}};
            const auto* base = tortilla::remote_with_commit(dir, rev("main~1"), remotes);
            const auto* pushed = tortilla::remote_with_commit(dir, rev("HEAD~1"), remotes);
            check(base && base->name == "origin" && pushed && pushed->name == "fork" &&
                      !tortilla::remote_with_commit(dir, rev("HEAD"), remotes),
                  "pr commits: where a commit was pushed, the first remote that has it");
        }
#ifndef _WIN32
        // The GitHub CLI's token, from a stand-in gh first on PATH.
        const std::string bin = std::string(argv[1]) + "/fake-gh";
        std::filesystem::create_directories(bin);
        tortilla::test::sh("printf '#!/bin/sh\\n[ \"$4\" = github.com ] && "
                           "echo tok-123 && exit 0\\necho no >&2; exit 1\\n' > '" +
                           bin + "/gh' && chmod +x '" + bin + "/gh'");
        const std::string path = std::getenv("PATH") ? std::getenv("PATH") : "";
        setenv("PATH", (bin + ":" + path).c_str(), 1);
        const auto token = tortilla::gh_token("github.com");
        const auto other = tortilla::gh_token("ghe.corp");
        check(tortilla::gh_installed() && token && *token == "tok-123",
              "forge: gh's token for its host, trimmed");
        check(!other && other.error().find("gh auth login") != std::string::npos,
              "forge: gh not signed in to a host says so");
        const auto via =
            tortilla::load_token({.host = "github.com", .login = "ada", .via_gh = true});
        check(via && via->access == "tok-123", "forge: an account through gh asks gh");
        // Who gh is signed in as, from its hosts.yml: the active user on each.
        tortilla::test::sh("printf 'github.com:\\n    git_protocol: ssh\\n    users:\\n        "
                           "ada:\\n        bob:\\n    user: bob\\nghe.corp:\\n    "
                           "oauth_token: x\\n    user: \"cy\"\\n' > '" +
                           bin + "/hosts.yml'");
        setenv("GH_CONFIG_DIR", bin.c_str(), 1);
        const auto gh = tortilla::gh_accounts();
        check(gh.size() == 2 && gh[0].host == "github.com" && gh[0].login == "bob" &&
                  gh[0].via_gh && gh[1].host == "ghe.corp" && gh[1].login == "cy",
              "forge: gh's sign-ins, from its hosts.yml");
        unsetenv("GH_CONFIG_DIR");
        setenv("PATH", path.c_str(), 1);
#endif
    }

    // The log's file list: unrelated paths (outside the log's path) and the
    // path filter box [spec 1.9.5, 1.11.2].
    {
        using tortilla::path_is_related;
        using tortilla::path_matches_filter;
        check(path_is_related("src/a.cpp", "src") && path_is_related("src", "src") &&
                  path_is_related("src/a.cpp", "src/") && path_is_related("x/y", ""),
              "related: the path itself and inside it");
        check(!path_is_related("srcs/a.cpp", "src") && !path_is_related("sr", "src") &&
                  !path_is_related("doc/src/a", "src"),
              "unrelated: a longer name or elsewhere");
        check(path_matches_filter("src/Log/Window.cpp", "log/w") && path_matches_filter("a", "") &&
                  path_matches_filter("README", "readme"),
              "path filter: a substring, any case");
        check(!path_matches_filter("src/a.cpp", "b.cpp") && !path_matches_filter("a", "ab"),
              "path filter: no match");

        tortilla::file_model files;
        // A status with no colour of its own, so any colour is the grey.
        auto change = [](std::string path, std::string old_path = {})
        {
            return tortilla::file_change{
                .path = path, .old_path = old_path, .status = 'S', .counted = false};
        };
        files.set({change("src/a.cpp"), change("doc/b.md"), change("src/c.h", "old/c.h"),
                   change("old/d.txt", "src/d.txt"), change("README")});
        check(files.row_count() == 5, "file view: everything until one is set");
        files.set_view({.related = "src", .unrelated = tortilla::file_view::gray_unrelated});
        auto grey = [&](size_t row) { return files.style(row, 0).fg.has_value(); };
        check(files.row_count() == 5 && !grey(0) && grey(1) && !grey(2) && !grey(3) && grey(4),
              "file view: unrelated rows greyed, renames by either path");
        files.set_view({.related = "src", .unrelated = tortilla::file_view::hide_unrelated});
        check(files.row_count() == 3 && files.files()[0].path == "src/a.cpp" &&
                  files.files()[2].path == "old/d.txt" && !grey(1),
              "file view: unrelated rows hidden");
        // Counts for every file set land on the rows still shown.
        auto counted = [&](std::string path, size_t added)
        {
            auto f = change(path);
            f.counted = true;
            f.added = added;
            return f;
        };
        files.set_counts(1, {counted("doc/b.md", 7), counted("src/c.h", 3)});
        check(files.files()[1].path == "src/c.h" && files.files()[1].added == 3 &&
                  files.text(1, tortilla::file_model::added) == "3",
              "file view: counts reach the shown rows");
        files.set_view(
            {.related = "src", .unrelated = tortilla::file_view::hide_unrelated, .filter = "C.H"});
        check(files.row_count() == 1 && files.files()[0].path == "src/c.h",
              "file view: the path filter with unrelated hidden");
        files.set_view(
            {.related = "src", .unrelated = tortilla::file_view::show_unrelated, .filter = ".md"});
        check(files.row_count() == 1 && files.files()[0].added == 7 && !grey(0),
              "file view: counts kept for hidden rows");
        files.set_view({.unrelated = tortilla::file_view::gray_unrelated});
        check(files.row_count() == 5 && !grey(1) && !grey(4),
              "file view: nothing unrelated without a path");
    }

    // Ignore patterns, as the Ignore dialog writes them.
    {
        using tortilla::ignore_item;
        using tortilla::ignore_target;
        const std::vector<ignore_item> items{{"sub", "build.log", false},
                                             {"sub", "out", true},
                                             {"", "#odd*.txt", false},
                                             {"sub", "README", false}};
        auto lines = [](auto plan, std::string file)
        {
            for (auto& [f, l] : plan)
                if (f == file) return l;
            return std::vector<std::string>{};
        };
        auto here = tortilla::ignore_patterns(items, false, false, ignore_target::repository);
        check(here.size() == 1 && lines(here, ".gitignore") ==
                                      std::vector<std::string>{"/sub/build.log", "/sub/out/",
                                                               "/\\#odd\\*.txt", "/sub/README"},
              "ignore by name, only here, in the repository's .gitignore (anchored, escaped)");
        auto every = tortilla::ignore_patterns(items, false, true, ignore_target::repository);
        check(lines(every, ".gitignore") ==
                  std::vector<std::string>{"build.log", "out/", "\\#odd\\*.txt", "README"},
              "ignore by name in every folder");
        auto masks = tortilla::ignore_patterns(items, true, true, ignore_target::folder);
        check(
            lines(masks, "sub/.gitignore") == std::vector<std::string>{"*.log"} &&
                lines(masks, ".gitignore") == std::vector<std::string>{"*.txt"},
            "ignore by extension in each folder's .gitignore (folders and extensionless skipped)");
        auto local = tortilla::ignore_patterns(items, true, false, ignore_target::folder);
        check(lines(local, "sub/.gitignore") == std::vector<std::string>{"/*.log"},
              "by extension only here, relative to the folder's own .gitignore");
        auto excl = tortilla::ignore_patterns(items, false, false, ignore_target::exclude);
        check(excl.size() == 1 && excl.front().first.empty() && excl.front().second.size() == 4,
              "the exclude file is one target");
        check(tortilla::literal_pattern("a b  ") == "a b\\ \\ ",
              "trailing spaces escaped, each one");

        const auto file = std::filesystem::path(argv[1]) / "ignore-test" / ".gitignore";
        std::filesystem::create_directories(file.parent_path());
        {
            std::ofstream(file, std::ios::binary) << "keep\n*.log";
        }  // no final newline
        check(tortilla::append_ignore_lines(file, {"*.log", "new/"}).empty(),
              "append to an ignore file");
        std::ifstream in(file, std::ios::binary);
        const std::string got((std::istreambuf_iterator<char>(in)), {});
        check(got == "keep\n*.log\nnew/\n",
              "existing lines kept once, a newline added before new ones");

        // The file lists' "Add to ignore list" menu goes through the same
        // planner and writer: names literal, after a last line without its
        // newline, and only what it names ignored.
        const std::string ig = std::string(argv[1]) + "/ignore-menu";
        sh("git init -q -b main '" + ig + "' && git -C '" + ig +
           "' config core.autocrlf false && mkdir -p '" + ig + "/sub' '" + ig + "/out'");
        for (const char* n : {"a.txt", "b.txt", "[ab].txt", "x.log", "sub/notes.txt", "out/o.bin"})
            sh("echo x > '" + ig + "/" + n + "'");
        sh("printf '*.log' > '" + ig + "/.gitignore'");  // no final newline
        const auto menu_items = tortilla::ignore_items({"[ab].txt", "sub/notes.txt", "out/"});
        check(menu_items.size() == 3 && menu_items[0].dir.empty() &&
                  menu_items[0].name == "[ab].txt" && !menu_items[0].folder &&
                  menu_items[1].dir == "sub" && menu_items[1].name == "notes.txt" &&
                  menu_items[2].name == "out" && menu_items[2].folder,
              "ignore menu: repository paths as items, a folder's by its /");
        const auto by_name = tortilla::ignore_menu_lines(menu_items, false);
        const auto by_ext = tortilla::ignore_menu_lines(menu_items, true);
        check(by_name == std::vector<std::string>{"/\\[ab].txt", "/sub/notes.txt", "/out/"} &&
                  by_ext == std::vector<std::string>{"*.txt"},
              "ignore menu: by name anchored and escaped, by extension everywhere");
        check(tortilla::append_ignore_lines(rap::sys::path_from_utf8(ig) / ".gitignore", by_name)
                  .empty(),
              "ignore menu: written");
        auto ignored = [&](const std::string& p) {
            return tortilla::run_git(ig, {"check-ignore", "-q", "--no-index", "--", p}).ok();
        };
        check(ignored("[ab].txt") && !ignored("a.txt") && !ignored("b.txt"),
              "ignore menu: [ab].txt ignores that file, not a.txt and b.txt");
        check(ignored("x.log") && ignored("sub/notes.txt") && ignored("out/o.bin") &&
                  read_bytes(ig + "/.gitignore") == "*.log\n/\\[ab].txt\n/sub/notes.txt\n/out/\n",
              "ignore menu: the last line kept whole, the new ones after it");
    }

    std::string repo = std::string(argv[1]) + "/repo";
    std::filesystem::create_directories(repo);
    std::string git = "git -C '" + repo + "' -c user.name=Ada -c user.email=ada@example.com ";
    auto commit = [&](const std::string& name)
    {
        sh("echo " + name + " > '" + repo + "/" + name + ".txt'");
        sh(git + "add . && " + git + "commit -qm '" + name + " subject' -m 'body of " + name + "'");
    };
    sh("git init -q -b main '" + repo + "'");
    commit("A");
    commit("B");
    sh(git + "checkout -qb feat");
    commit("F1");
    sh(git + "checkout -q main");
    commit("C");
    sh(git + "merge -q --no-ff feat -m 'Merge feat'");
    sh(git + "tag v1");

    int ui_argc = 1;
    rap::load_options opts{.backend = "null"};
    opts.look.density = rap::density::compact;
    auto ui = rap::ui::load(ui_argc, argv, opts);
    if (!ui)
    {
        std::fprintf(stderr, "%s", ui.error().c_str());
        return 2;
    }

    tortilla::log_model log(**ui);
    std::string error = "pending";
    // No quit(): the null backend stops draining its queue for good once
    // quit is requested, and the git runner checks below need it.
    log.load(repo, {}, [&](const std::string& e) { error = e; });
    // The null backend's loop returns whenever its queue is empty, before
    // the worker has posted anything; keep pumping until loading is done.
    while (error == "pending")
    {
        (*ui)->run();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    check(error.empty(), "loads without error");
    check(log.commit_rows() == 5, "five commits (A, B, F1, C, merge)");
    check(log.is_working_tree(0), "row 0 is the working tree");
    if (failures) return 1;  // the rest index rows
    check(log.commit(1)->summary == "Merge feat", "newest commit first");
    check(log.is_head(1), "HEAD is the merge");

    // Format Patch's ranges, written for real: the files git names are
    // counted, so a range that took in too much or too little shows.
    {
        auto rev = [&](const std::string& r)
        {
            auto out =
                tortilla::run_git(repo, {"rev-parse", r}, tortilla::git_output::stdout_only).output;
            while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back())))
                out.pop_back();
            return out;
        };
        const std::string a = rev("main~3"), b = rev("main~2"), c = rev("main~1"),
                          merge = rev("main");
        // The subjects of the patches git writes, in order.
        auto patches = [&](const tortilla::patch_range& range)
        {
            std::vector<std::string> subjects;
            auto r = tortilla::run_git(repo, tortilla::format_patch_args(range),
                                       tortilla::git_output::stdout_only);
            if (!r.ok()) return subjects;
            for (size_t at = r.output.find("\nSubject: ["); at != std::string::npos;
                 at = r.output.find("\nSubject: [", at + 1))
            {
                const size_t from = r.output.find("] ", at) + 2;
                subjects.push_back(r.output.substr(from, r.output.find('\n', from) - from));
            }
            return subjects;
        };
        check(tortilla::format_patch_args({.oldest = c, .newest = c}) ==
                  std::vector<std::string>{"format-patch", "--stdout", "-1", c},
              "format_patch_args: one commit takes -1");
        check(tortilla::format_patch_args({.oldest = b, .newest = merge}).back() ==
                  b + "^.." + merge,
              "format_patch_args: a range starts after the oldest's parent");
        {
            const std::string out = std::string(argv[1]) + "/patches";
            std::vector<std::string> files;
            if (tortilla::run_git(repo,
                                  tortilla::format_patch_args({.oldest = b, .newest = c}, out))
                    .ok())
                for (auto& e : std::filesystem::directory_iterator(out))
                    files.push_back(e.path().filename().string());
            std::ranges::sort(files);
            check(files == std::vector<std::string>{"0001-B-subject.patch", "0002-C-subject.patch"},
                  "format-patch: a series into a folder, a numbered file per commit");
        }
        check(patches({.oldest = c, .newest = c}) == std::vector<std::string>{"C subject"},
              "format-patch: one commit, one patch");
        check(patches({.oldest = a, .newest = c, .oldest_is_root = true}).size() == 3,
              "format-patch: a range from the root commit takes it in (A, B, C)");
        // F1 and C come in either order: they're siblings.
        const auto range = patches({.oldest = b, .newest = merge});
        check(range.size() == 3 && range[0] == "B subject",
              "format-patch: B to the merge is B, F1 and C, merges left out");
    }

    // Commits dragged out of a log: full hashes only come back.
    {
        const std::string a(40, 'a'), b = std::string(39, 'b') + "c";
        check(tortilla::parse_commits_payload(tortilla::commits_payload({a, b})) ==
                  std::vector<std::string>{a, b},
              "commits payload: round trip, in order");
        check(tortilla::parse_commits_payload(a + "\r\nnot a hash\n" + b.substr(0, 8) + "\n") ==
                  std::vector<std::string>{a},
              "commits payload: CRLF taken, anything else dropped");
    }

    // Edit Notes: saved with git notes (a note commit needs an identity;
    // CI's environment, if set, wins over this), read back with libgit2.
    {
        const tortilla::commit* head = log.commit(1);
        const std::string hash = head->id.hex();
        check(tortilla::note_args(hash, " \n\t", "/n.txt") ==
                  std::vector<std::string>{"notes", "remove", "--ignore-missing", hash},
              "note_args: a blank note is removed");
        check(tortilla::note_args(hash, "x", "/n.txt") ==
                  std::vector<std::string>{"notes", "add", "-f", "-F", "/n.txt", hash},
              "note_args: a note is written from its file");
        auto r = tortilla::repo::open(repo);
        const std::string file = std::string(argv[1]) + "/note.txt";
        auto save = [&](const std::string& text)
        {
            std::ofstream(file, std::ios::binary) << text;
            std::vector<std::string> args{"-c", "user.name=Ada", "-c",
                                          "user.email=ada@example.com"};
            for (auto& arg : tortilla::note_args(hash, text, file)) args.push_back(arg);
            return tortilla::run_git(repo, args).exit_code == 0;
        };
        check(r && r->note(head->id).empty(), "note: none to begin with");
        check(save("first line\nsecond line\n") && r &&
                  r->note(head->id) == "first line\nsecond line\n",
              "note: added, lines kept");
        check(save("replaced\n") && r && r->note(head->id) == "replaced\n", "note: replaced");
        check(save("") && r && r->note(head->id).empty(), "note: emptied removes it");
        check(save(""), "note: removing a missing one is no error");
        // The notes commits aren't the history the checks below walk.
        (void)tortilla::run_git(repo, {"update-ref", "-d", "refs/notes/commits"});
    }

    // Bisect's commands, run for real on a history of its own: seven
    // commits, the fifth bringing in the "bug", found by marking each
    // revision git checks out as the working tree says.
    {
        using tortilla::bisect_step;
        check(tortilla::parse_bisect_step("skip") == bisect_step::skip &&
                  !tortilla::parse_bisect_step("begin"),
              "parse_bisect_step: the command line's names");
        check(tortilla::bisect_args(bisect_step::start, {"bad", "good"}) ==
                  std::vector<std::string>{"bisect", "start", "bad", "good", "--"},
              "bisect_args: start takes bad, then good, then ends the revisions");
        check(tortilla::bisect_args(bisect_step::reset, {"x"}) ==
                  std::vector<std::string>{"bisect", "reset"},
              "bisect_args: reset takes no revision");
        const std::string b = std::string(argv[1]) + "/bisect";
        std::filesystem::create_directories(b);
        const std::string in = "git -C '" + b + "' -c user.name=Ada -c user.email=ada@example.com ";
        sh("git init -q -b main '" + b + "'");
        std::vector<std::string> ids;
        for (int i = 1; i <= 7; ++i)
        {
            if (i == 5) sh("echo bug > '" + b + "/bug.txt'");
            sh("echo " + std::to_string(i) + " > '" + b + "/n.txt'");
            sh(in + "add . && " + in + "commit -qm c" + std::to_string(i));
            std::string id =
                tortilla::run_git(b, {"rev-parse", "HEAD"}, tortilla::git_output::stdout_only)
                    .output;
            while (!id.empty() && std::isspace(static_cast<unsigned char>(id.back())))
                id.pop_back();
            ids.push_back(id);
        }
        auto state = [&]
        {
            auto r = tortilla::repo::open(b);
            return r ? r->state() : tortilla::repo::repo_state::none;
        };
        tortilla::git_result r =
            tortilla::run_git(b, tortilla::bisect_args(bisect_step::start, {ids[6], ids[0]}));
        check(r.ok() && r.output.find("Bisecting:") != std::string::npos,
              "bisect start: git says how many revisions are left");
        check(state() == tortilla::repo::repo_state::bisect,
              "bisect start: the repository is bisecting");
        // "is the first bad commit", or "first 'bad' commit" in newer gits.
        int steps = 0;
        while (r.ok() && r.output.find(" is the first ") == std::string::npos && ++steps < 10)
            r = tortilla::run_git(b, tortilla::bisect_args(std::filesystem::exists(b + "/bug.txt")
                                                               ? bisect_step::bad
                                                               : bisect_step::good));
        check(r.ok() && r.output.find(ids[4] + " is the first ") != std::string::npos,
              "bisect good/bad: finds the commit that brought the bug in");
        r = tortilla::run_git(b, tortilla::bisect_args(bisect_step::reset));
        std::string head =
            tortilla::run_git(b, {"rev-parse", "HEAD"}, tortilla::git_output::stdout_only).output;
        check(r.ok() && state() == tortilla::repo::repo_state::none && head.starts_with(ids[6]),
              "bisect reset: back on the branch, bisecting no more");
    }

    // Export: git archive's arguments, and its tar unpacked into a folder,
    // with what plain ustar can't hold (a long path, through pax).
    {
        namespace fs = std::filesystem;
        check(tortilla::archive_args(tortilla::archive_format::zip, "v1", "/out/x.zip") ==
                  std::vector<std::string>{"archive", "--format=zip", "-o", "/out/x.zip", "v1"},
              "archive_args: zip");
        check(tortilla::export_name("/src/tortilla/", "HEAD") == "tortilla",
              "export_name: HEAD is the folder's name");
        check(tortilla::export_name("/srv/x.git/", std::string(40, 'a')) == "x-aaaaaaaa",
              "export_name: a bare repository's .git dropped, a hash shortened");
        check(tortilla::export_name("/src/t", "refs/heads/feat/one") == "t-feat-one",
              "export_name: a branch's folders made dashes");
        check(!tortilla::archive_entry_path("../x") && !tortilla::archive_entry_path("a/../../x") &&
                  !tortilla::archive_entry_path("/etc/x") && !tortilla::archive_entry_path(""),
              "archive_entry_path: nothing outside the folder");
        check(tortilla::archive_entry_path("a/b/") == fs::path("a") / "b",
              "archive_entry_path: a folder's entry");

        const std::string src = std::string(argv[1]) + "/export-src";
        const std::string long_dir = std::string(60, 'd') + "/" + std::string(60, 'e');
        fs::create_directories(src + "/" + long_dir);
        const std::string g =
            "git -C '" + src + "' -c user.name=Ada -c user.email=ada@example.com ";
        sh("git init -q -b main '" + src + "'");
        // Git for Windows sets core.autocrlf, and archive writes files as a
        // checkout would: CRLF there. The test wants the bytes as committed.
        sh(g + "config core.autocrlf false");
        sh("printf 'one\\n' > '" + src + "/top.txt' && printf 'deep\\n' > '" + src + "/" +
           long_dir + "/f.txt' && printf '#!/bin/sh\\n' > '" + src + "/run.sh' && chmod +x '" +
           src + "/run.sh'");
#ifndef _WIN32
        sh("ln -s top.txt '" + src + "/link'");
#endif
        sh(g + "add . && " + g + "update-index --chmod=+x run.sh && " + g + "commit -qm export");
        const std::string tar = std::string(argv[1]) + "/export.tar";
        check(tortilla::run_git(src,
                                tortilla::archive_args(tortilla::archive_format::tar, "HEAD", tar))
                  .ok(),
              "git archive writes the tar");
        const fs::path into = fs::path(argv[1]) / "export-out";
        const tortilla::extract_result r = tortilla::extract_tar(tar, into);
        check(r.ok(), "extract_tar: no errors");
        auto read = [](const fs::path& p)
        {
            std::ifstream in(p, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), {});
        };
        check(read(into / "top.txt") == "one\n", "extract_tar: a file");
        check(read(into / long_dir / "f.txt") == "deep\n",
              "extract_tar: a path past ustar's 100 bytes");
#ifndef _WIN32
        check((fs::status(into / "run.sh").permissions() & fs::perms::owner_exec) !=
                  fs::perms::none,
              "extract_tar: executable kept");
        check(fs::is_symlink(into / "link") && fs::read_symlink(into / "link") == "top.txt",
              "extract_tar: a symbolic link");
#endif
        check(!tortilla::extract_tar(src + "/top.txt", into).ok(),
              "extract_tar: not a tar is an error");
        const std::string zip = std::string(argv[1]) + "/export.zip";
        check(tortilla::run_git(src,
                                tortilla::archive_args(tortilla::archive_format::zip, "HEAD", zip))
                      .ok() &&
                  read(zip).starts_with("PK"),
              "git archive writes the zip");
    }

    // Hashes are searched too by default, and hex is full of letters like
    // "c" and "f1", so these stick to subject and message.
    constexpr unsigned text = tortilla::filter_subject | tortilla::filter_messages;
    log.set_filter({.text = "F1", .fields = text});
    check(log.commit_rows() == 1 && log.commit(1)->summary == "F1 subject", "plain term");
    log.set_filter({.text = "subject -F1", .fields = text});
    check(log.commit_rows() == 3, "excluded term");
    log.set_filter({.text = "!subject"});
    check(log.commit_rows() == 1 && log.commit(1)->summary == "Merge feat", "inverted");
    log.set_filter({.text = "\"body of b\""});
    check(log.commit_rows() == 1, "quoted phrase in the message body");
    log.set_filter({.text = "\"body of b\"", .case_sensitive = true});
    check(log.commit_rows() == 0, "case-sensitive");
    log.set_filter({.text = "v1", .fields = tortilla::filter_refname});
    check(log.commit_rows() == 1, "refname field");
    log.set_filter({.text = "^[AB] ", .regex = true});
    check(log.commit_rows() == 2, "regex");
    check(!log.set_filter({.text = "(", .regex = true}).empty(), "invalid regex reported");
    log.set_filter({});
    check(log.commit_rows() == 5, "cleared");
    // A selection kept across filtering: the rows still shown, then all again.
    {
        const std::vector<tortilla::oid> picked{log.commit(1)->id, log.commit(3)->id};
        const std::string kept = log.commit(1)->summary;
        log.set_filter({.text = kept, .fields = text});
        const auto shown = log.rows_of(picked, true);
        const bool second = log.row_of(picked[1]).has_value();
        check(log.commit_rows() < 5 && shown.size() == (second ? 3u : 2u) && shown[0] == 0 &&
                  std::ranges::contains(shown, log.row_of(picked[0]).value_or(0)) &&
                  std::ranges::is_sorted(shown),
              "rows_of: the selection the filter still shows, and the working tree row");
        log.set_filter({});
        const auto all = log.rows_of(picked);
        check(all.size() == 2 && all[0] == 1 && all[1] == 3, "rows_of: all of it once cleared");
    }

    // Commit order is git's --topo-order, for one branch and for --all.
    {
        sh(git + "checkout -qb side HEAD~2");
        commit("S1");
        sh(git + "checkout -q main");
        for (bool all : {false, true})
        {
            tortilla::log_model m(**ui);
            std::string err = "pending";
            m.load(repo, {.refs = all ? tortilla::walk_refs::all : tortilla::walk_refs::head},
                   [&](const std::string& e) { err = e; });
            while (err == "pending")
            {
                (*ui)->run();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            std::string ours;
            for (size_t row = 1; row < m.row_count(); ++row) ours += m.commit(row)->id.hex() + "\n";
            std::vector<std::string> args{"log", "--topo-order", "--format=%H"};
            if (all) args.push_back("--all");
            check(ours == tortilla::run_git(repo, args).output,
                  all ? "order matches git --all --topo-order" : "order matches git --topo-order");
        }
    }

    // The other starting points [spec 1.9.1], against the git log
    // equivalents: a ref, local branches, basic refs (a commit only another
    // kind of ref reaches is left out of both).
    {
        // Older than the rest: commits of one second tie-break differently.
        sh(git +
           "update-ref refs/other/x $(GIT_COMMITTER_DATE=@1000000000 GIT_AUTHOR_DATE=@1000000000 " +
           git + "commit-tree -m other HEAD^{tree})");
        auto order = [&](tortilla::walk_options opts)
        {
            tortilla::log_model m(**ui);
            std::string err = "pending";
            m.load(repo, opts, [&](const std::string& e) { err = e; });
            while (err == "pending")
            {
                (*ui)->run();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            std::string ours;
            for (size_t row = 1; row < m.row_count(); ++row) ours += m.commit(row)->id.hex() + "\n";
            return ours;
        };
        auto git_order = [&](std::vector<std::string> extra)
        {
            std::vector<std::string> args{"log", "--topo-order", "--format=%H"};
            args.insert(args.end(), extra.begin(), extra.end());
            return tortilla::run_git(repo, args).output;
        };
        check(order({.rev = "refs/heads/side"}) == git_order({"refs/heads/side"}),
              "walk from a ref");
        check(order({.refs = tortilla::walk_refs::local}) == git_order({"--branches", "HEAD"}),
              "walk local branches");
        check(order({.refs = tortilla::walk_refs::basic}) ==
                  git_order({"--branches", "--remotes", "--tags", "HEAD"}),
              "walk basic refs");
        check(order({.refs = tortilla::walk_refs::all}) == git_order({"--all"}),
              "walk all includes other refs");
        sh(git + "update-ref -d refs/other/x");
    }

    // Browse References' refs [spec 10.3] and filter [spec 10.6].
    {
        check(tortilla::strip_ref_name("refs/heads/a/b") == "a/b" &&
                  tortilla::strip_ref_name("refs/remotes/o/x") == "remotes/o/x" &&
                  tortilla::strip_ref_name("refs/tags/v1") == "tags/v1",
              "strip_ref_name");
        using tortilla::ref_filter_matches;
        const std::string row = "feature/x\nFix the Parser\nAda\nabc123";
        check(ref_filter_matches("parser ada", row), "filter: terms all present, any case");
        check(!ref_filter_matches("parser -ada", row), "filter: -term excludes");
        check(ref_filter_matches("\"the parser\"", row) &&
                  !ref_filter_matches("\"parser the\"", row),
              "filter: quoted phrase");
        check(ref_filter_matches("!zzz", row) && !ref_filter_matches("!ada", row),
              "filter: ! negates");

        // The tagger is the committer identity, which the environment
        // (makepkg sets one) takes over from the repository's.
        sh("GIT_COMMITTER_NAME=Ada GIT_COMMITTER_EMAIL=ada@example.com " + git +
           "tag -a -m 'release one' rel1");
        sh(git + "config branch.main.description 'the trunk'");
        sh(git + "remote add origin /nowhere");  // the upstream maps through its fetch refspec
        sh(git + "branch gone-up");
        sh(git + "config branch.gone-up.remote origin");
        sh(git + "config branch.gone-up.merge refs/heads/nowhere");
        sh(git + "checkout -qb feature/x");
        commit("FX");
        sh(git + "checkout -q main");
        const tortilla::ref_list_result all = tortilla::list_refs(repo);
        auto find = [&](const std::string& full) -> const tortilla::ref_entry*
        {
            for (auto& e : all.refs)
                if (e.full == full) return &e;
            return nullptr;
        };
        const auto* tag = find("refs/tags/rel1");
        check(all.error.empty() && tag && tag->type == "tag" && tag->author == "Ada" &&
                  tag->subject == "release one" && tag->author_date > 0,
              "list_refs: an annotated tag's tagger and message");
        const auto* main = find("refs/heads/main");
        check(main && main->description == "the trunk" && main->commit(),
              "list_refs: a branch's description");
        const auto* gone = find("refs/heads/gone-up");
        check(gone && gone->upstream == "(gone: origin/nowhere)",
              "list_refs: an upstream that isn't there is gone");
        const auto folders = tortilla::ref_folders(all.refs);
        check(std::ranges::contains(folders, std::string("refs/heads/feature")) &&
                  std::ranges::contains(folders, std::string("refs/tags")) &&
                  !std::ranges::contains(folders, std::string("refs/heads/main")),
              "ref_folders: folders, not refs");
        const auto merged = tortilla::list_refs(repo, tortilla::merged_filter::merged);
        check(std::ranges::none_of(merged.refs,
                                   [](auto& e) { return e.full == "refs/heads/feature/x"; }) &&
                  std::ranges::any_of(merged.refs,
                                      [](auto& e) { return e.full == "refs/heads/main"; }),
              "list_refs: merged into HEAD");
        // Checking branches (Show > Pick...): folders' boxes from their
        // branches, nested folders and the remotes' too; tags aren't counted.
        {
            using tortilla::folder_check;
            std::vector<tortilla::ref_entry> refs;
            for (const char* f :
                 {"refs/heads/main", "refs/heads/feature/a", "refs/heads/feature/b",
                  "refs/heads/feature/deep/c", "refs/remotes/origin/main",
                  "refs/remotes/origin/dev", "refs/remotes/fork/main", "refs/tags/v1"})
                refs.push_back({.full = f});
            tortilla::checked_refs checked{"refs/heads/feature/a", "refs/remotes/origin/main",
                                           "refs/remotes/origin/dev", "refs/heads/gone"};
            auto states = tortilla::folder_checks(refs, checked);
            check(states["refs/heads/feature"] == folder_check::mixed &&
                      states["refs/heads/feature/deep"] == folder_check::unchecked &&
                      states["refs/remotes/origin"] == folder_check::checked &&
                      states["refs/remotes/fork"] == folder_check::unchecked &&
                      states["refs/remotes"] == folder_check::mixed &&
                      states["refs"] == folder_check::mixed,
                  "folder_checks: checked when all are, mixed when some, nested and per remote");
            check(states["refs/tags"] == folder_check::unchecked &&
                      states.size() == tortilla::ref_folders(refs).size(),
                  "folder_checks: every folder, tags never checked");
            tortilla::toggle_folder(refs, checked, "refs/heads/feature");
            states = tortilla::folder_checks(refs, checked);
            check(checked.contains("refs/heads/feature/b") &&
                      checked.contains("refs/heads/feature/deep/c") &&
                      states["refs/heads/feature"] == folder_check::checked &&
                      states["refs/heads"] == folder_check::mixed,
                  "toggle_folder: a mixed folder checks all its branches, nested ones too");
            tortilla::toggle_folder(refs, checked, "refs/heads/feature");
            check(!checked.contains("refs/heads/feature/a") &&
                      !checked.contains("refs/heads/feature/deep/c") &&
                      checked.contains("refs/heads/gone"),
                  "toggle_folder: a checked folder unchecks them all, and only them");
            tortilla::toggle_folder(refs, checked, "refs/remotes/fork");
            check(tortilla::checked_branches(refs, checked) ==
                      std::vector<std::string>{"refs/remotes/origin/main",
                                               "refs/remotes/origin/dev", "refs/remotes/fork/main"},
                  "checked_branches: those still there, in the refs' order");
            tortilla::toggle_folder(refs, checked, "refs/heads/feat");
            check(!checked.contains("refs/heads/feature/a"),
                  "toggle_folder: a folder is a whole segment");
        }
        sh(git + "branch -D -q feature/x gone-up");
        sh(git + "tag -d rel1 >/dev/null");
        sh(git + "config --unset branch.main.description");
        sh(git + "remote remove origin");
    }

    // Refreshing labels after branch/tag changes, without a reload unless
    // the commits shown could have changed.
    {
        auto pump = [&](auto& done)
        {
            while (!done)
            {
                (*ui)->run();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        };
        tortilla::log_model m(**ui);
        std::optional<std::string> err;
        m.load(repo, {.refs = tortilla::walk_refs::all}, [&](const std::string& e) { err = e; });
        pump(err);
        auto refresh = [&]
        {
            std::optional<bool> reload;
            m.refresh_refs([&](bool r) { reload = r; });
            pump(reload);
            return *reload;
        };
        auto labelled = [&](const std::string& name)
        {
            for (size_t row = 0; row < m.row_count(); ++row)
                if (auto* refs = m.refs_of(row))
                    for (auto& r : *refs)
                        if (r.name == name) return true;
            return false;
        };
        sh(git + "tag t1 HEAD");
        check(!refresh() && labelled("t1"), "refresh: new tag on a loaded commit, labels only");
        sh(git + "tag -d t1");
        check(!refresh() && !labelled("t1"), "refresh: tag deleted from a reachable commit");
        sh(git + "branch lonely $(" + git + "commit-tree -m lonely HEAD^{tree})");
        check(refresh(), "refresh: a branch at a commit not loaded reloads");
        sh(git + "branch -D lonely");
        check(!refresh(), "refresh: nothing changed in the loaded commits");
        sh(git + "branch -D side");
        check(refresh(), "refresh: a tip's last label deleted reloads");
    }

    // Diff tool commands: TortoiseGit's placeholders become git difftool's
    // shell words; a custom tool runs through git for real.
    {
        using tortilla::expand_placeholders;
        check(expand_placeholders("meld %base %mine", "a", "b") == "meld \"$LOCAL\" \"$REMOTE\"",
              "placeholders: %base %mine");
        check(expand_placeholders("tool \"%base\" %mine", "a", "b") ==
                  "tool \"$LOCAL\" \"$REMOTE\"",
              "placeholders: already quoted");
        check(expand_placeholders("x /t1=%bname", "abc12345", "b") ==
                  "x /t1=\"abc12345\" \"$LOCAL\" \"$REMOTE\"",
              "placeholders: names only, sides appended");
        check(expand_placeholders("x %base %mine -L %yname", "a", "it's $x") ==
                  "x \"$LOCAL\" \"$REMOTE\" -L \"it's \\$x\"",
              "placeholders: names quoted for sh");
        check(expand_placeholders("bcompare", "a", "b") == "bcompare \"$LOCAL\" \"$REMOTE\"",
              "placeholders: none, sides appended");
        auto args =
            tortilla::custom_difftool_args("ls %base %mine", {"HEAD~1", "HEAD"}, "HEAD~1", "HEAD");
        tortilla::git_result r = tortilla::run_git(repo, args, tortilla::git_output::all);
        const bool ran = r.ok() && r.output.find("left") != std::string::npos &&
                         r.output.find("right") != std::string::npos;
        check(ran, "custom diff tool runs through git difftool --dir-diff");
        // A file a commit added: no old side, which git calls /dev/null;
        // the tool gets an empty file instead.
        std::string first = tortilla::run_git(repo, {"rev-list", "--max-parents=0", "HEAD"},
                                              tortilla::git_output::stdout_only)
                                .output;
        while (!first.empty() && std::isspace(static_cast<unsigned char>(first.back())))
            first.pop_back();
        tortilla::git_result added = tortilla::run_git(
            repo,
            tortilla::custom_difftool_args("echo %base %mine",
                                           {"4b825dc642cb6eb9a060e54bf8d69288fbee4904", first}, "",
                                           "", {"A.txt"}, false),
            tortilla::git_output::stdout_only);
        check(added.ok() && added.output.find("/dev/null") == std::string::npos &&
                  added.output.find(tortilla::empty_file()) != std::string::npos,
              "custom diff tool: an added file's missing side is Tortilla's empty file, not "
              "/dev/null");
        if (!ran) std::printf("     git exited %d:\n%s\n", r.exit_code, r.output.c_str());
    }

    // Comparing images: the detected tools that compare images too, with
    // their own command lines, in the order found.
    {
        const std::vector<tortilla::detected_tool> found{
            {"Meld", "meld %base %mine", true},
            {"Beyond Compare", "bcomp %base %mine -title1=%bname -title2=%yname", true},
            {"KDiff3", "kdiff3 %base %mine", true},
            {"P4Merge", "p4merge %base %mine", false},
            {"WinMerge", "WinMergeU /e /u %base %mine", true},
        };
        const auto images = tortilla::image_tools(found);
        check(images.size() == 3 && images[0].name == "Beyond Compare" &&
                  images[0].command == found[1].command && images[1].name == "P4Merge" &&
                  images[1].command == "p4merge %base %mine" && images[2].name == "WinMerge" &&
                  !images[0].folders,
              "image tools: P4Merge, Beyond Compare and WinMerge from the diff tools found");
        check(tortilla::image_tools({{"Meld", "meld %base %mine", true}}).empty(),
              "image tools: none without an image-capable tool");
    }

    // core.editor as words, for View revision in alternative editor.
    {
        using words = std::vector<std::string>;
        check(tortilla::command_words("code --wait") == words{"code", "--wait"},
              "command words: split at spaces");
        check(tortilla::command_words("\"C:\\Program Files\\Notepad++\\notepad++.exe\" "
                                      "-multiInst  'a b'") ==
                  words{"C:\\Program Files\\Notepad++\\notepad++.exe", "-multiInst", "a b"},
              "command words: quotes keep spaces and go, backslashes stay");
        check(tortilla::command_words("  ").empty(), "command words: none in blanks");
        check(tortilla::command_words("x \"\"") == words{"x", ""},
              "command words: an empty quoted one");
    }

    // The git runner: synchronous, then streamed on a worker.
    tortilla::git_result r = tortilla::run_git(repo, {"rev-parse", "--abbrev-ref", "HEAD"});
    check(r.ok() && r.output == "main\n", "runGit output and exit code");
    check(!tortilla::run_git(repo, {"rev-parse", "no-such-ref"}).ok(), "runGit failure exit code");

    std::string streamed;
    int code = -2;
    auto proc = tortilla::git_process::start(
        **ui, repo, {"log", "--format=%s"}, [&](const std::string& chunk) { streamed += chunk; },
        [&](int c) { code = c; });
    while (code == -2)
    {
        (*ui)->run();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(code == 0 && streamed.starts_with("Merge feat\n") && streamed.ends_with("A subject\n"),
          "GitProcess streams output");

    code = -2;
    proc = tortilla::git_process::start(**ui, repo, {"branch", "-D", "no-such-branch"}, {},
                                        [&](int c) { code = c; });
    while (code == -2)
    {
        (*ui)->run();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(code != 0, "GitProcess reports failure");
    // git that can't start: its error posted, and, like any other
    // callback, not run once the handle is gone.
    {
        const std::string path = rap::sys::env("PATH").value_or("");
        const std::string nowhere = std::string(argv[1]) + "/no-git-here";
        set_env("PATH", nowhere);
        std::string said;
        code = -2;
        auto kept = tortilla::git_process::start(
            **ui, repo, {"status"}, [&](const std::string& s) { said += s; },
            [&](int c) { code = c; });
        bool dropped_ran = false;
        tortilla::git_process::start(
            **ui, repo, {"status"}, [&](const std::string&) { dropped_ran = true; },
            [&](int) { dropped_ran = true; });  // the handle dropped at once
        set_env("PATH", path);
        for (int i = 0; i < 200 && code == -2; ++i)
        {
            (*ui)->run();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        for (int i = 0; i < 5; ++i) (*ui)->run();
        check(code == -1 && !said.empty(), "GitProcess: a git that can't start says so");
        check(!dropped_ran, "GitProcess: nothing runs for a dropped handle that couldn't start");
    }
    check(tortilla::command_line({"commit", "-m", "two words"}) == "git commit -m \"two words\"",
          "commandLine quoting");

    // Status parsing: porcelain v1 -z plus numstat -z.
    {
        using namespace std::string_literals;
        std::string porcelain = " M a.txt\0?? build/\0R  new.txt\0old.txt\0UU c.txt\0A  img.png\0"s;
        std::string numstat = "3\t1\ta.txt\0"
                              "0\t0\t\0old.txt\0new.txt\0"
                              "-\t-\timg.png\0"s;
        auto files = tortilla::parse_status(porcelain, numstat);
        check(files.size() == 5, "status: five entries");
        if (files.size() == 5)
        {
            check(files[0].status == 'M' && files[0].added == 3 && files[0].removed == 1,
                  "status: modified with line counts");
            check(files[1].status == '?' && files[1].path == "build/",
                  "status: untracked directory");
            check(files[2].status == 'R' && files[2].path == "new.txt" &&
                      files[2].old_path == "old.txt",
                  "status: rename");
            check(files[3].status == 'U', "status: conflicted");
            check(files[4].status == 'A' && files[4].binary, "status: binary added");
        }
        check(tortilla::parse_status(" M x\0"s, "x\ty\tz\0garbage"s).size() == 1,
              "status: odd numstat output doesn't throw");

        // The entries alone, as the changes list and the badges share them:
        // a rename in the working tree (" R", after intent-to-add) carries
        // its old path too, and a short field is skipped.
        std::vector<std::string> seen;
        tortilla::each_porcelain_entry("M  a\0 R b\0was-b\0xy\0RM c\0was-c\0?? d/\0"s,
                                       [&](const tortilla::porcelain_entry& e)
                                       {
                                           seen.push_back(std::string{e.x, e.y} + "|" +
                                                          std::string(e.path) + "|" +
                                                          std::string(e.old_path));
                                       });
        check(seen == std::vector<std::string>{"M |a|", " R|b|was-b", "RM|c|was-c", "??|d/|"},
              "porcelain entries: renames on either side carry their old path");
        const auto wt_rename = tortilla::parse_status(" R b\0was-b\0 M e\0"s, ""s);
        check(wt_rename.size() == 2 && wt_rename[0].path == "b" &&
                  wt_rename[0].old_path == "was-b" && wt_rename[1].path == "e",
              "status: a working-tree rename's old path isn't read as an entry");
    }

    // Check for modifications' reloads: each cancels the git still running
    // and starts again. Whatever the timing, results arrive newest last and
    // never older after newer, and the last is the last options'.
    {
        sh("echo changed >> '" + repo + "/A.txt'");
        sh("echo new > '" + repo + "/untracked.txt'");
        tortilla::git_canceller stopped;
        stopped.cancel();
        check(tortilla::load_working_tree(repo, {}, &stopped).error == "cancelled",
              "reloads: a cancelled load says so");

        tortilla::repo_worker worker(**ui, repo);
        std::shared_ptr<tortilla::git_canceller> current;
        std::vector<int> delivered;
        std::vector<tortilla::file_change> last;
        constexpr int loads = 25;
        for (int i = 0; i < loads; ++i)
        {
            if (current) current->cancel();
            current = std::make_shared<tortilla::git_canceller>();
            const tortilla::working_tree_options o{.unversioned = i % 2 == 0};
            worker.submit(
                [&, i, o, c = current](tortilla::repo&, const tortilla::repo_worker::progress&)
                    -> std::function<void()>
                {
                    auto r = tortilla::load_working_tree(repo, o, c.get());
                    return [&, i, files = r.files]
                    {
                        delivered.push_back(i);
                        last = files;
                    };
                });
            // Toggles at uneven speeds: some land mid-load, some after.
            if (i % 3 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(i));
            (*ui)->run();
        }
        for (int spin = 0; spin < 1000 && (delivered.empty() || delivered.back() != loads - 1);
             ++spin)
        {
            (*ui)->run();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(!delivered.empty() && delivered.back() == loads - 1,
              "reloads: the newest load arrives last");
        check(std::ranges::is_sorted(delivered) &&
                  std::ranges::adjacent_find(delivered) == delivered.end(),
              "reloads: never an older result after a newer one");
        auto has = [&](const char* path)
        {
            return std::ranges::any_of(last, [&](const tortilla::file_change& f)
                                       { return f.path == path; });
        };
        check(has("A.txt") && has("untracked.txt"), "reloads: the last options' files");
        std::printf("     (%zu of %d loads delivered)\n", delivered.size(), loads);
    }

    // Reflogs, for the RefLog dialog.
    {
        using tortilla::split_reflog_message;
        check(split_reflog_message("checkout: moving from main to feat\n", false) ==
                  std::pair<std::string, std::string>{"checkout", "moving from main to feat"},
              "reflog: action and message");
        check(split_reflog_message("commit (amend): fix: typo", false).first == "commit (amend)",
              "reflog: split at the first colon");
        check(split_reflog_message("WIP on main: 1a2b3c4 subject", true).first.empty(),
              "reflog: a stash's message has no action");
        check(tortilla::short_selector("refs/heads/main", 2) == "main@{2}" &&
                  tortilla::short_selector("refs/stash", 0) == "stash@{0}" &&
                  tortilla::short_selector("HEAD", 1) == "HEAD@{1}",
              "reflog: short selectors");

        auto r = tortilla::repo::open(repo);
        const auto refs = r ? tortilla::reflog_refs(*r) : std::vector<std::string>{};
        check(!refs.empty() && refs.front() == "HEAD" &&
                  std::ranges::contains(refs, "refs/heads/main"),
              "reflog: HEAD first, then the branches");
        const auto head =
            r ? tortilla::read_reflog(*r, "HEAD") : std::unexpected(std::string("no repo"));
        check(head && !head->empty() && head->front().selector == "HEAD@{0}" &&
                  head->front().id == tortilla::resolve(repo, "HEAD"),
              "reflog: HEAD's newest entry is where HEAD is");
        check(head && std::ranges::any_of(*head,
                                          [](const tortilla::reflog_entry& e) {
                                              return e.action == "checkout" &&
                                                     e.message.starts_with("moving from");
                                          }),
              "reflog: a checkout's entry");

        sh("echo stashed >> '" + repo + "/A.txt' && " + git + "stash -q");
        r = tortilla::repo::open(repo);
        const auto stash =
            r ? tortilla::read_reflog(*r, "refs/stash") : std::unexpected(std::string("no repo"));
        check(stash && stash->size() == 1 && stash->front().selector == "stash@{0}" &&
                  stash->front().action.empty() && stash->front().message.starts_with("WIP on"),
              "reflog: the stash's entry");
        sh(git + "stash drop -q");
    }

    // Worktrees: the main one first, then each linked one with its branch,
    // detached HEAD, lock and whether it's prunable, from any of them.
    {
        const std::string root = std::string(argv[1]);
        sh(git + "worktree add -q -b wt-topic '" + root + "/wt-topic' feat");
        sh(git + "worktree add -q --detach '" + root + "/wt-detached' v1");
        sh(git + "worktree lock --reason 'on a stick' '" + root + "/wt-detached'");
        sh(git + "worktree add -q --detach '" + root + "/wt-gone' main && rm -rf '" + root +
           "/wt-gone'");
        auto check_list = [&](const std::string& from, const char* where)
        {
            auto r = tortilla::repo::open(from);
            const auto list =
                r ? tortilla::list_worktrees(*r) : std::unexpected(std::string("no repo"));
            auto find = [&](const std::string& path) -> const tortilla::worktree_info*
            {
                if (!list) return nullptr;
                for (const auto& w : *list)
                    if (std::error_code ec; std::filesystem::equivalent(w.path, path, ec))
                        return &w;
                return nullptr;
            };
            const auto* main = list && !list->empty() ? &list->front() : nullptr;
            const auto* topic = find(root + "/wt-topic");
            const auto* detached = find(root + "/wt-detached");
            check(list && list->size() == 4 && main && main->main && !main->bare &&
                      std::filesystem::equivalent(main->path, repo) && main->branch == "main" &&
                      main->head == tortilla::resolve(repo, "HEAD"),
                  (std::string("worktrees: the main one first, ") + where).c_str());
            check(topic && !topic->main && topic->branch == "wt-topic" &&
                      topic->head == tortilla::resolve(repo, "feat") && !topic->locked &&
                      !topic->prunable,
                  (std::string("worktrees: a new branch's, ") + where).c_str());
            check(detached && detached->branch.empty() &&
                      detached->head == tortilla::resolve(repo, "v1") && detached->locked &&
                      detached->lock_reason.starts_with("on a stick") && !detached->prunable,
                  (std::string("worktrees: detached and locked, ") + where).c_str());
            check(list && std::ranges::count_if(*list, [](const auto& w)
                                                { return w.prunable && !w.main; }) == 1,
                  (std::string("worktrees: a missing folder is prunable, ") + where).c_str());
            check(list && std::ranges::any_of(*list,
                                              [&](const auto& w)
                                              {
                                                  return w.name == "wt-gone" && w.prunable &&
                                                         w.branch.empty() &&
                                                         w.head == tortilla::resolve(repo, "main");
                                              }),
                  (std::string("worktrees: a missing one's HEAD, from its admin dir, ") + where)
                      .c_str());
            return list ? std::ranges::count_if(*list, [](const auto& w) { return w.current; }) : 0;
        };
        check(check_list(repo, "from the main one") == 1, "worktrees: the main one is current");
        check(check_list(root + "/wt-topic", "from a linked one") == 1,
              "worktrees: a linked one is current");
        sh(git + "worktree prune && " + git + "worktree unlock '" + root + "/wt-detached' && " +
           git + "worktree remove '" + root + "/wt-detached' && " + git + "worktree remove '" +
           root + "/wt-topic' && " + git + "branch -qD wt-topic");
        auto r = tortilla::repo::open(repo);
        const auto left =
            r ? tortilla::list_worktrees(*r) : std::unexpected(std::string("no repo"));
        check(left && left->size() == 1 && left->front().main && left->front().current,
              "worktrees: pruned and removed, the main one is left");
    }

    // Changed Files: any two revisions' files, or one's against the working tree.
    {
        auto r = tortilla::repo::open(repo);
        auto between = [&](const std::string& from, const std::string& to)
        {
            std::vector<std::string> paths;
            if (r)
                (void)r->changes_between(
                    from, to,
                    {.listed = [&](const std::vector<tortilla::file_change>& files)
                     {
                         for (const auto& f : files) paths.push_back(f.path);
                     }});
            std::ranges::sort(paths);
            return paths;
        };
        // From A (the root) to the merge: B, F1 and C were added since.
        const std::string root = tortilla::run_git(repo, {"rev-list", "--max-parents=0", "HEAD"},
                                                   tortilla::git_output::stdout_only)
                                     .output.substr(0, 40);
        check(between(root, "HEAD") == std::vector<std::string>{"B.txt", "C.txt", "F1.txt"},
              "changes between: two revisions' files");
        sh("echo changed >> '" + repo + "/B.txt'");
        check(between("HEAD", "") == std::vector<std::string>{"B.txt"},
              "changes between: a revision and the working tree");
        sh("cd '" + repo + "' && git checkout -q -- B.txt");
    }

    // A log of a path: only the commits that changed it, their parents
    // rewritten to join those up (A, B, F1 and C each added their file).
    {
        auto r = tortilla::repo::open(repo);
        auto walked = [&](std::vector<std::string> paths)
        {
            std::vector<tortilla::commit> out;
            if (r)
                (void)r->walk({.paths = std::move(paths)},
                              [&](tortilla::commit&& c)
                              {
                                  out.push_back(std::move(c));
                                  return true;
                              });
            return out;
        };
        const auto f1 = walked({"F1.txt"});
        check(f1.size() == 1 && f1[0].summary == "F1 subject" && f1[0].parents.empty(),
              "path log: one file's one commit, no parent before it");
        const auto ac = walked({"A.txt", "C.txt"});
        check(ac.size() == 2 && ac[0].summary == "C subject" && ac[1].summary == "A subject" &&
                  ac[0].parents == std::vector<tortilla::oid>{ac[1].id},
              "path log: two files' commits, the newer's parent rewritten to the older");
        check(walked({"missing.txt"}).empty(), "path log: a path no commit changed");

        // Follow renames: a file's history from before its move.
        const std::string moved = std::string(argv[1]) + "/follow";
        std::filesystem::create_directories(moved);
        const std::string g = "cd '" + moved + "' && git -c user.name=Ada -c user.email=ada@x ";
        sh("git init -q '" + moved + "'");
        sh("printf 'one\\ntwo\\nthree\\nfour\\n' > '" + moved + "/old.txt' && " + g + "add . && " +
           g + "commit -qm made");
        sh(g + "mv old.txt new.txt && " + g + "commit -qm moved");
        sh("printf 'five\\n' >> '" + moved + "/new.txt' && " + g + "commit -qam grown");
        auto m = tortilla::repo::open(moved);
        auto follow = [&](bool on)
        {
            std::vector<tortilla::commit> out;
            if (m)
                (void)m->walk({.paths = {"new.txt"}, .follow = on},
                              [&](tortilla::commit&& c)
                              {
                                  out.push_back(std::move(c));
                                  return true;
                              });
            return out;
        };
        const auto plain = follow(false), followed = follow(true);
        check(plain.size() == 2, "path log: without following, the history stops at the move");
        check(followed.size() == 3 && followed[2].summary == "made" &&
                  followed[1].parents.size() == 1 && followed[1].parents[0] == followed[2].id &&
                  followed[2].parents.empty(),
              "path log: following the rename reaches the commit that made it, as a line");
    }

    // Blame: which commit each line comes from, across a rename.
    {
        const std::string dir = std::string(argv[1]) + "/blame";
        // The author through the environment, which CI's own (GIT_AUTHOR_NAME)
        // would override over -c user.name.
        const std::string g = "cd '" + dir +
                              "' && GIT_AUTHOR_NAME=Ada GIT_AUTHOR_EMAIL=ada@x git -c "
                              "user.name=Ada -c user.email=ada@x ";
        sh("git init -q '" + dir + "'");
        sh("printf 'one\\ntwo\\nthree\\n' > '" + dir + "/f.txt' && " + g + "add . && " + g +
           "commit -qm first");
        sh("printf 'one\\nTWO\\nthree\\n' > '" + dir + "/f.txt' && " + g + "commit -qam second");
        sh(g + "mv f.txt g.txt && " + g + "commit -qm moved");
        auto run = [&](tortilla::blame_options o, std::string path = "g.txt")
        {
            const auto r = tortilla::run_git(dir, tortilla::blame_args(path, o),
                                             tortilla::git_output::stdout_only);
            return tortilla::parse_blame(r.output);
        };
        const auto lines = run({});
        check(lines.size() == 3 && lines[0].text == "one" && lines[1].text == "TWO" &&
                  lines[2].text == "three",
              "blame: every line, in order");
        check(lines.size() == 3 && lines[0].commit->summary == "first" &&
                  lines[1].commit->summary == "second" && lines[0].commit == lines[2].commit &&
                  lines[0].commit->author == "Ada" && lines[0].commit->author_email == "ada@x" &&
                  lines[0].commit->author_time > 0,
              "blame: each line's commit, shared by lines from the same one");
        check(
            lines.size() == 3 && lines[0].filename == "f.txt" && lines[1].original_line == 2 &&
                lines[1].commit->previous_filename == "f.txt" &&
                !lines[1].commit->previous_hash.empty(),
            "blame: the name and line in the commit, and the commit before it, across the rename");
        sh("printf 'one\\nTWO\\nthree\\nfour\\n' > '" + dir + "/g.txt'");
        const auto wt = run({});
        check(wt.size() == 4 && wt[3].commit->uncommitted() && !wt[0].commit->uncommitted(),
              "blame: the working tree's own lines are uncommitted");
        // The slider's revisions: the file's commits, its name in each.
        const auto revs = tortilla::parse_file_revisions(
            tortilla::run_git(dir, tortilla::file_revision_args("g.txt"),
                              tortilla::git_output::stdout_only)
                .output);
        check(revs.size() == 3 && revs[0].summary == "moved" && revs[0].path == "g.txt" &&
                  revs[1].path == "f.txt" && revs[2].summary == "first" &&
                  revs[2].author == "Ada" && revs[2].time > 0,
              "blame: the file's revisions, newest first, with its name in each");
        const auto older = revs.size() == 3 ? run({.revision = revs[1].hash}, revs[1].path)
                                            : std::vector<tortilla::blame_line>{};
        check(older.size() == 3 && older[1].commit->summary == "second",
              "blame: at a revision, by its name there");
        // Names git quotes: an accent (core.quotepath), a tab (always).
        const std::string cafe = "caf\xc3\xa9.txt", tabbed = "a\tb.txt";
        sh(g + "mv g.txt '" + cafe + "' && " + g + "commit -qm accent");
        sh("printf 'x\\n' >> '" + dir + "/" + cafe + "' && " + g + "commit -qam more");
        const auto accented = run({}, cafe);
        check(accented.size() == 5 && accented[0].filename == "f.txt" &&
                  accented[4].filename == cafe && accented[4].commit->previous_filename == cafe,
              "blame: an accented name as it is");
        // A tab in a file's name is Linux's alone: Windows refuses it.
#ifndef _WIN32
        sh(g + "mv '" + cafe + "' 'a\tb.txt' && " + g + "commit -qm tab");
        sh("printf 'y\\n' >> '" + dir + "/" + tabbed + "' && " + g + "commit -qam again");
        const auto tab = run({}, tabbed);
        check(tab.size() == 6 && tab[5].filename == tabbed &&
                  tab[5].commit->previous_filename == tabbed,
              "blame: a name with a tab as it is");
        const auto named = tortilla::parse_file_revisions(
            tortilla::run_git(dir, tortilla::file_revision_args(tabbed),
                              tortilla::git_output::stdout_only)
                .output);
        check(named.size() >= 3 && named[0].path == tabbed && named[2].path == cafe,
              "blame: the revisions' names as they are");
#else
        (void)tabbed;
#endif
    }

    // The Repository Browser's reading: a revision's folders and files, in process.
    {
        const std::string dir = std::string(argv[1]) + "/browse";
        const std::string g =
            "cd '" + dir +
            "' && GIT_AUTHOR_NAME=Ada GIT_AUTHOR_EMAIL=ada@x GIT_COMMITTER_NAME=Ada "
            "GIT_COMMITTER_EMAIL=ada@x git -c user.name=Ada -c user.email=ada@x ";
        sh("git init -q '" + dir + "' && mkdir -p '" + dir + "/src/core' '" + dir + "/docs'");
        // The executable bit and the symlink set in the index, as Windows
        // has neither on disk.
        sh("printf 'abc' > '" + dir + "/src/core/a.txt' && printf 'readme\\n' > '" + dir +
           "/README' && printf '#!/bin/sh\\n' > '" + dir + "/run.sh' && printf 'x' > '" + dir +
           "/docs/d.md' && " + g + "add . && " + g + "update-index --chmod=+x run.sh && " + g +
           "update-index --add --cacheinfo \"120000,$(printf README | git hash-object -w "
           "--stdin),link\" && " +
           g + "commit -qm first");
        sh("printf 'abcdefgh' > '" + dir + "/src/core/a.txt' && " + g + "add src/core/a.txt && " +
           g + "commit -qm second");
        auto r = tortilla::repo::open(dir);
        check(r.has_value(), "browse: the repository opens");
        if (r)
        {
            using kind = tortilla::tree_entry::kind;
            const auto head = tortilla::resolve_tree(*r, "HEAD");
            const auto older = tortilla::resolve_tree(*r, "HEAD~1");
            check(head && head->commit && head->subject == "second" && older &&
                      older->subject == "first" && older->tree != head->tree,
                  "browse: a revision resolves to its commit, subject and tree");
            check(!tortilla::resolve_tree(*r, "no-such-branch"),
                  "browse: an unknown revision is an error");
            const auto by_tree = head ? tortilla::resolve_tree(*r, head->tree.hex()) : head;
            check(by_tree && !by_tree->commit && by_tree->tree == head->tree,
                  "browse: a tree's own id browses it, with no commit");
            const auto folders =
                head ? tortilla::tree_folders(*r, head->tree) : std::vector<std::string>{};
            check(folders == std::vector<std::string>{"docs", "src", "src/core"},
                  "browse: every folder, each before those inside it");
            const auto top = head ? tortilla::tree_entries(*r, head->tree, "")
                                  : std::expected<std::vector<tortilla::tree_entry>, std::string>{};
            auto find = [](const auto& entries,
                           const std::string& name) -> const tortilla::tree_entry*
            {
                for (const auto& e : entries)
                    if (e.name == name) return &e;
                return nullptr;
            };
            const tortilla::tree_entry *readme = top ? find(*top, "README") : nullptr,
                                       *run = top ? find(*top, "run.sh") : nullptr,
                                       *link = top ? find(*top, "link") : nullptr,
                                       *src = top ? find(*top, "src") : nullptr;
            check(top && top->size() == 5 && readme && readme->type == kind::file &&
                      readme->size == 7 && run && run->type == kind::executable && link &&
                      link->type == kind::symlink && link->size == 6 && src &&
                      src->type == kind::folder,
                  "browse: the top's entries, with their kinds and sizes");
            const tortilla::oid none;
            const auto core_now = tortilla::tree_entries(*r, head ? head->tree : none, "src/core");
            const auto core_then =
                tortilla::tree_entries(*r, older ? older->tree : none, "src/core");
            check(core_now && core_now->size() == 1 && (*core_now)[0].size == 8 && core_then &&
                      core_then->size() == 1 && (*core_then)[0].size == 3 &&
                      (*core_then)[0].id != (*core_now)[0].id,
                  "browse: an older revision shows a changed file's old size");
            check(head && !tortilla::tree_entries(*r, head->tree, "nowhere") &&
                      !tortilla::tree_entries(*r, head->tree, "README"),
                  "browse: a folder that isn't there, or a file, is an error");
        }
    }

    // Settings' Remotes page: what Save runs, run on a repository.
    {
        const std::string dir = std::string(argv[1]) + "/remotes";
        sh("git init -q '" + dir + "'");
        auto apply = [&](const std::string& from, const tortilla::remote_settings& to)
        {
            for (const auto& args : tortilla::save_remote_commands(from, to))
                if (const auto r = tortilla::run_git(dir, args); !r.ok() && r.exit_code != 5)
                    return false;
            return true;
        };
        auto value = [&](const std::string& key) { return tortilla::config_value(dir, key); };
        check(apply({}, {.name = "up",
                         .url = "https://example.com/a.git",
                         .tag_opt = "--no-tags",
                         .prune = true}) &&
                  value("remote.up.url") == "https://example.com/a.git" &&
                  value("remote.up.tagOpt") == "--no-tags" && value("remote.up.prune") == "true",
              "remotes: added, with tags and prune");
        check(apply("up", {.name = "origin",
                           .url = "https://example.com/b.git",
                           .push_url = "ssh://example.com/b.git"}) &&
                  tortilla::remote_names(dir) == std::vector<std::string>{"origin"} &&
                  value("remote.origin.url") == "https://example.com/b.git" &&
                  value("remote.origin.pushurl") == "ssh://example.com/b.git" &&
                  value("remote.origin.tagOpt").empty() && value("remote.origin.prune").empty(),
              "remotes: renamed and changed, the options unset");
    }

    // Clone's URL from the clipboard [spec 7.1.2].
    {
        using tortilla::clone_url_in;
        check(clone_url_in("https://github.com/TurkeyMan/tortilla.git") ==
                  "https://github.com/TurkeyMan/tortilla.git",
              "clipboard URL: plain https");
        check(clone_url_in("  \"git@github.com:a/b.git\"\nsecond line") == "git@github.com:a/b.git",
              "clipboard URL: first line, quotes stripped");
        check(clone_url_in("git clone --depth 1 -b main ssh://host/r.git dir") ==
                  "ssh://host/r.git",
              "clipboard URL: a git clone command, options skipped");
        check(clone_url_in("C:\\repos\\thing") == "C:\\repos\\thing",
              "clipboard URL: a drive-letter path");
        check(clone_url_in("hello world").empty() && clone_url_in("").empty() &&
                  clone_url_in("ftp://example.com/x").empty(),
              "clipboard URL: not one");
    }

    // Clean up: git clean's arguments, and its dry run read back.
    {
        using tortilla::clean_options;
        const std::vector<std::string> plain = tortilla::clean_args({}, true, ".");
        check(plain == std::vector<std::string>{"-c", "core.quotepath=false", "clean", "-n", "-d"},
              "clean up: a dry run of untracked files and folders, at the top");
        check(tortilla::clean_args({.files = clean_options::all, .directories = false}, false,
                                   "src") == std::vector<std::string>{"-C", "src", "-c",
                                                                      "core.quotepath=false",
                                                                      "clean", "-f", "-x"},
              "clean up: everything untracked in a folder, files only, from inside it");
        check(tortilla::clean_args({.files = clean_options::ignored}, false, ".")[5] == "-X",
              "clean up: ignored only");
        check(tortilla::clean_args({}, false, ".", {"a.txt"}).back() == "a.txt",
              "clean up: files chosen one by one");
        check(tortilla::parse_clean_listing(
                  "Would remove a b.txt\nWould remove \"q\\\"uote\\303\\251.txt\"\n"
                  "Entering 'sub'\nWould remove junk/\n") ==
                  std::vector<std::string>{"a b.txt", "q\"uote\xc3\xa9.txt", "sub/junk/"},
              "clean up: the listing, quoted paths and submodules");

        const std::string dir = std::string(argv[1]) + "/cleanup";
        std::filesystem::create_directories(dir + "/build");
        sh("git init -q '" + dir + "' && printf 'build/\\n*.log\\n' > '" + dir + "/.gitignore'");
        sh("cd '" + dir +
           "' && git add .gitignore && git -c user.name=Ada -c user.email=ada@x commit -qm init");
        sh("cd '" + dir +
           "' && touch new.txt x.log build/out.o && mkdir -p tmp && touch tmp/t.txt");
        auto listed = [&](clean_options o, std::string folder = ".")
        {
            auto r = tortilla::run_git(dir, tortilla::clean_args(o, true, folder),
                                       tortilla::git_output::stdout_only);
            auto l = tortilla::parse_clean_listing(r.output);
            std::ranges::sort(l);
            return l;
        };
        check(listed({}) == std::vector<std::string>{"new.txt", "tmp/"},
              "clean up: untracked, not ignored");
        check(listed({.files = clean_options::ignored}) ==
                  std::vector<std::string>{"build/", "x.log"},
              "clean up: only ignored");
        check(listed({.files = clean_options::all, .directories = false}) ==
                  std::vector<std::string>{"new.txt", "x.log"},
              "clean up: all untracked files, no folders");
        // An untracked folder cleaned from inside goes as a whole: "./".
        check(listed({}, "tmp") == std::vector<std::string>{"./"},
              "clean up: a folder, from inside it");
    }

    // git-svn: which repositories are, the branch SVN Rebase rebases onto,
    // the commands, and Import SVN Ignore's additions to info/exclude. (No
    // SVN server here: git svn itself isn't run.)
    {
        namespace fs = std::filesystem;
        const std::string base = std::string(argv[1]) + "/svn";
        const fs::path plain = base + "/plain", svn = base + "/svn", meta = base + "/meta";
        fs::create_directories(base);
        for (const fs::path& p : {plain, svn, meta}) sh("git init -q '" + p.string() + "'");
        sh("cd '" + svn.string() +
           "' && git config svn-remote.svn.url file:///repo && git config svn-remote.svn.fetch "
           "trunk:refs/remotes/origin/trunk");
        fs::create_directories(meta / ".git/svn");
        std::ofstream(meta / ".git/svn/.metadata") << "[svn-remote \"svn\"]\n";
        check(!tortilla::is_git_svn(plain / ".git", plain / ".git") &&
                  tortilla::is_git_svn(svn / ".git", svn / ".git") &&
                  tortilla::is_git_svn(meta / ".git", meta / ".git"),
              "git-svn: an svn-remote in the config, or git-svn's metadata");
        check(tortilla::svn_upstream("trunk:refs/remotes/origin/trunk\n") ==
                      "remotes/origin/trunk" &&
                  tortilla::svn_upstream(":refs/remotes/git-svn") == "remotes/git-svn" &&
                  tortilla::svn_upstream("") == "",
              "git-svn: the branch fetched into, from svn-remote.svn.fetch");
        check(tortilla::svn_dcommit_args(false) == std::vector<std::string>{"svn", "dcommit"} &&
                  tortilla::svn_dcommit_args(true) ==
                      std::vector<std::string>{"svn", "dcommit", "--rmdir"} &&
                  tortilla::svn_fetch_args() == std::vector<std::string>{"svn", "fetch"} &&
                  tortilla::svn_ignore_args(tortilla::svn_ignore_into::exclude) ==
                      std::vector<std::string>{"svn", "show-ignore"} &&
                  tortilla::svn_ignore_args(tortilla::svn_ignore_into::gitignore) ==
                      std::vector<std::string>{"svn", "create-ignore"},
              "git-svn: DCommit, Fetch and Import SVN Ignore's commands");
        check(tortilla::merge_exclude("# mine\n*.tmp", "\n# /trunk/\n/build\n*.tmp\n") ==
                      "# mine\n*.tmp\n# /trunk/\n/build\n" &&
                  tortilla::merge_exclude("", "/a\r\n/a\r\n") == "/a\n" &&
                  tortilla::merge_exclude("x\n", "x\n") == "x\n",
              "git-svn: show-ignore's patterns added to info/exclude, once");
    }

    // Create Patch Serial: format-patch's revisions as the dialog chooses
    // them, and the files it writes.
    {
        using tortilla::format_patch_options;
        using which = format_patch_options::which;
        check(tortilla::format_patch_serial_args({.folder = "out", .since = "origin/main"}) ==
                      std::vector<std::string>{"format-patch", "-o", "out", "origin/main"} &&
                  tortilla::format_patch_serial_args(
                      {.folder = "out", .commits = which::number, .number = 3}) ==
                      std::vector<std::string>{"format-patch", "-o", "out", "-3"} &&
                  tortilla::format_patch_serial_args(
                      {.folder = "out", .commits = which::range, .from = "a"}) ==
                      std::vector<std::string>{"format-patch", "-o", "out", "a..HEAD"} &&
                  tortilla::format_patch_serial_args(
                      {.folder = "out", .commits = which::range, .from = "a", .to = "b"}) ==
                      std::vector<std::string>{"format-patch", "-o", "out", "a..b"},
              "patch serial: since a revision, the newest commits, a range");

        namespace fs = std::filesystem;
        const std::string base = std::string(argv[1]) + "/patch-serial";
        const std::string src = base + "/src", out = base + "/out";
        fs::create_directories(base);
        auto in = [](const std::string& dir)
        { return "cd '" + dir + "' && git -c user.name=Ada -c user.email=ada@example.com "; };
        sh("git init -q -b main '" + src + "'");
        for (const char* n : {"one", "two", "three"})
            sh("echo " + std::string(n) + " > '" + src + "/" + n + ".txt' && " + in(src) +
               "add . && " + in(src) + "commit -qm " + n);
        const bool made =
            tortilla::run_git(src, tortilla::format_patch_serial_args(
                                       {.folder = out, .commits = which::number, .number = 2}))
                .ok();
        size_t files = 0;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(out, ec))
            files += e.path().extension() == ".patch";
        check(made && files == 2, "patch serial: a numbered file per commit");

        // Apply Patch Serial: those two applied onto the first commit, in
        // order, a commit each.
        check(tortilla::am_args({}, {"a.patch"}) ==
                      std::vector<std::string>{"am", "--", "a.patch"} &&
                  tortilla::am_args(
                      {.three_way = true, .ignore_space = true, .keep_cr = true, .signoff = true},
                      {"a", "b"}) == std::vector<std::string>{"am", "--3way",
                                                              "--ignore-space-change", "--keep-cr",
                                                              "--signoff", "--", "a", "b"},
              "patch serial: git am's options");
        const std::string dst = base + "/dst";
        sh("git clone -q '" + src + "' '" + dst + "' && " + in(dst) + "reset -q --hard HEAD~2");
        std::vector<std::string> list;
        for (const auto& e : fs::directory_iterator(out, ec)) list.push_back(e.path().string());
        std::ranges::sort(list);
        sh("cd '" + dst + "' && git config user.name Ada && git config user.email ada@example.com");
        const bool applied = tortilla::run_git(dst, tortilla::am_args({}, list)).ok();
        check(applied &&
                  tortilla::run_git(dst, {"log", "--format=%s", "-3"},
                                    tortilla::git_output::stdout_only)
                          .output == "three\ntwo\none\n" &&
                  !tortilla::am_in_progress(dst + "/.git"),
              "patch serial: applied in order, a commit each");
        sh("echo other > '" + dst + "/two.txt' && " + in(dst) + "commit -qam other && " + in(dst) +
           "reset -q --hard HEAD~3 && echo clash > '" + dst + "/two.txt' && " + in(dst) +
           "add . && " + in(dst) + "commit -qm clash");
        const bool stopped = !tortilla::run_git(dst, tortilla::am_args({}, list)).ok();
        check(stopped && tortilla::am_in_progress(dst + "/.git"),
              "patch serial: a patch that doesn't apply leaves git am stopped");
        tortilla::run_git(dst, {"am", "--abort"});
        check(!tortilla::am_in_progress(dst + "/.git"), "patch serial: aborted");

        // Review/apply single patch: its files, whether each applies, and
        // applying some of them.
        using namespace std::string_literals;
        auto paths_of = [](const std::vector<tortilla::patch_entry>& entries)
        {
            std::vector<std::string> out;
            for (const auto& e : entries) out.push_back(e.path);
            return out;
        };
        const auto listed = tortilla::patch_entries("1\t0\ta.txt\0"s
                                                    "2\t1\t\0old.txt\0new.txt\0"s
                                                    "-\t-\tbin\0"s,
                                                    "");
        check(paths_of(listed) == std::vector<std::string>{"a.txt", "new.txt", "bin"} &&
                  listed[1].old_path == "old.txt" && listed[2].binary && !listed[0].binary &&
                  tortilla::patch_entries("", "").empty(),
              "single patch: a patch's files, a rename's old and new names");
        check(tortilla::apply_args("p.diff", {"a", "b"}, true) ==
                  std::vector<std::string>{"apply", "--check", "--include=a", "--include=b", "--",
                                           "p.diff"},
              "single patch: git apply, for some files");
        const std::string one = base + "/one";
        sh("git init -q -b main '" + one + "' && printf 'a\\nb\\n' > '" + one +
           "/x.txt' && echo y > '" + one + "/y.txt' && " + in(one) + "add . && " + in(one) +
           "commit -qm base && printf 'a\\nB\\n' > '" + one + "/x.txt' && echo Y > '" + one +
           "/y.txt' && echo z > '" + one + "/z.txt' && " + in(one) + "add . && " + in(one) +
           "diff --cached > '" + base + "/one.diff' && " + in(one) + "reset -q --hard");
        const std::string diff = base + "/one.diff";
        const auto touched = paths_of(
            tortilla::patch_entries(tortilla::run_git(one, {"apply", "-z", "--numstat", "--", diff},
                                                      tortilla::git_output::stdout_only)
                                        .output,
                                    read_bytes(diff)));
        check(touched == std::vector<std::string>{"x.txt", "y.txt", "z.txt"} &&
                  tortilla::run_git(one, tortilla::apply_args(diff, {"x.txt"}, true)).ok(),
              "single patch: the files of a diff, which apply");
        check(
            tortilla::run_git(one, tortilla::apply_args(diff, {"x.txt", "z.txt"})).ok() &&
                fs::exists(one + "/z.txt") &&
                tortilla::run_git(one, {"status", "--porcelain"}, tortilla::git_output::stdout_only)
                        .output == " M x.txt\n?? z.txt\n",
            "single patch: the files chosen applied, the rest left");

        // git apply's --include takes a pattern: a chosen name with a
        // wildcard in it is that one file, never the files it would match.
        // The check, the preview and Apply selected share the arguments.
        const std::string wild = base + "/wild";
        sh("git init -q -b main '" + wild + "' && " + in(wild) + "config core.autocrlf false");
        for (const char* n : {"a.txt", "b.txt", "[ab].txt"})
            sh("echo old > '" + wild + "/" + n + "'");
        sh(in(wild) + "add . && " + in(wild) + "commit -qm base");
        for (const char* n : {"a.txt", "b.txt", "[ab].txt"})
            sh("echo new > '" + wild + "/" + n + "'");
        sh(in(wild) + "diff > '" + base + "/wild.diff' && " + in(wild) + "reset -q --hard");
        check(tortilla::apply_args("p.diff", {"[ab]*?.txt", "a\\b"}) ==
                  std::vector<std::string>{"apply", "--include=\\[ab]\\*\\?.txt",
                                           "--include=a\\\\b", "--", "p.diff"},
              "single patch: a chosen name's wildcards escaped");
        const tortilla::git_result wild_applied =
            tortilla::run_git(wild, tortilla::apply_args(base + "/wild.diff", {"[ab].txt"}));
        check(wild_applied.ok() && read_bytes(wild + "/[ab].txt") == "new\n" &&
                  read_bytes(wild + "/a.txt") == "old\n" && read_bytes(wild + "/b.txt") == "old\n",
              "single patch: Apply selected changes [ab].txt only, a.txt and b.txt untouched");
        sh(in(wild) + "checkout -q -- .");
        sh("echo other > '" + wild + "/a.txt'");  // a.txt's part no longer applies
        check(tortilla::run_git(wild, tortilla::apply_args(base + "/wild.diff", {"[ab].txt"}, true))
                      .ok() &&
                  read_bytes(wild + "/a.txt") == "other\n" &&
                  read_bytes(wild + "/[ab].txt") == "old\n",
              "single patch: [ab].txt's check isn't a.txt's, and checking writes nothing");

        // Review's preview of each kind of change: a rename starts from its
        // old file, an addition from nothing, a deletion ends in nothing,
        // a binary file patched; the working tree untouched throughout.
        const std::string kinds = base + "/kinds";
        sh("git init -q -b main '" + kinds + "' && " + in(kinds) + "config core.autocrlf false");
        sh("printf 'one\\ntwo\\nthree\\nfour\\n' > '" + kinds + "/old.txt' && echo gone > '" +
           kinds + "/del.txt' && printf '\\000\\001\\002' > '" + kinds + "/bin.dat' && " +
           in(kinds) + "add . && " + in(kinds) + "commit -qm base");
        sh(in(kinds) + "mv old.txt new.txt && printf 'one\\ntwo\\nthree\\nFOUR\\n' > '" + kinds +
           "/new.txt' && " + in(kinds) + "rm -q del.txt && echo added > '" + kinds +
           "/add.txt' && printf '\\000\\003\\002' > '" + kinds + "/bin.dat' && " + in(kinds) +
           "add -A && " + in(kinds) + "diff --cached -M --binary > '" + base + "/kinds.diff' && " +
           in(kinds) + "reset -q --hard");
        const std::string kinds_diff = base + "/kinds.diff";
        const auto entries = tortilla::patch_entries(
            tortilla::run_git(kinds, {"apply", "-z", "--numstat", "--", kinds_diff},
                              tortilla::git_output::stdout_only)
                .output,
            read_bytes(kinds_diff));
        using change = tortilla::patch_entry::change;
        auto entry = [&](const std::string& path) -> const tortilla::patch_entry*
        {
            for (const auto& e : entries)
                if (e.path == path) return &e;
            return nullptr;
        };
        const auto *renamed = entry("new.txt"), *added = entry("add.txt"),
                   *deleted = entry("del.txt"), *binary = entry("bin.dat");
        check(entries.size() == 4 && renamed && renamed->old_path == "old.txt" &&
                  renamed->kind == change::renamed && added && added->kind == change::added &&
                  deleted && deleted->kind == change::deleted && binary && binary->binary &&
                  binary->kind == change::modified,
              "single patch: entries keep a rename's old name and each change");
        const std::string tree_before = read_bytes(kinds + "/old.txt") + "|" +
                                        read_bytes(kinds + "/del.txt") + "|" +
                                        read_bytes(kinds + "/bin.dat");
        auto preview = [&](const tortilla::patch_entry* e)
        {
            const fs::path folder = tortilla::unique_temp_path("review-test", "");
            fs::create_directories(folder);
            auto p = tortilla::preview_patch_entry(kinds, kinds_diff, *e, folder);
            return std::pair{p, folder};
        };
        if (renamed && added && deleted && binary)
        {
            const auto [r, rf] = preview(renamed);
            check(r.applied.ok() && fs::path(r.base) == fs::path(kinds) / "old.txt" &&
                      read_bytes(r.mine) == "one\ntwo\nthree\nFOUR\n",
                  "single patch: a rename previewed, its old file against its new");
            const auto [a, af] = preview(added);
            check(a.applied.ok() && a.base == tortilla::empty_file() &&
                      read_bytes(a.mine) == "added\n",
                  "single patch: an added file previewed against nothing");
            const auto [d, df] = preview(deleted);
            check(d.applied.ok() && read_bytes(d.base) == "gone\n" &&
                      d.mine == tortilla::empty_file(),
                  "single patch: a deleted file previewed as nothing");
            const auto [b, bf] = preview(binary);
            check(b.applied.ok() && read_bytes(b.mine) == std::string("\0\3\2", 3),
                  "single patch: a binary file previewed");
            check(read_bytes(kinds + "/old.txt") + "|" + read_bytes(kinds + "/del.txt") + "|" +
                              read_bytes(kinds + "/bin.dat") ==
                          tree_before &&
                      !fs::exists(kinds + "/new.txt") && !fs::exists(kinds + "/add.txt") &&
                      tortilla::run_git(kinds, {"status", "--porcelain"},
                                        tortilla::git_output::stdout_only)
                          .output.empty(),
                  "single patch: previews leave the working tree as it was");
            std::error_code ec;
            for (const fs::path& f : {rf, af, df, bf}) fs::remove_all(f, ec);
        }
    }

    // Submodules: Add, Update and Sync's arguments, and the list Update
    // shows, before and after a clone's are initialized.
    {
        using tortilla::submodule_update_options;
        check(tortilla::submodule_add_args({.url = "u", .path = "p"}) ==
                  std::vector<std::string>{"submodule", "add", "--", "u", "p"},
              "submodule add: the URL and the path");
        check(
            tortilla::submodule_add_args({.url = "u", .path = "p", .branch = "b", .force = true}) ==
                std::vector<std::string>{"submodule", "add", "-b", "b", "-f", "--", "u", "p"},
            "submodule add: a branch, forced");
        check(tortilla::submodule_update_args({}, {"a", "b"}) ==
                  std::vector<std::string>{"submodule", "update", "--init", "--recursive", "--",
                                           "a", "b"},
              "submodule update: init and recursive by default, the paths chosen");
        check(tortilla::submodule_update_args({.init = false,
                                               .recursive = false,
                                               .remote = true,
                                               .no_fetch = true,
                                               .force = true,
                                               .mode = submodule_update_options::how::rebase},
                                              {}) ==
                  std::vector<std::string>{"submodule", "update", "--remote", "--no-fetch",
                                           "--force", "--rebase", "--"},
              "submodule update: every option");
        check(tortilla::submodule_sync_args(true) ==
                  std::vector<std::string>{"submodule", "sync", "--recursive"},
              "submodule sync: recursive");

        const std::string base = std::string(argv[1]) + "/submodules";
        const std::string lib = base + "/lib", super = base + "/super", copy = base + "/copy";
        std::filesystem::create_directories(base);
        auto in = [](const std::string& dir)
        { return "cd '" + dir + "' && git -c user.name=Ada -c user.email=ada@example.com "; };
        sh("git init -q -b main '" + lib + "'");
        sh("echo lib > '" + lib + "/lib.txt' && " + in(lib) + "add . && " + in(lib) +
           "commit -qm lib");
        sh("git init -q -b main '" + super + "'");
        sh("echo top > '" + super + "/top.txt' && " + in(super) + "add . && " + in(super) +
           "commit -qm top");
        check(!tortilla::has_submodules(super), "submodules: none yet");
        // A local URL: git refuses the file transport for submodules unless allowed.
        std::vector<std::string> add{"-c", "protocol.file.allow=always"};
        std::ranges::copy(tortilla::submodule_add_args({.url = lib, .path = "libs/lib"}),
                          std::back_inserter(add));
        check(tortilla::run_git(super, add).ok(), "submodule add: runs");
        sh(in(super) + "commit -qm 'add lib'");
        auto listed = [](const std::string& dir)
        {
            auto r = tortilla::repo::open(dir);
            return r ? tortilla::list_submodules(*r)
                     : std::expected<std::vector<tortilla::submodule_info>, std::string>{};
        };
        const auto added = listed(super);
        check(tortilla::has_submodules(super) && added && added->size() == 1 &&
                  (*added)[0].path == "libs/lib" && (*added)[0].url == lib &&
                  (*added)[0].initialized && (*added)[0].checked_out,
              "submodules: the one added, initialized and checked out");

        sh("git clone -q '" + super + "' '" + copy + "'");
        const auto cloned = listed(copy);
        check(cloned && cloned->size() == 1 && !(*cloned)[0].initialized &&
                  !(*cloned)[0].checked_out,
              "submodules: a clone's, not yet initialized");
        std::vector<std::string> update{"-c", "protocol.file.allow=always"};
        std::ranges::copy(tortilla::submodule_update_args({}, {"libs/lib"}),
                          std::back_inserter(update));
        check(tortilla::run_git(copy, update).ok() &&
                  std::filesystem::exists(copy + "/libs/lib/lib.txt"),
              "submodule update: initializes and checks out");
        const auto updated = listed(copy);
        check(updated && updated->size() == 1 && (*updated)[0].initialized &&
                  (*updated)[0].checked_out,
              "submodules: initialized and checked out after the update");
        check(tortilla::run_git(copy, tortilla::submodule_sync_args(true)).ok(),
              "submodule sync: runs");
    }

    // A repository uses Git LFS by its attributes, nested ones too, whether
    // or not git-lfs is installed (no filter is set up here).
    {
        const std::string dir = std::string(argv[1]) + "/lfs-attributes";
        std::filesystem::create_directories(dir + "/assets");
        sh("git init -q '" + dir + "'");
        sh("printf 'x' > '" + dir + "/a.txt' && cd '" + dir + "' && git add a.txt");
        check(!tortilla::uses_lfs(dir), "LFS: a repository without the lfs filter");
        sh("printf '*.bin filter=lfs diff=lfs merge=lfs -text\\n' > '" + dir +
           "/assets/.gitattributes'");
        sh("printf 'x' > '" + dir + "/assets/b.bin' && cd '" + dir + "' && git add .");
        check(tortilla::uses_lfs(dir), "LFS: a nested .gitattributes's filter=lfs");
        check(!tortilla::uses_lfs(dir + "/missing"), "LFS: no repository");
    }

    // Git LFS, where git-lfs is installed: Tortilla's git does the LFS part
    // itself. A clone and a push move the files, the working tree lists see
    // a file as git does, and a revision's file is the file, not its pointer.
    if (auto v = rap::sys::process::run("git", std::vector<std::string>{"lfs", "version"});
        !v || v->exit_code != 0)
        std::printf("skip Git LFS: git-lfs isn't installed\n");
    else
    {
        const std::string base = std::string(argv[1]) + "/lfs";
        const std::string origin = base + "/origin.git";
        const std::string seed = base + "/seed";
        const std::string work = base + "/work";
        std::filesystem::create_directories(base);
        // The filters as `git lfs install` puts them in the user's config,
        // which the test leaves alone.
        const std::string lfs = " -c filter.lfs.process='git-lfs filter-process'"
                                " -c filter.lfs.required=true"
                                " -c 'filter.lfs.clean=git-lfs clean -- %f'"
                                " -c 'filter.lfs.smudge=git-lfs smudge -- %f' ";
        auto in = [](const std::string& dir)
        { return "cd '" + dir + "' && git -c user.name=Ada -c user.email=ada@example.com "; };
        sh("git init -q --bare -b main '" + origin + "'");
        sh("git clone -q" + lfs + "'" + origin + "' '" + seed + "' 2>&1");
        sh(in(seed) + "lfs install --local >/dev/null");
        sh(in(seed) + "lfs track '*.bin' >/dev/null");
        sh("printf 'one\\000binary' > '" + seed + "/a.bin'");
        sh(in(seed) + "add . && " + in(seed) + "commit -qm one");
        sh("printf 'two\\000binary!' > '" + seed + "/a.bin'");
        sh(in(seed) + "commit -qam two && " + in(seed) + "push -q origin HEAD:main 2>&1");
        sh("git clone -q" + lfs + "'" + origin + "' '" + work + "' 2>&1");
        auto read = [](const std::string& path)
        {
            std::ifstream in(path, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), {});
        };
        using namespace std::string_literals;
        check(read(work + "/a.bin") == "two\0binary!"s,
              "LFS: a clone checks out the file, not its pointer");
        check(tortilla::uses_lfs(work) && tortilla::lfs_installed() && !tortilla::lfs_missing(work),
              "LFS: nothing missing with git-lfs installed");
        check(tortilla::run_git(work, {"show", "HEAD:a.bin"}, tortilla::git_output::stdout_only)
                  .output.starts_with("version https://git-lfs"),
              "LFS: the commit holds a pointer");
        check(tortilla::revision_file(work, "HEAD~1", "a.bin").output == "one\0binary"s,
              "LFS: revision_file gives an older revision's file");
        check(tortilla::load_working_tree(work, {}).files.empty(),
              "LFS: a fresh clone has no changes");
        sh("touch -d 2001-01-01 '" + work + "/a.bin'");
        check(tortilla::load_working_tree(work, {}).files.empty(),
              "LFS: a touched file is unchanged");
        sh("printf 'three' > '" + work + "/a.bin'");
        const auto changed = tortilla::load_working_tree(work, {}).files;
        check(changed.size() == 1 && changed[0].path == "a.bin" && changed[0].status == 'M',
              "LFS: an edited file is modified");
        sh(in(work) + "commit -qam three && " + in(work) + "push -q origin HEAD:main 2>&1");
        size_t objects = 0;
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(origin + "/lfs/objects", ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
            objects += it->is_regular_file();
        check(objects == 3, "LFS: a push uploads the new file to the remote's LFS store");
    }

    // Badges on file manager icons: from git's answers, then a real repository.
    {
        using tortilla::badge;
        using namespace std::string_literals;
        const auto b = tortilla::repo_badges::build("a.txt\0src/x.cpp\0src/y.cpp\0src/deep/z.h\0"s,
                                                    " M src/x.cpp\0R  src/new.cpp\0src/y.cpp\0"s);
        check(b.of("a.txt") == badge::clean && b.of("src/deep/z.h") == badge::clean,
              "badges: tracked and unchanged files are clean");
        check(b.of("src/x.cpp") == badge::modified && b.of("src/new.cpp") == badge::added,
              "badges: modified, and a rename's new name added");
        check(b.of("src/deep") == badge::clean && b.of("src") == badge::modified &&
                  b.of("src/") == badge::modified && b.of("") == badge::modified,
              "badges: a folder sums up what's inside it");
        check(b.of("nope.txt") == badge::none && b.of("srcs") == badge::none,
              "badges: untracked paths have none");
        const auto u = tortilla::repo_badges::build("a.txt\0src/x.cpp\0docs/d.md\0"s,
                                                    "?? src/new.cpp\0?? build/\0"s);
        check(u.untracked("src/new.cpp") && u.untracked("build") &&
                  u.untracked("build/out/o.obj") && u.untracked("src") && u.untracked(""),
              "badges: untracked files, a folder git collapsed, and what holds them");
        check(!u.untracked("docs") && !u.untracked("a.txt") && !u.untracked("src/x.cpp") &&
                  u.of("src") == badge::clean && u.of("src/new.cpp") == badge::none,
              "badges: untracked files aren't changes, nor badged");

        const std::string r = std::string(argv[1]) + "/badges";
        auto in = [&]
        { return "cd '" + r + "' && git -c user.name=Ada -c user.email=ada@example.com "; };
        sh("git init -q -b main '" + r + "' && mkdir -p '" + r + "/lib/sub' '" + r + "/docs'");
        sh("cd '" + r +
           "' && echo a > a.txt && echo m > lib/m.txt && echo c > lib/sub/c.txt && "
           "echo d > docs/d.txt && echo k > keep.txt && " +
           in() + "add . && " + in() + "commit -qm one");
        sh(in() + "checkout -qb other && echo theirs > '" + r + "/keep.txt' && " + in() +
           "commit -qam theirs && " + in() + "checkout -q main && echo ours > '" + r +
           "/keep.txt' && " + in() + "commit -qam ours");
        sh(in() + "merge -q other >/dev/null 2>&1 || true");
        sh("echo changed >> '" + r + "/lib/m.txt' && echo new > '" + r + "/lib/sub/n.txt' && " +
           in() + "add lib/sub/n.txt && echo stray > '" + r + "/stray.txt'");
        const auto live = tortilla::load_badges(r);
        check(live.has_value(), "badges: git answers in a real repository");
        if (live)
        {
            check(live->of("a.txt") == badge::clean && live->of("docs") == badge::clean &&
                      live->of("docs/d.txt") == badge::clean,
                  "badges: clean files and folders");
            check(live->of("lib/m.txt") == badge::modified &&
                      live->of("lib/sub/n.txt") == badge::added &&
                      live->of("keep.txt") == badge::conflicted,
                  "badges: modified, added and conflicted files");
            check(live->of("lib/sub") == badge::modified && live->of("lib") == badge::modified &&
                      live->of("") == badge::conflicted,
                  "badges: folders take the strongest inside, conflicted over modified");
            check(live->of("stray.txt") == badge::none && live->untracked("stray.txt") &&
                      live->untracked("") && !live->untracked("docs"),
                  "badges: an untracked file has none, but is known");
        }
    }

    // git svn's commits: a "git-svn-id:" line of their own marks them.
    check(tortilla::in_svn("Fix it\n\ngit-svn-id: https://svn.example/repo/trunk@42 "
                           "1a2b3c4d-0000-0000-0000-000000000000\n") &&
              !tortilla::in_svn("Fix it\n\nMentions git-svn-id: in passing\n") &&
              !tortilla::in_svn("Plain commit\n"),
          "svn: a commit in SVN by its git-svn-id line");

    // The badges' change stream (cache/badge_changes.h): what an asker
    // hears, from where it last heard, and when it must draw everything.
    {
        tortilla::badge_changes changes(3);
        // The answers kept: what's heard views them (a deque's elements stay
        // where they are as more come).
        std::deque<std::string> answers;
        auto ask = [&](std::string_view run, uint64_t next)
        {
            answers.push_back(changes.answer(tortilla::changes_request(run, next).substr(8)));
            return tortilla::read_changes(answers.back());
        };
        auto start = ask("", 0);
        check(start && !start->all && start->paths.empty() && start->next == 1,
              "badge changes: nothing yet");
        changes.add({"/r/a", "/r/b"});
        auto first = ask(start->run, start->next);
        check(first && !first->all &&
                  first->paths == std::vector<std::string_view>{"/r/a", "/r/b"} && first->next == 3,
              "badge changes: the paths since");
        changes.add({"/r/c"});
        auto second = ask(first->run, first->next);
        check(second && !second->all && second->paths == std::vector<std::string_view>{"/r/c"},
              "badge changes: only what's new");
        changes.add({"/r/d", "/r/e"});
        auto behind = ask(start->run, start->next);
        check(behind && behind->all && behind->next == 6,
              "badge changes: further behind than kept, everything again");
        auto other = ask("another-run", 1);
        check(other && other->all, "badge changes: another run's asker draws everything again");
        auto future = ask(first->run, 99);
        check(future && future->all, "badge changes: a number this run never gave");
        changes.add({"/r/tab\there"});
        auto odd = ask(second->run, 6);
        check(odd && odd->all, "badge changes: a path the line can't carry, everything again");
        auto v2 = tortilla::read_changes(changes.answer("2 - 0"));
        check(v2 && v2->all, "badge changes: a later protocol's asker draws everything");
        check(!tortilla::read_changes("") && !tortilla::read_changes("x y") &&
                  !tortilla::read_changes("r 1 2"),
              "badge changes: an answer that isn't one");
    }

    // The badges' cache: the channel it answers on, and a repository it
    // loads in the background and watches for changes.
    {
        using tortilla::badge;
        const std::string name =
            "test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        std::thread(
            [name]
            {
                // "big" is answered with more than any pipe or socket holds
                // unread, so an asker that doesn't read leaves it stuck.
                (void)tortilla::channel::serve(
                    name, [](std::string_view q)
                    { return q == "big" ? std::string(8 << 20, 'x') : "got " + std::string(q); });
            })
            .detach();
        std::expected<std::string, tortilla::channel::ask_error> answer;
        for (int i = 0; i < 50; ++i)
        {
            answer = tortilla::channel::ask(name, "hello", std::chrono::milliseconds(500));
            if (answer || answer.error() != tortilla::channel::ask_error::no_server) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(answer && *answer == "got hello", "cache channel: a question answered");
        check(!tortilla::channel::ask(name + "-none", "x", std::chrono::milliseconds(200)) &&
                  tortilla::channel::ask(name + "-none", "x", std::chrono::milliseconds(200))
                          .error() == tortilla::channel::ask_error::no_server,
              "cache channel: no server is said so");

        // Askers that stall: one connected that sends nothing, one that asks
        // and never reads. Neither holds up the next question, and each is
        // let go after channel::k_serve_wait, on every platform.
        {
            using tortilla::test::raw_client;
            using namespace std::chrono_literals;
            const std::string at = tortilla::channel::address(name);
            {
                raw_client idle(at);
                std::this_thread::sleep_for(50ms);
                auto after = tortilla::channel::ask(name, "after idle", 200ms);
                check(idle.connected() && after && *after == "got after idle",
                      "cache channel: an idle asker doesn't hold up the next");
                check(idle.let_go(tortilla::channel::k_serve_wait * 3),
                      "cache channel: an idle asker is let go");
            }
            {
                raw_client deaf(at);
                const bool asked = deaf.send("big\n");
                std::this_thread::sleep_for(50ms);
                auto after = tortilla::channel::ask(name, "after deaf", 200ms);
                check(asked && after && *after == "got after deaf",
                      "cache channel: an asker that never reads doesn't hold up the next");
            }
            {
                // More stalled than are served at once, idle and deaf: they're
                // let go, and the next question is answered after all.
                std::vector<std::unique_ptr<raw_client>> stalled;
                for (int i = 0; i < tortilla::channel::k_serve_clients + 2; ++i)
                {
                    stalled.push_back(std::make_unique<raw_client>(at));
                    if (i % 2) stalled.back()->send("big\n");
                }
                auto after =
                    tortilla::channel::ask(name, "after many", tortilla::channel::k_serve_wait * 6);
                check(after && *after == "got after many",
                      "cache channel: every slot stalled, the stalled are let go in time");
            }
        }

        const std::string r = std::string(argv[1]) + "/badge-cache";
        sh("git init -q -b main '" + r + "' && mkdir '" + r + "/src' && echo a > '" + r +
           "/src/a.txt' && cd '" + r +
           "' && git -c user.name=Ada -c user.email=ada@example.com add . && git -c "
           "user.name=Ada -c user.email=ada@example.com commit -qm one");
        std::mutex m;
        std::vector<std::filesystem::path> redrawn;
        const auto summaries = std::filesystem::path(argv[1]) / "badge-summaries";
        tortilla::badge_cache cache(
            [&](const std::vector<std::filesystem::path>& paths)
            {
                std::lock_guard lock(m);
                redrawn.insert(redrawn.end(), paths.begin(), paths.end());
            },
            summaries);
        const auto file = std::filesystem::path(r) / "src" / "a.txt";
        check(cache.ask(file) == badge::none,
              "badge cache: nothing until the repository is loaded");
        auto wait_for = [&](badge want)
        {
            for (int i = 0; i < 100 && cache.ask(file) != want; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            return cache.ask(file) == want;
        };
        check(wait_for(badge::clean), "badge cache: loaded in the background, clean");
        {
            const auto st = cache.look(file);
            check(st.b == badge::clean && st.current && !st.untracked,
                  "badge cache: a loaded repository's answer is current");
        }
        check(cache.ask(std::filesystem::path(r) / "src") == badge::clean &&
                  cache.ask(std::filesystem::path(r)) == badge::clean,
              "badge cache: its folders and the top");
        check(cache.ask(std::filesystem::path(argv[1])) == badge::none,
              "badge cache: outside a repository, none");
        {
            std::lock_guard lock(m);
            redrawn.clear();
        }
        sh("echo more >> '" + rap::sys::path_to_utf8(file) + "'");
        check(wait_for(badge::modified), "badge cache: an edit seen by its watch");
        bool told = false;
        for (int i = 0; i < 40 && !told; ++i)
        {
            {
                std::lock_guard lock(m);
                told = std::ranges::find(redrawn, file) != redrawn.end();
            }
            if (!told) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        check(told, "badge cache: the changed file is reported for redrawing");
        check(tortilla::answer_cache_request(cache, "badge " + rap::sys::path_to_utf8(file)) ==
                  std::to_string(int(badge::modified)),
              "badge cache: the request's answer");
        // The change stream the Linux extensions ask: the edited file, told
        // to an asker new to the cache, then nothing more until it changes.
        {
            tortilla::badge_changes changes;
            changes.add({rap::sys::path_to_utf8(file)});
            const std::string a =
                tortilla::answer_cache_request(cache, tortilla::changes_request("", 0), &changes);
            const auto heard = tortilla::read_changes(a);
            check(heard && heard->run == changes.run() && !heard->all &&
                      heard->paths == std::vector<std::string_view>{rap::sys::path_to_utf8(file)},
                  "badge changes: a new asker hears this run's changes");
            const auto again = tortilla::read_changes(tortilla::answer_cache_request(
                cache, tortilla::changes_request(heard->run, heard->next), &changes));
            check(again && !again->all && again->paths.empty() && again->next == heard->next,
                  "badge changes: nothing new, nothing told");
            check(tortilla::answer_cache_request(cache, "changes 1 - 0") == "?" &&
                      !tortilla::read_changes("?"),
                  "badge changes: a cache without them says it doesn't know");
        }
        check(tortilla::answer_cache_request(cache, "states\t" + rap::sys::path_to_utf8(file) +
                                                        "\t" + std::string(argv[1])) ==
                  std::to_string(int(badge::modified)) + " 1 0;0 0 0",
              "badge cache: a selection's states in one request");

        // A repository seen only from outside: its folder's summary, from a
        // plain status, without loading the repository.
        const std::string other = std::string(argv[1]) + "/badge-cache-other";
        sh("git init -q -b main '" + other + "' && echo o > '" + other + "/o.txt' && cd '" + other +
           "' && git -c user.name=Ada -c user.email=ada@example.com add . && git -c "
           "user.name=Ada -c user.email=ada@example.com commit -qm one && echo x >> o.txt");
        const std::filesystem::path other_root(other), other_file = other_root / "o.txt";
        check(cache.ask(other_root) == badge::none, "badge cache: an unknown repository, none yet");
        for (int i = 0; i < 100 && cache.ask(other_root) != badge::modified; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        check(cache.ask(other_root) == badge::modified,
              "badge cache: a repository's folder from its summary");
        check(cache.ask(other_file) == badge::none,
              "badge cache: the summary didn't load the repository");
        tortilla::badge_cache later([](const std::vector<std::filesystem::path>&) {}, summaries);
        check(later.ask(other_root) == badge::modified,
              "badge cache: summaries remembered across runs");

        // A linked worktree keeps its index and HEAD in the repository's
        // .git, outside it: a commit there changes no file in the tree, and
        // is seen by watching those too.
        const std::string linked = std::string(argv[1]) + "/badge-cache-linked";
        sh("cd '" + r + "' && git worktree add -q -b side '" + linked + "' && echo b > '" + linked +
           "/src/a.txt'");
        const auto linked_file = std::filesystem::path(linked) / "src" / "a.txt";
        auto settles_on = [&](badge want)
        {
            for (int i = 0; i < 100; ++i)
            {
                const auto st = cache.look(linked_file);
                if (st.b == want && st.current) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            return false;
        };
        check(settles_on(badge::modified), "badge cache: a linked worktree's edit");
        sh("cd '" + linked +
           "' && git -c user.name=Ada -c user.email=ada@example.com commit -qam two");
        check(settles_on(badge::clean), "badge cache: a commit in a linked worktree is seen");
    }

    // The Show menu's branch filter: hide patterns and pins.
    {
        using tortilla::glob_match;
        check(glob_match("dependabot/*", "dependabot/npm/x") && glob_match("*", "") &&
                  glob_match("re?ovate/*-x", "renovate/a-x") &&
                  !glob_match("dependabot/*", "dependabot") && !glob_match("a*b", "acbd") &&
                  glob_match("*a*b*", "xxaxxbxx"),
              "branch filter: glob patterns, * across slashes");
        const tortilla::ref remote{.name = "origin/dependabot/npm/x",
                                   .full_name = "refs/remotes/origin/dependabot/npm/x",
                                   .kind = tortilla::ref_kind::remote_branch};
        const tortilla::ref tag{.name = "dependabot/v1",
                                .full_name = "refs/tags/dependabot/v1",
                                .kind = tortilla::ref_kind::tag};
        check(tortilla::hidden_by(remote, {"dependabot/*"}) &&
                  tortilla::hidden_by(remote, {"origin/dependabot/*"}) &&
                  !tortilla::hidden_by(remote, {"renovate/*"}) && !tortilla::hidden_by(tag, {"*"}),
              "branch filter: a remote branch hidden with or without its remote; tags never");
        tortilla::ref current{.name = "topic",
                              .full_name = "refs/heads/topic",
                              .kind = tortilla::ref_kind::local_branch,
                              .current = true};
        check(tortilla::is_pinned(current, {"HEAD"}) &&
                  tortilla::is_pinned(remote, {remote.full_name}) &&
                  !tortilla::is_pinned(remote, {"HEAD"}),
              "branch filter: pinned by name, or as HEAD");
        check(tortilla::preset_from_key(tortilla::preset_key(tortilla::show_preset::mine)) ==
                      tortilla::show_preset::mine &&
                  tortilla::preset_from_key("nonsense") == tortilla::show_preset::current,
              "branch filter: presets saved by name");
    }

    // Presets, pins, My branches, worktree branches, and the tips-only and
    // not-merged walks, on a repository made for them:
    //   main: m1 - m2 ------------- M (merge of `merged`)   = origin/main
    //   theirs: m2 - t1 - t2 (someone else's)
    //   buried: m2 - b1 (mine) - b2 (someone else's, the tip)
    //   merged: m2 - x1 (mine), merged into main
    //   aliased: m2 - a1 (mine under an old address the .mailmap maps)
    //   fresh: made by me at M, no commits; wt: checked out in a worktree
    {
        const std::string dir = std::string(argv[1]) + "/branch-filter";
        // Each identity in the environment too: CI exports GIT_AUTHOR_EMAIL
        // and GIT_COMMITTER_EMAIL, which outrank user.email.
        auto as = [&](const char* name, const char* email)
        {
            return std::string("GIT_AUTHOR_NAME=") + name + " GIT_AUTHOR_EMAIL=" + email +
                   " GIT_COMMITTER_NAME=" + name + " GIT_COMMITTER_EMAIL=" + email + " git -C '" +
                   dir + "' -c user.name=" + name + " -c user.email=" + email + " ";
        };
        const std::string me = as("Me", "me@example.com");
        const std::string other = as("Other", "other@example.com");
        const std::string old_me = as("Me", "me@old.example");
        sh("git init -q -b main '" + dir + "'");
        sh("git -C '" + dir + "' config user.email me@example.com");
        sh("printf 'Me <me@example.com> <me@old.example>\\n' > '" + dir + "/.mailmap'");
        sh(me + "add .mailmap && " + me + "commit -qm m1 && " + me +
           "commit -q --allow-empty -m m2");
        sh(me + "branch theirs && " + me + "branch buried && " + me + "branch merged && " + me +
           "branch aliased");
        sh(other + "checkout -q theirs && " + other + "commit -q --allow-empty -m t1 && " + other +
           "commit -q --allow-empty -m t2");
        sh(me + "checkout -q buried && " + me + "commit -q --allow-empty -m b1 && " + other +
           "commit -q --allow-empty -m b2");
        sh(old_me + "checkout -q aliased && " + old_me + "commit -q --allow-empty -m a1");
        sh(me + "checkout -q merged && " + me + "commit -q --allow-empty -m x1");
        sh(me + "checkout -q main && " + me + "merge -q --no-ff merged -m M");
        sh(me + "branch fresh");
        sh(me + "remote add up https://example.com/u.git && " + me +
           "remote add origin https://example.com/o.git");
        sh(me + "update-ref refs/remotes/origin/main main && " + me +
           "symbolic-ref refs/remotes/origin/HEAD refs/remotes/origin/main");
        sh(me + "update-ref refs/remotes/up/master main~1");
        sh(me + "worktree add -q -b wt '" + dir + "-wt' main");

        auto r = tortilla::repo::open(dir);
        check(r.has_value(), "branch filter: the repository opens");
        if (r)
        {
            const auto rev = [&](const char* name) { return *r->resolve(name); };
            check(
                tortilla::remote_defaults(*r) ==
                    std::vector<std::string>{"refs/remotes/origin/main", "refs/remotes/up/master"},
                "pins: each remote's default, origin's from its HEAD, up's master");
            check(tortilla::default_pins(*r) == std::vector<std::string>{"HEAD",
                                                                         "refs/remotes/origin/main",
                                                                         "refs/remotes/up/master"},
                  "pins: HEAD and the remotes' defaults by default");
            check(tortilla::merge_base_branch(*r, {}, {"up"}) == "refs/remotes/up/master" &&
                      tortilla::merge_base_branch(*r, {}, {}) == "refs/remotes/origin/main",
                  "not merged: the leading remote's main, else origin's");

            const tortilla::ref_map refs = r->refs();
            auto find = [&](std::string_view full) -> const tortilla::ref*
            {
                for (auto& [id, labels] : refs)
                    for (const tortilla::ref& x : labels)
                        if (x.full_name == full) return &x;
                return nullptr;
            };
            const tortilla::ref* wt = find("refs/heads/wt");
            const tortilla::ref* origin_main = find("refs/remotes/origin/main");
            const tortilla::ref* fresh = find("refs/heads/fresh");
            check(wt && wt->worktree.ends_with("branch-filter-wt") && fresh &&
                      fresh->worktree.empty() && find("refs/heads/main") &&
                      find("refs/heads/main")->worktree.empty(),
                  "worktrees: a branch checked out in another worktree says where");
            check(origin_main && origin_main->remote_default && find("refs/remotes/up/master") &&
                      find("refs/remotes/up/master")->remote_default,
                  "labels: each remote's default branch marked");

            // My branches.
            const tortilla::identity id(
                *r,
                {{.kind = tortilla::forge_kind::github, .host = "github.com", .login = "Me-gh"}});
            check(id.matches("ME@example.com") && id.matches("me@old.example") &&
                      id.matches("me-gh@users.noreply.github.com") &&
                      id.matches("123+me-gh@users.noreply.github.com") &&
                      !id.matches("x+me-gh@users.noreply.github.com") &&
                      !id.matches("other@example.com"),
                  "my branches: me by config, mailmap and GitHub noreply addresses");
            const std::optional<tortilla::oid> base = r->resolve("refs/remotes/origin/main");
            auto mine = [&](const char* name)
            {
                const tortilla::ref* b = find(std::string("refs/heads/") + name);
                return b && tortilla::branch_is_mine(*r, *b, rev(name), base, id);
            };
            check(mine("buried"), "my branches: my commit under someone else's tip");
            check(!mine("theirs"), "my branches: not someone else's");
            check(mine("fresh"), "my branches: made here, no commits yet");
            check(!mine("merged"), "my branches: not once merged");
            check(mine("aliased"), "my branches: authored under an address the mailmap maps");
            check(!mine("main"), "my branches: not main itself");

            auto choose =
                [&](tortilla::branch_filter f, tortilla::pr_branches prs = {.known = true})
            {
                return tortilla::choose_branches(
                    f, refs, r->head_id(), prs,
                    [&](const tortilla::ref& b, const tortilla::oid& tip)
                    { return tortilla::branch_is_mine(*r, b, tip, base, id); });
            };
            const auto mine_choice =
                choose({.preset = tortilla::show_preset::mine, .pins = {"HEAD"}});
            check(mine_choice.shown_names ==
                      std::vector<std::string>{"refs/heads/aliased", "refs/heads/buried",
                                               "refs/heads/fresh", "refs/heads/wt"},
                  "presets: My branches");
            const auto pulls =
                choose({.preset = tortilla::show_preset::pull_requests},
                       {.known = true, .all = {"refs/remotes/origin/main"}, .mine = {}});
            check(pulls.shown_names == std::vector<std::string>{"refs/remotes/origin/main"} &&
                      !pulls.waiting,
                  "presets: pull requests' branches");
            const auto local = choose({.preset = tortilla::show_preset::local,
                                       .pins = {"refs/remotes/up/master", "refs/heads/theirs"},
                                       .hidden = {"the*", "bur*"}});
            check(std::ranges::find(local.shown_names, "refs/heads/buried") ==
                          local.shown_names.end() &&
                      std::ranges::find(local.shown_names, "refs/heads/theirs") !=
                          local.shown_names.end() &&
                      std::ranges::find(local.shown_names, "refs/heads/main") !=
                          local.shown_names.end() &&
                      local.hidden == 1 && local.pins_added == 1 &&
                      local.pinned == std::vector{rev("main~1")},
                  "presets: local, less what's hidden (a pin wins), plus a pin");
            const auto waiting = choose({.preset = tortilla::show_preset::pull_requests,
                                         .pins = {"refs/remotes/origin/main"}},
                                        {.known = false});
            check(waiting.waiting && waiting.shown == std::vector{rev("main")} &&
                      waiting.pinned.empty(),
                  "presets: pull requests before the forge answers, the pins in full");
            const auto all = choose({.preset = tortilla::show_preset::all, .pins = {"HEAD"}});
            check(all.pins_added == 0 && all.shown.size() == 6, "presets: all, HEAD in it already");

            auto walk = [&](tortilla::walk_options o)
            {
                std::vector<tortilla::commit> out;
                (void)r->walk(o,
                              [&](tortilla::commit&& c)
                              {
                                  out.push_back(std::move(c));
                                  return true;
                              });
                return out;
            };
            auto has = [](const std::vector<tortilla::commit>& cs, const tortilla::oid& id) {
                return std::ranges::any_of(cs,
                                           [&](const tortilla::commit& c) { return c.id == id; });
            };
            auto get = [](const std::vector<tortilla::commit>& cs, const tortilla::oid& id)
            { return std::ranges::find(cs, id, &tortilla::commit::id); };

            // Branch tips only: the labelled commits, and where they part
            // and join. b1 (mine, under b2) and t1 go; m2, where they all
            // part, stays; b2's parent is m2 now.
            std::vector<tortilla::oid> labelled;
            for (auto& [c, labels] : refs) labelled.push_back(c);
            const auto full = walk({.refs = tortilla::walk_refs::all});
            const auto tips =
                walk({.refs = tortilla::walk_refs::all, .tips_only = true, .decorated = labelled});
            const auto b2 = get(tips, rev("buried"));
            check(tips.size() < full.size() && !has(tips, rev("buried~1")) &&
                      !has(tips, rev("theirs~1")) && has(tips, rev("main~1")) && b2 != tips.end() &&
                      b2->parents == std::vector{rev("main~1")} && has(tips, rev("main")),
                  "tips only: the labels, the fork between them, parents rewritten");

            // Only what's not merged into main: theirs and buried down to m2,
            // shown without parents; nothing of main's but that.
            const auto unmerged = walk({.refs = tortilla::walk_refs::tips,
                                        .tips = {rev("theirs"), rev("buried")},
                                        .unmerged_into = rev("main")});
            const auto m2 = get(unmerged, rev("main~1"));
            check(unmerged.size() == 5 && m2 != unmerged.end() && m2->parents.empty() &&
                      !has(unmerged, rev("main~2")),
                  "not merged: each branch down to its merge base, no further");
            const auto merged_tip = walk({.refs = tortilla::walk_refs::tips,
                                          .tips = {rev("merged")},
                                          .unmerged_into = rev("main")});
            check(merged_tip.size() == 1 && merged_tip.front().id == rev("merged"),
                  "not merged: a merged branch is its tip alone");

            // A pin: main's tip on theirs' history, joined where they part.
            const auto pinned = walk({.rev = "theirs", .sparse_tips = {rev("main")}});
            const auto main_tip = get(pinned, rev("main"));
            check(main_tip != pinned.end() && main_tip->parents == std::vector{rev("main~1")} &&
                      !has(pinned, rev("merged")) && has(pinned, rev("theirs~1")) &&
                      has(pinned, rev("main~2")),
                  "pins: a pinned branch's tip, joined to the rest without its own history");
            const auto pins_only = walk({.refs = tortilla::walk_refs::tips});
            check(pins_only.empty(), "pins: a tips walk with nothing to walk is empty");

            // Show log of a..b and a...b: theirs and buried each have two
            // commits on m2.
            const auto range = walk({.rev = "main..theirs"});
            check(range.size() == 2 && has(range, rev("theirs")) && has(range, rev("theirs~1")),
                  "range: a..b is b's history less a's");
            const auto symmetric = walk({.rev = "theirs...buried"});
            check(symmetric.size() == 4 && has(symmetric, rev("buried~1")) &&
                      has(symmetric, rev("theirs")) && !has(symmetric, rev("main~1")),
                  "range: a...b is both less their merge base");
            check(walk({.rev = "theirs..theirs"}).empty(), "range: a..a is empty");
        }
    }

    // The log's sync: a bare "remote", a clone of it, then commits on the
    // remote the clone hasn't fetched.
    {
        using namespace tortilla;
        const std::string root = std::string(argv[1]) + "/sync";
        const std::string bare = root + "/remote.git", seed = root + "/seed",
                          clone = root + "/clone";
        const std::string id = "-c user.name=Ada -c user.email=ada@example.com ";
        const std::string s = "git -C '" + seed + "' " + id, c = "git -C '" + clone + "' " + id;
        sh("git init -q --bare -b main '" + bare + "' && git init -q -b main '" + seed + "'");
        sh(s + "commit -q --allow-empty -m one && " + s + "remote add origin '" + bare + "'");
        for (const char* b : {"feature", "other", "feature2", "gone-branch"}) sh(s + "branch " + b);
        sh(s + "push -q origin main feature other feature2 gone-branch");
        sh("git clone -q '" + bare + "' '" + clone + "'");
        // Local branches: two to move on, one with work of its own, one in
        // another worktree.
        sh(c + "branch -q --track feature origin/feature && " + c +
           "branch -q --track stale origin/other && " + c +
           "branch -q --track mine origin/main && " + c +
           "branch -q --track topic origin/main && " + c +
           "branch -q --track wt origin/feature2 && " + c + "worktree add -q '" + root + "/wt' wt");
        sh(c + "checkout -q mine && " + c + "commit -q --allow-empty -m mine && " + c +
           "checkout -q main");
        // The remote moves on.
        sh(s + "commit -q --allow-empty -m two");
        for (const char* b : {"feature", "other", "feature2"}) sh(s + "branch -f " + b);
        sh(s + "branch newbranch && " + s +
           "push -q -f origin main feature other feature2 newbranch :gone-branch");
        const std::string remote_main = resolve(seed, "main");
        const std::string before_main = resolve(clone, "origin/main");

        const git_result listed = run_git(clone, {"ls-remote", "--heads", "origin"});
        const remote_tips theirs =
            parse_ls_remote("warning: --heads is deprecated\n" + listed.output);
        check(listed.ok() && theirs.branches.size() == 5 && theirs.complete &&
                  std::ranges::any_of(theirs.branches, [&](const branch_tip& b)
                                      { return b.name == "main" && b.sha == remote_main; }),
              "sync: ls-remote's branches, its warnings skipped");
        check(parse_ls_remote("abc\trefs/heads/x\n" + std::string(40, 'a') + "\trefs/tags/v1\n")
                  .branches.empty(),
              "sync: ls-remote's tags and junk aren't branches");

        const auto ours = local_tips(clone, {"origin"});
        const remote_changes changes = compare_tips("origin", theirs, ours.at("origin"));
        check(changes.moved == std::vector<std::string>{"feature", "feature2", "main", "other"} &&
                  changes.added == std::vector<std::string>{"newbranch"} &&
                  changes.deleted == std::vector<std::string>{"gone-branch"},
              "sync: moved, new and deleted branches against refs/remotes");
        check(changes_text(changes) ==
                  "origin: feature moved, feature2 moved, main moved, other moved, newbranch new, "
                  "gone-branch deleted",
              "sync: the changes in words");
        remote_tips partial = theirs;
        partial.complete = false;
        check(compare_tips("origin", partial, ours.at("origin")).deleted.empty(),
              "sync: a partial list deletes nothing");
        check(compare_tips("origin", theirs,
                           local_tips(clone, {"origin"}, "refs/prefetch/").at("origin"))
                      .added.size() == 5,
              "sync: nothing prefetched yet");

        // The download ahead of a click: refs/prefetch only.
        const git_result pre =
            run_git(clone, prefetch_args("origin"), git_output::all, git_prompts::never);
        check(pre.ok() && resolve(clone, "origin/main") == before_main &&
                  resolve(clone, "refs/prefetch/origin/main") == remote_main &&
                  resolve(clone, "refs/remotes/origin/gone-branch").size() == 40 &&
                  !resolve(clone, "refs/tags/v1").size(),
              "sync: a prefetch leaves refs/remotes as they were");
        check(compare_tips("origin", theirs,
                           local_tips(clone, {"origin"}, "refs/prefetch/").at("origin"))
                  .empty(),
              "sync: prefetched, nothing left to download");
        {
            auto r = repo::open(clone);
            bool none = r.has_value();
            if (r)
                for (const auto& [oid, refs] : r->refs())
                    for (const ref& x : refs)
                        none = none && !x.full_name.starts_with("refs/prefetch/");
            check(none && !walks_ref(walk_refs::all, "refs/prefetch/origin/main") &&
                      walks_ref(walk_refs::all, "refs/remotes/origin/main"),
                  "sync: prefetched refs are no labels, and not walked");
        }

        // After the real fetch: what can be fast-forwarded.
        const auto fetched = fetch_remotes(clone, {"origin"});
        check(fetched.at("origin").failure == fetch_failure::none &&
                  resolve(clone, "origin/main") == remote_main,
              "sync: the fetch");
        const auto targets = fast_forward_targets(clone);
        std::vector<std::string> names;
        for (const fast_forward& f : targets) names.push_back(f.branch);
        std::ranges::sort(names);
        check(names == std::vector<std::string>{"feature", "stale"},
              "sync: behind branches move, under another name too; diverged, current, other "
              "worktrees' and a feature branch tracking the remote's main stay");
        check(fast_forward_targets(clone, "origin").size() == 2 &&
                  fast_forward_targets(clone, "elsewhere").empty(),
              "sync: a remote's fetch moves only branches tracking it");
        {
            const auto args = fetch_args("origin");
            check(std::ranges::find(args, "--no-auto-maintenance") != args.end() ||
                      std::ranges::find(args, "gc.auto=0") != args.end(),
                  "sync: fetches side by side leave maintenance alone");
        }
        for (const auto& cmd : fast_forward_commands(targets)) run_git(clone, cmd);
        check(resolve(clone, "feature") == resolve(clone, "origin/feature") &&
                  resolve(clone, "stale") == resolve(clone, "origin/other") &&
                  resolve(clone, "topic") != remote_main &&
                  resolve(clone, "wt") != resolve(clone, "origin/feature2") &&
                  resolve(clone, "mine") != remote_main,
              "sync: fast-forwarded");
        const current_state cur = current_against_upstream(clone);
        check(cur.branch == "main" && cur.upstream == "origin/main" && cur.behind == 1 &&
                  cur.ahead == 0 && cur.clean,
              "sync: the current branch is behind its upstream");

        // Each remote's default is its own HEAD's, and only the branch of
        // its full name follows it: origin's HEAD naming team/main leaves a
        // local main tracking it, and a remote whose HEAD names develop
        // moves a feature branch tracking its master.
        {
            const std::string heads = root + "/heads";
            const std::string hd = "git -C '" + heads + "' " + id;
            sh(s + "branch -q -f master main && " + s + "branch -q -f develop main && " + s +
               "branch -q -f team/main main && " + s +
               "push -q -f origin master develop team/main");
            sh("git clone -q '" + bare + "' '" + heads + "' && " + hd + "checkout -q --detach && " +
               hd + "remote set-head origin team/main && " + hd + "remote add up '" + bare +
               "' && " + hd + "fetch -q up && " + hd + "remote set-head up develop");
            sh(hd + "branch -q -f main origin/main~1 && " + hd +
               "branch -q -u origin/team/main main && " + hd +
               "branch -q feature origin/main~1 && " + hd + "branch -q -u up/master feature && " +
               hd + "branch -q other origin/main~1 && " + hd + "branch -q -u up/develop other && " +
               hd + "branch -q develop origin/main~1 && " + hd + "branch -q -u up/develop develop");
            // A remote without a HEAD, with main and master: main is its
            // default, so a branch tracking its master moves, and one
            // tracking its main under another name stays.
            sh(hd + "remote add nohead '" + bare + "' && " + hd + "fetch -q nohead && (" + hd +
               "update-ref --no-deref -d refs/remotes/nohead/HEAD || true) && " + hd +
               "branch -q mfollow origin/main~1 && " + hd +
               "branch -q -u nohead/master mfollow && " + hd +
               "branch -q mtopic origin/main~1 && " + hd + "branch -q -u nohead/main mtopic");
            const std::vector<std::string> expected{"develop", "feature", "mfollow"};
            std::vector<std::string> moved;
            for (const fast_forward& f : fast_forward_targets(heads)) moved.push_back(f.branch);
            std::ranges::sort(moved);
            check(moved == expected,
                  "sync: a remote's default is its HEAD's, matched by full name; main tracking "
                  "origin/team/main stays, a feature tracking a master that isn't up's default "
                  "moves, up's develop moves only develop; without a HEAD, main is the default "
                  "and master isn't");
            if (moved != expected)
                for (const std::string& m : moved) std::printf("  moved: %s\n", m.c_str());
            check(fast_forward_targets(heads, "up").size() == 2 &&
                      fast_forward_targets(heads, "origin").empty() &&
                      fast_forward_targets(heads, "nohead").size() == 1,
                  "sync: per remote, the same");
        }

        // Remotes that can't be fetched fail, not hang.
        sh(c + "remote add nowhere '" + root + "/missing.git' && " + c +
           "remote add closed http://127.0.0.1:9/x.git && " + c + "config remote.skipped.url '" +
           bare + "' && " + c + "config remote.skipped.skipFetchAll yes");
        check(fetch_all_remotes(clone) == std::vector<std::string>{"closed", "nowhere", "origin"} ||
                  fetch_all_remotes(clone) ==
                      std::vector<std::string>{"origin", "nowhere", "closed"},
              "sync: --all's remotes, without the skipped");
        const auto failed = fetch_remotes(clone, {"nowhere", "closed"});
        check(failed.at("nowhere").failure == fetch_failure::other &&
                  failed.at("closed").failure == fetch_failure::unreachable,
              "sync: a missing repository and a closed port fail");
        check(classify_failure("fatal: could not read Username for 'https://github.com': terminal "
                               "prompts disabled")
                          .failure == fetch_failure::credentials &&
                  classify_failure("ssh: Could not resolve hostname x: Name or service not known")
                          .failure == fetch_failure::unreachable &&
                  classify_failure("git@github.com: Permission denied (publickey).").failure ==
                      fetch_failure::credentials,
              "sync: failures sorted by kind");
    }

    // "Open with..." greyed, saying why, where the desktop has no chooser.
    // The system's own isn't asked here: it would show on the desktop.
    {
        const rap::menu_item yes = tortilla::open_with_item([] {}, true, true);
        const rap::menu_item none = tortilla::open_with_item([] {}, true, false);
        const rap::menu_item deleted = tortilla::open_with_item([] {}, false, true);
        check(yes.enabled && !none.enabled && !deleted.enabled && none.label != yes.label &&
                  deleted.label == yes.label,
              "open with: greyed, with the reason, without a chooser");
    }
    // Edit conflicts' sides beside the file never take the place of a file
    // that was there, and only what was written goes afterwards.
    {
        namespace fs = std::filesystem;
        const std::string dir = std::string(argv[1]) + "/sides";
        make_conflict(dir, {"a.cpp"});
        const fs::path d(dir);
        sh("printf 'my notes\\n' > '" + dir + "/a.cpp.LOCAL.cpp'");
        auto sides = tortilla::write_conflict_sides(dir, "a.cpp");
        check(sides && slurp(d / "a.cpp.LOCAL.cpp") == "my notes\n",
              "conflict sides: a file with a side's name is left as it was");
        check(sides && sides->mine != (d / "a.cpp.LOCAL.cpp").string() &&
                  slurp(sides->mine) == "ours\n" && slurp(sides->theirs) == "theirs\n" &&
                  slurp(sides->base) == "base\n",
              "conflict sides: mine goes to a free name instead");
        if (sides) tortilla::remove_conflict_sides(*sides);
        check(slurp(d / "a.cpp.LOCAL.cpp") == "my notes\n" && sides && !fs::exists(sides->mine) &&
                  !fs::exists(sides->theirs) && !fs::exists(sides->base),
              "conflict sides: removed, but only the ones written");
    }

    // Mine and theirs: the merge tool and the conflict menu take the same
    // side, in Tortilla's rebase (a cherry-pick with its marker), git's
    // rebase, a merge and a plain cherry-pick.
    {
        auto mine_of = [&](const std::string& name, const std::string& how, bool tortilla_rebase)
        {
            const std::string dir = std::string(argv[1]) + "/sides-" + name;
            make_conflict(dir, {"f.txt"}, how);
            if (tortilla_rebase)
                sh("git -C '" + dir +
                   "' update-ref --no-deref HEAD HEAD && printf 'onto=main\\nbranch=side\\n' > '" +
                   dir + "/.git/tortilla-rebase-active'");
            auto sides = tortilla::write_conflict_sides(dir, "f.txt");
            const std::string tool = sides ? slurp(sides->mine) : "";
            if (sides) tortilla::remove_conflict_sides(*sides);
            // The stage the menu's "mine" checks out.
            const int stage = tortilla::operation_in_progress(dir).mine_stage();
            const std::string menu =
                tortilla::run_git(dir, {"show", ":" + std::to_string(stage) + ":f.txt"},
                                  tortilla::git_output::stdout_only)
                    .output;
            return std::pair{tool, menu};
        };
        auto [tool, menu] = mine_of("tortilla", "cherry-pick", true);
        check(tool == "theirs\n" && menu == tool,
              "mine: Tortilla's rebase, the picked commit's side for both");
        std::tie(tool, menu) = mine_of("rebase", "rebase", false);
        check(tool == "ours\n" && menu == tool, "mine: git's rebase, the replayed commit's side");
        std::tie(tool, menu) = mine_of("merge", "merge", false);
        check(tool == "ours\n" && menu == tool, "mine: a merge, HEAD's side");
        std::tie(tool, menu) = mine_of("pick", "cherry-pick", false);
        check(tool == "ours\n" && menu == tool, "mine: a cherry-pick, HEAD's side");
        {
            // A marker left behind while a branch is checked out: not a rebase.
            const std::string dir = std::string(argv[1]) + "/sides-stale";
            make_conflict(dir, {"f.txt"});
            sh("printf 'onto=main\\n' > '" + dir + "/.git/tortilla-rebase-active'");
            const auto op = tortilla::operation_in_progress(dir);
            check(op.operation == tortilla::repo_operation::merge && op.mine_stage() == 2,
                  "mine: a stale rebase marker doesn't swap a merge's sides");
        }
    }

    // Revert, from the file list's menu or the Revert dialog: what it
    // overwrites or removes goes to the trash first. Where the trash is can
    // be moved only on Linux (XDG_DATA_HOME); Windows' is the user's own
    // Recycle Bin, so not there.
#ifndef _WIN32
    {
        namespace fs = std::filesystem;
        const std::string dir = std::string(argv[1]) + "/revert";
        const std::string g = "git -C '" + dir + "' -c user.name=Ada -c user.email=ada@x ";
        sh("git init -q -b main '" + dir + "' && printf 'a\\n' > '" + dir +
           "/a.txt' && printf 'b\\n' > '" + dir + "/b.txt' && " + g + "add -A && " + g +
           "commit -qm one");
        sh("printf 'work\\n' > '" + dir + "/a.txt' && " + g +
           "mv b.txt c.txt && printf 'new\\n' > '" + dir + "/new.txt' && " + g + "add new.txt");
        const std::string trash = std::string(argv[1]) + "/revert-trash";
        const std::string xdg = rap::sys::env("XDG_DATA_HOME").value_or("");
        set_env("XDG_DATA_HOME", trash);
        auto changes = tortilla::load_working_tree(dir, {});
        const tortilla::revert_plan plan = tortilla::plan_revert(dir, changes.files);
        bool trashed = !!rap::sys::move_to_trash(plan.trash);
        bool ran = true;
        for (const auto& c : tortilla::revert_commands(plan))
            ran = tortilla::run_git(dir, c).ok() && ran;
        set_env("XDG_DATA_HOME", xdg);
        const fs::path d(dir), t = fs::path(trash) / "Trash" / "files";
        check(trashed && ran && slurp(d / "a.txt") == "a\n" && slurp(d / "b.txt") == "b\n" &&
                  !fs::exists(d / "c.txt") && slurp(d / "new.txt") == "new\n",
              "revert: modified and renamed files back, an added one left on disk");
        check(slurp(t / "a.txt") == "work\n" && slurp(t / "c.txt") == "b\n",
              "revert: what it overwrote and removed is in the trash");
        check(tortilla::run_git(dir, {"status", "--porcelain"}).output == "?? new.txt\n",
              "revert: nothing else changed");
    }
#endif

    // Selected names are names, not patterns: reverting "[ab].txt" leaves
    // a.txt and b.txt alone, "*.txt" only itself, ":x" is no magic.
    {
        namespace fs = std::filesystem;
        const std::string dir = std::string(argv[1]) + "/literal";
        const std::string g = "git -C '" + dir + "' -c user.name=Ada -c user.email=ada@x ";
        // Windows refuses '*' and ':' in a name: there, the brackets alone.
#ifdef _WIN32
        const std::vector<std::string> odd{"[ab].txt"};
#else
        const std::vector<std::string> odd{"[ab].txt", "*.txt", ":x"};
#endif
        std::vector<std::string> names{"a.txt", "b.txt", "c.txt"};
        names.insert(names.end(), odd.begin(), odd.end());
        // Reverted files as committed, whatever the system's core.autocrlf.
        sh("git init -q -b main '" + dir + "' && " + g + "config core.autocrlf false");
        for (const std::string& n : names) sh("printf 'one\\n' > '" + dir + "/" + n + "'");
        sh(g + "add -A && " + g + "commit -qm one");
        for (const std::string& n : names) sh("printf 'work\\n' > '" + dir + "/" + n + "'");
        const std::string trash = std::string(argv[1]) + "/literal-trash";
        const std::string xdg = rap::sys::env("XDG_DATA_HOME").value_or("");
        set_env("XDG_DATA_HOME", trash);
        std::vector<tortilla::file_change> picked;
        for (const std::string& n : odd) picked.push_back({.path = n, .status = 'M'});
        const auto plan = tortilla::plan_revert(dir, picked);
        const auto changed = tortilla::with_local_changes(dir, {"[ab].txt"});
        for (const auto& c : tortilla::revert_commands(plan)) tortilla::run_git(dir, c);
        set_env("XDG_DATA_HOME", xdg);
        const fs::path d(dir);
        check(
            std::ranges::all_of(odd, [&](const std::string& n) { return slurp(d / n) == "one\n"; }),
            "literal: the picked files reverted");
        check(slurp(d / "a.txt") == "work\n" && slurp(d / "b.txt") == "work\n" &&
                  slurp(d / "c.txt") == "work\n",
              "literal: no other file matched as a pattern");
        check(changed.size() == 1 && changed.front().filename() == "[ab].txt",
              "literal: local changes of only the named file");
    }

    // A log closed while its labels are being read: the worker mustn't
    // reach into the model that's gone (its memory reused here, zeroed).
    {
        bool called = false;
        for (int i = 0; i < 20; ++i)
        {
            auto m = std::make_unique<tortilla::log_model>(**ui);
            std::optional<std::string> err;
            m->load(repo, {}, [&](const std::string& e) { err = e; });
            while (!err)
            {
                (*ui)->run();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            m->refresh_refs([&](bool) { called = true; });
            m.reset();
            std::vector<std::unique_ptr<char[]>> reuse;
            for (int k = 0; k < 8; ++k)
            {
                reuse.push_back(std::make_unique<char[]>(sizeof(tortilla::log_model)));
                std::memset(reuse.back().get(), 0, sizeof(tortilla::log_model));
            }
            for (int k = 0; k < 40; ++k)
            {
                (*ui)->run();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        check(!called, "refresh: a model gone before its labels came isn't called back");
    }
    history_edit_tests(argv[1]);
    push_route_tests(argv[1]);
    diff_sides_tests(**ui, argv[1]);
    tortilla::test::run_journal_tests(**ui, argv[1]);
    tortilla::test::run_log_host_tests(**ui, repo);
    tortilla::test::run_azure_tests();
    tortilla::test::run_azure_actions_tests();
    tortilla::test::run_azure_credential_tests();
    tortilla::test::run_azure_process_tests(argv[0]);
    tortilla::test::run_log_page_tests(argv[1]);
    libgit2_parity_tests(argv[1]);
    libgit2_dialog_parity_tests(argv[1]);
    sha256_repository_tests(argv[1]);

    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
