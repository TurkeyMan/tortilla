// Tortilla's entries in the file manager's context menu: TortoiseGit's
// Explorer menu [spec 4], built into tortilla-shell by rapport. This runs
// inside the file manager, so it looks only at the filesystem: no libgit2,
// no git processes, no toolkit: status, and the badges, it asks of tortilla
// cache (src/cache), over its channel.
//
// Without the cache's word on the whole selection (not running, not loaded
// yet, or not in time), an item inside a working tree counts as tracked and
// unmodified: TortoiseGit's own fallback when status fails [spec 4.3 step
// 3]. With it, NORMAL, CONFL and ADDED follow the cache; IGN and DELETED are
// never set.
#include "cache/badge_changes.h"
#include "cache/cache_main.h"
#include "cache/channel.h"
#include "git/badges.h"
#include "git/svn.h"
#include "menu_table.h"
#include "util/replaced_file.h"
#include "util/settings_format.h"
#include "util/settings_recovery.h"

#include <rapport/shell.h>

#ifdef __APPLE__
#include "macos/finder/finder.h"
#endif

#ifdef _WIN32
#include <shlobj.h>
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>

namespace
{

using namespace tortilla::shell_menu;
namespace fs = std::filesystem;
using rap::shell::menu_item;
using rap::shell::selection;

bool is_dir(const fs::path& p)
{
    std::error_code ec;
    return fs::is_directory(p, ec);
}

bool present(const fs::path& p)
{
    std::error_code ec;
    return fs::exists(p, ec);
}

std::string read_file(const fs::path& p)
{
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string trim(std::string s)
{
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}

// A working tree found by walking up from a directory: where its .git is,
// as git finds it (a directory, or a file pointing at one).
struct work_tree
{
    fs::path top;
    fs::path git_dir;     // this worktree's admin dir (HEAD, MERGE_HEAD, ...)
    fs::path common_dir;  // shared refs (differs for linked worktrees)
};

std::optional<work_tree> find_work_tree(fs::path dir)
{
    for (;;)
    {
        const fs::path dot = dir / ".git";
        if (is_dir(dot)) return work_tree{dir, dot, dot};
        if (present(dot))
        {
            std::string line = trim(read_file(dot));
            if (line.starts_with("gitdir: "))
            {
                fs::path git = fs::path(line.substr(8));
                if (git.is_relative()) git = dir / git;
                work_tree wt{dir, git.lexically_normal(), git.lexically_normal()};
                const std::string common = trim(read_file(wt.git_dir / "commondir"));
                if (!common.empty())
                {
                    fs::path c(common);
                    wt.common_dir = (c.is_relative() ? wt.git_dir / c : c).lexically_normal();
                }
                return wt;
            }
        }
        if (!dir.has_relative_path() || dir.parent_path() == dir) return std::nullopt;
        dir = dir.parent_path();
    }
}

bool is_bare_repo(const fs::path& p)
{
    return present(p / "HEAD") && present(p / "config") && is_dir(p / "objects") &&
           is_dir(p / "refs/heads");
}

// Whether `top` is a submodule of the working tree above it: a path in its
// .gitmodules [spec 4.3, TGP:733-754].
bool is_submodule(const fs::path& top)
{
    if (!top.has_relative_path() || top.parent_path() == top) return false;
    auto outer = find_work_tree(top.parent_path());
    if (!outer) return false;
    const std::u8string generic = top.lexically_relative(outer->top).generic_u8string();
    const std::string rel(generic.begin(), generic.end());
    std::ifstream in(outer->top / ".gitmodules");
    for (std::string line; std::getline(in, line);)
    {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq), value = trim(line.substr(eq + 1));
        key.erase(0, key.find_first_not_of(" \t"));
        value.erase(0, value.find_first_not_of(" \t"));
        if (trim(key) == "path" && value == rel) return true;
    }
    return false;
}

// GetAdminDirMask [spec 4.3 step 5]: what the filesystem says about `path`.
uint32_t admin_dir_mask(const fs::path& path)
{
    const bool dir = is_dir(path);
    auto wt = find_work_tree(dir ? path : path.parent_path());
    if (!wt) return 0;
    uint32_t m = GIT | IVF;
    if (dir)
    {
        m |= FIG;
        std::error_code ec;
        if (fs::equivalent(path, wt->top, ec))
        {
            m |= ROOT;
            if (is_submodule(wt->top)) m |= SUB;
        }
    }
    if (present(wt->common_dir / "refs/stash") ||
        read_file(wt->common_dir / "packed-refs").find(" refs/stash\n") != std::string::npos)
        m |= STASH;
    if (tortilla::is_git_svn(wt->git_dir, wt->common_dir)) m |= SVN;
    if (present(wt->git_dir / "BISECT_START")) m |= BISECT;
    if (present(wt->git_dir / "MERGE_HEAD")) m |= MERGE;
    if (present(wt->top / ".gitmodules")) m |= SUBC;
    return m;
}

bool is_patch(const fs::path& p)
{
    const std::u8string u = p.extension().u8string();
    std::string ext(u.begin(), u.end());
    for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    return ext == ".diff" || ext == ".patch";
}

std::string utf8(const fs::path& p);
fs::path tortilla_exe();

// Whether git svn is installed, from the files, as the extension runs no
// git: git-svn in the exec path of the git on PATH, where Linux
// distributions, Homebrew and Git for Windows put it. Unsure (no git on
// PATH) counts as there: the command itself says when it isn't. Looked up
// again after a while, in case it's been installed since.
bool git_svn_present()
{
    using clock = std::chrono::steady_clock;
    static std::mutex mutex;
    static std::optional<bool> known;
    static clock::time_point when;
    std::lock_guard lock(mutex);
    if (known && clock::now() - when < std::chrono::minutes(1)) return *known;
    when = clock::now();
    known = true;
    const char* path = std::getenv("PATH");
    if (!path) return true;
#ifdef _WIN32
    constexpr char k_sep = ';';
    constexpr const char* k_git = "git.exe";
#else
    constexpr char k_sep = ':';
    constexpr const char* k_git = "git";
#endif
    std::string_view rest = path;
    while (!rest.empty())
    {
        const size_t sep = rest.find(k_sep);
        const std::string_view dir = rest.substr(0, sep);
        rest = sep == std::string_view::npos ? std::string_view() : rest.substr(sep + 1);
        if (dir.empty()) continue;
        std::error_code ec;
        fs::path git = fs::path(dir) / k_git;
        if (!fs::is_regular_file(git, ec)) continue;
        git = fs::canonical(git, ec);
        if (ec) continue;
        const fs::path bin = git.parent_path(), prefix = bin.parent_path();
        for (const fs::path& at : {prefix / "libexec/git-core", prefix / "lib/git-core",
                                   prefix / "mingw64/libexec/git-core", bin})
            if (present(at / "git-svn")) return *known = true;
        return *known = false;  // the git that runs has none
    }
    return true;
}

// -- badges ---------------------------------------------------------------------
//
// Asked of tortilla cache over its channel, which the extension starts when
// none answers. Explorer asks each badge kind in turn about every icon, so
// an answer is kept a moment for the others; not longer, as the cache tells
// Explorer to redraw an icon once its badge changes, and the redraw asks
// again. The Linux file managers are told by the extension instead, which
// asks the cache every so often what changed (cache/badge_changes.h).

constexpr auto k_badge_wait = std::chrono::milliseconds(50);
constexpr auto k_badge_kept = std::chrono::milliseconds(500);
constexpr auto k_cache_start_gap = std::chrono::seconds(10);
constexpr auto k_changes_every = std::chrono::seconds(1);

// Where badges are looked for: not on network or removable drives, which
// TortoiseGit leaves out by default too (slow, or gone without warning).
bool badges_wanted(const fs::path& p)
{
#ifdef _WIN32
    const std::wstring root = p.root_path().wstring();
    if (root.size() < 2 || root[1] != L':') return false;  // UNC, \\?\ and such
    const UINT type = GetDriveTypeW(root.c_str());
    return type == DRIVE_FIXED || type == DRIVE_RAMDISK;
#else
    (void)p;
    return true;
#endif
}

class badge_client
{
public:
    std::string badge(const fs::path& p)
    {
        if (!badges_wanted(p)) return {};
        const std::string key = utf8(p);
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard lock(m_);
            if (auto it = kept_.find(key); it != kept_.end() && now - it->second.at < k_badge_kept)
                return it->second.id;
        }
        std::string id;
        auto answer =
            tortilla::channel::ask(tortilla::k_cache_channel, "badge " + key, k_badge_wait);
        if (answer)
            id = id_of(*answer);
        else if (answer.error() == tortilla::channel::ask_error::no_server)
            start_cache(now);
        std::lock_guard lock(m_);
        if (kept_.size() > 4096) kept_.clear();
        kept_[key] = {id, now};
        return id;
    }

    static std::string id_of(std::string_view number)
    {
        using tortilla::badge;
        switch (badge(std::atoi(std::string(number).c_str())))
        {
        case badge::clean: return "clean";
        case badge::modified: return "modified";
        case badge::conflicted: return "conflicted";
        case badge::added: return "added";
        default: return {};
        }
    }

    // What the cache knows of `p` right now, for the menu; nullopt when it
    // can't say in time (or isn't running, which starts it).
    struct known
    {
        tortilla::badge b;
        bool current, untracked;
    };
    // All of `paths` in one question, answered from the cache's memory; nullopt
    // if any can't be asked about, or no answer comes within `wait`.
    std::optional<std::vector<known>> look(const std::vector<fs::path>& paths,
                                           std::chrono::milliseconds wait)
    {
        std::string request = "states";
        for (const fs::path& p : paths)
        {
            const std::string s = utf8(p);
            if (!badges_wanted(p) || s.find_first_of("\t\n") != std::string::npos)
                return std::nullopt;
            request += '\t' + s;
        }
        auto answer = tortilla::channel::ask(tortilla::k_cache_channel, request, wait);
        if (!answer)
        {
            if (answer.error() == tortilla::channel::ask_error::no_server)
                start_cache(std::chrono::steady_clock::now());
            return std::nullopt;
        }
        // "<badge> <current> <untracked>" each, ';' between: read in one
        // pass (sscanf would measure the rest of the string every time).
        std::vector<known> out;
        const char* at = answer->data();
        const char* const end = at + answer->size();
        auto number = [&](int& v)
        {
            while (at < end && (*at == ' ' || *at == ';')) ++at;
            const auto r = std::from_chars(at, end, v);
            if (r.ec != std::errc()) return false;
            at = r.ptr;
            return true;
        };
        for (int b, current, untracked;
             out.size() < paths.size() && number(b) && number(current) && number(untracked);)
            out.push_back({tortilla::badge(b), current != 0, untracked != 0});
        if (out.size() != paths.size()) return std::nullopt;
        return out;
    }

    // Asks the cache what changed, on a thread of its own for as long as the
    // process runs, and passes it on to `changed`: the paths, or none for
    // everything. Not running, busy, or too old to say: asked again later
    // (and not started: a badge asked for starts it).
    void watch(rap::shell::provider::badges_changed changed)
    {
        std::thread(
            [this, changed = std::move(changed)]
            {
                std::string run;
                uint64_t next = 0;
                for (;;)
                {
                    std::this_thread::sleep_for(k_changes_every);
                    auto answer =
                        tortilla::channel::ask(tortilla::k_cache_channel,
                                               tortilla::changes_request(run, next), k_badge_wait);
                    if (!answer) continue;
                    auto heard = tortilla::read_changes(*answer);
                    if (!heard) continue;
                    run = std::move(heard->run);
                    next = heard->next;
                    if (!heard->all && heard->paths.empty()) continue;
                    std::vector<fs::path> paths;
                    {
                        // What's kept would answer the redraw's question.
                        std::lock_guard lock(m_);
                        if (heard->all) kept_.clear();
                        if (!heard->all)
                            for (std::string_view p : heard->paths)
                            {
                                kept_.erase(std::string(p));
                                paths.emplace_back(std::u8string(p.begin(), p.end()));
                            }
                    }
                    try
                    {
                        changed(std::move(paths));
                    }
                    catch (...)
                    {
                    }
                }
            })
            .detach();
    }

private:
    void start_cache(std::chrono::steady_clock::time_point now)
    {
        {
            std::lock_guard lock(m_);
            if (started_ && now - *started_ < k_cache_start_gap) return;
            started_ = now;
        }
        rap::shell::launch(tortilla_exe(), {"cache"});
    }

    struct kept
    {
        std::string id;
        std::chrono::steady_clock::time_point at;
    };
    std::mutex m_;
    std::unordered_map<std::string, kept> kept_;
    std::optional<std::chrono::steady_clock::time_point> started_;
};

// Never destroyed: its watch thread runs until the process ends.
badge_client& badges()
{
    static auto* c = new badge_client;
    return *c;
}

std::string badge_icon(std::string_view kind)
{
#ifdef _WIN32
    return "badges/" + std::string(kind) + ".ico";
#else
    return "tortilla-badge-" + std::string(kind);
#endif
}

// The flags for a selection, and the folder commands run on [spec 4.3].
struct state
{
    uint32_t flags = 0;
    fs::path folder;  // the background, or the one selected directory
    fs::path first;   // the first selected item, else the folder
    // The status cache vouches that everything selected is clean, with
    // nothing untracked: nothing to diff, commit or revert.
    bool known_clean = false;
};

// The menu waits this long at most for the status cache's word on the
// selection, all asked at once.
constexpr auto k_menu_wait = std::chrono::milliseconds(100);

state compute(const selection& sel)
{
    state s;
    s.folder = sel.background ? sel.folder : fs::path();
    if (sel.extended) s.flags |= EXT;
    bool fetched = false;
    for (const fs::path& p : sel.paths)
    {
        if (is_patch(p)) s.flags |= PATCH;
        if (fetched) continue;
        fetched = true;
        uint32_t m = admin_dir_mask(p);
        if (is_dir(p)) m |= FOLD;
        if (m & GIT) m |= NORMAL;  // status fallback, see the top
        s.flags |= m;
        // IVF: the first item's parent is inside a working tree.
        s.flags &= ~IVF;
        if (find_work_tree(p.parent_path())) s.flags |= IVF;
        if (is_bare_repo(p)) s.flags = (s.flags & (EXT | PATCH)) | BARE;
    }
    if (sel.background && !sel.folder.empty())
    {
        uint32_t m = admin_dir_mask(sel.folder) | FOLD;
        if (m & GIT) m |= NORMAL;
        if (is_bare_repo(sel.folder)) m = BARE | FOLD;
        s.flags |= m;
    }
    if (sel.paths.empty()) s.flags |= ONE;
    if (sel.paths.size() == 2) s.flags |= TWO;
    if (sel.paths.size() == 1)
    {
        s.flags |= ONE;
        if (is_dir(sel.paths.front()))
        {
            s.folder = sel.paths.front();
            s.flags |= admin_dir_mask(s.folder) | FOLD;
        }
    }
    s.first = sel.paths.empty() ? s.folder : sel.paths.front();

    // What the status cache vouches for, the whole selection asked at once:
    // TortoiseGit's status flags [spec 4.3], though for all of it rather than
    // its first item (clean only if every item is, conflicted if any is),
    // and whether everything's clean. Without its word on every item, the
    // fallback above stands.
    if (s.flags & (GIT | FIG))
    {
        std::vector<fs::path> items = sel.paths;
        if (items.empty() && !s.folder.empty()) items.push_back(s.folder);
        const auto answers = items.empty() ? std::nullopt : badges().look(items, k_menu_wait);
        if (answers && std::ranges::all_of(*answers, [](const auto& k) { return k.current; }))
        {
            using tortilla::badge;
            auto all = [&](auto f) { return std::ranges::all_of(*answers, f); };
            auto any = [&](auto f) { return std::ranges::any_of(*answers, f); };
            const auto& first = answers->front();
            s.flags &= ~(NORMAL | CONFL | ADDED);
            if (all([](const auto& k) { return k.b == badge::clean; })) s.flags |= NORMAL;
            if (any([](const auto& k) { return k.b == badge::conflicted; })) s.flags |= CONFL;
            if (first.b == badge::added) s.flags |= ADDED;
            if (!is_dir(items.front()) && first.b == badge::none && first.untracked)
                s.flags &= ~GIT;  // unversioned
            s.known_clean = all([](const auto& k) { return k.b == badge::clean && !k.untracked; });
        }
    }
    return s;
}

bool matches(const row& r, uint32_t flags)
{
    for (const when& w : r.conditions)
        if (w.matches(flags)) return true;
    return false;
}

const row* find_row(std::string_view id)
{
    for (const row& r : k_rows)
        if (r.label && id == r.id) return &r;
    return nullptr;
}

// The branch HEAD names, for the Commit label; empty when detached.
std::string head_branch(const fs::path& path)
{
    auto wt = find_work_tree(is_dir(path) ? path : path.parent_path());
    if (!wt) return {};
    const std::string head = trim(read_file(wt->git_dir / "HEAD"));
    constexpr std::string_view prefix = "ref: refs/heads/";
    return head.starts_with(prefix) ? head.substr(prefix.size()) : std::string();
}

// Commit's label names the branch [spec 4.4]: &Commit -> "main"...
std::string commit_label(const state& s)
{
    const fs::path& at = s.folder.empty() ? s.first : s.folder;
    std::string label = (admin_dir_mask(at) & SUB) ? "&Commit submodule" : "&Commit";
    std::string branch = head_branch(at);
    if (branch.empty()) return label + "...";
    if (branch.size() > 64) branch = branch.substr(0, 64) + "...";
    std::string escaped;
    for (char c : branch) escaped += c == '&' ? "&&" : std::string(1, c);
    return label + " -> \"" + escaped + "\"...";
}

std::string utf8(const fs::path& p)
{
    const auto s = p.u8string();
    return {s.begin(), s.end()};
}

// Tortilla's settings file, where rap::sys::config_dir("tortilla") puts it;
// read directly, since the extension links no rapport core.
fs::path settings_file()
{
#ifdef _WIN32
    PWSTR dir = nullptr;
    fs::path p;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &dir))) p = dir;
    CoTaskMemFree(dir);
    return p.empty() ? p : p / "tortilla" / "settings";
#else
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    fs::path base = xdg && *xdg ? fs::path(xdg) : home ? fs::path(home) / ".config" : fs::path();
    return base.empty() ? base : base / "tortilla" / "settings";
#endif
}

// What Settings chose for the menu. Read for every menu: it's one small
// file, and a change applies at once.
struct menu_settings
{
    placements where;
    bool hide_outside = false;
    std::vector<std::string> no_menu;
};

menu_settings read_settings(std::string* recent = nullptr)
{
    menu_settings out;
    // Settings replaces the file by renaming a new one over it: an open that
    // meets that is tried again, so the menu isn't built from no settings.
    const auto document = tortilla::read_settings_document(settings_file());
    if (!document) return out;
    std::istringstream in(*document);
    tortilla::settings_key_reader format;
    for (std::string line; std::getline(in, line);)
    {
        if (format.read_header(line)) continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = format.key(std::string_view(line).substr(0, eq));
        const std::string value = format.value(trim(line.substr(eq + 1)));
        if (recent && key == "log.recentRepositories") *recent = value;
        if (key == k_top_setting) out.where.top = parse_ids(value);
        else if (key == k_shift_setting) out.where.shift = parse_ids(value);
        else if (key == k_hidden_setting) out.where.hidden = parse_ids(value);
        else if (key == k_hide_outside_setting) out.hide_outside = value == "1";
        else if (key == k_no_menu_setting)
            for (size_t at = 0; at <= value.size();)
            {
                size_t tab = value.find('\t', at);
                if (tab == std::string::npos) tab = value.size();
                if (tab > at) out.no_menu.push_back(value.substr(at, tab - at));
                at = tab + 1;
            }
    }
    return out;
}

// TortoiseGit's exclusion patterns [spec 4.6]: "dir\\" a folder and all in
// it, "pre*" a prefix, else the path itself; case ignored.
bool excluded(const fs::path& path, const std::vector<std::string>& patterns)
{
    auto lower = [](std::string s)
    {
        for (char& c : s)
        {
            c = char(std::tolower(static_cast<unsigned char>(c)));
            if (c == '\\') c = '/';
        }
        return s;
    };
    const std::string p = lower(utf8(path));
    for (std::string pattern : patterns)
    {
        pattern = lower(pattern);
        if (pattern.empty()) continue;
        if (pattern.back() == '*')
        {
            if (p.starts_with(std::string_view(pattern).substr(0, pattern.size() - 1))) return true;
        }
        else if (pattern.back() == '/')
        {
            if (p.starts_with(pattern) || p + '/' == pattern) return true;
        }
        else if (p == pattern)
            return true;
    }
    return false;
}

std::string top_label(std::string label)
{
    return "Git " + label;
}

// On Windows, beside the extension; on Linux the extension is in the file
// manager's directory, and tortilla where it was installed.
fs::path tortilla_exe()
{
#ifdef _WIN32
    return rap::shell::module_dir() / "tortilla.exe";
#elif defined(__APPLE__)
    // The private Finder service lives inside the extension inside the app.
    const auto bin = rap::shell::module_dir();
    for (auto p = bin; p.has_relative_path(); p = p.parent_path())
        if (p.extension() == ".app") return p / "Contents/MacOS/Tortilla";
    return bin / "tortilla";  // build tree's shell probe
#else
    return fs::path(TORTILLA_INSTALL_BINDIR) / "tortilla";
#endif
}

// Windows' .ico files beside the extension; on Linux, the icon theme's.
std::string icon(std::string_view group)
{
#ifdef _WIN32
    return "menu/" + std::string(group) + ".ico";
#else
    return "tortilla-menu-" + std::string(group);
#endif
}

std::string app_icon()
{
#ifdef _WIN32
    return "tortilla.ico";
#else
    return "tortilla";
#endif
}

// The ignore submenu's items [spec 4.4]: by name and, for a file with an
// extension, by it; for several items, counts. Empty without a selection.
std::vector<menu_item> ignore_items(const selection& sel, std::string_view row_id)
{
    std::vector<menu_item> out;
    if (sel.paths.empty()) return out;
    const std::string id(row_id);
    auto escape = [](std::string s)
    {
        std::string out;
        for (char c : s) out += c == '&' ? std::string("&&") : std::string(1, c);
        return out;
    };
    if (sel.paths.size() == 1)
    {
        const fs::path& p = sel.paths.front();
        const std::string name = utf8(p.filename());
        out.push_back({.id = id + ":name", .label = escape(name)});
        const size_t dot = name.rfind('.');
        if (!is_dir(p) && dot != std::string::npos && dot > 0)
            out.push_back({.id = id + ":mask", .label = escape("*" + name.substr(dot))});
        return out;
    }
    const std::string n = std::to_string(sel.paths.size());
    out.push_back({.id = id + ":name", .label = "&Ignore " + n + " items by name"});
    out.push_back({.id = id + ":mask", .label = "Ignore " + n + " items by &extension"});
    return out;
}

// Diff later [spec 4.4]: the file remembered for the next Diff with,
// beside the settings (TortoiseGit keeps it in the registry).
fs::path diff_later_file()
{
    const fs::path settings = settings_file();
    return settings.empty() ? settings : settings.parent_path() / "difflater";
}

fs::path read_diff_later()
{
    std::ifstream in(diff_later_file(), std::ios::binary);
    std::string line;
    std::getline(in, line);
    line = trim(line);
    return fs::path(std::u8string(line.begin(), line.end()));
}

void write_diff_later(const fs::path& p)
{
    const fs::path file = diff_later_file();
    if (file.empty()) return;
    std::error_code ec;
    if (p.empty())
    {
        fs::remove(file, ec);
        return;
    }
    fs::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::binary) << utf8(p) << '\n';
}

// `Diff with "<path>"`, the path shortened to fit as TortoiseGit's
// PathCompactPathEx does (39 characters): its start, "...", and its name.
std::string diff_with_label(const fs::path& p)
{
    std::string s = utf8(p);
    constexpr size_t k_max = 39;
    if (s.size() > k_max)
    {
        const std::string name = utf8(p.filename());
        const std::string root = utf8(p.root_path());
        if (root.size() + 4 + name.size() <= k_max)
            s = root + "..." + std::string(1, char(fs::path::preferred_separator)) + name;
        else
            s = "..." + name.substr(name.size() - (std::min)(name.size(), k_max - 3));
    }
    std::string escaped;
    for (char c : s) escaped += c == '&' ? "&&" : std::string(1, c);
    return "Diff with \"" + escaped + "\"";
}

class tortilla_provider : public rap::shell::provider
{
public:
    std::vector<rap::shell::badge_kind> badge_kinds() const override
    {
        // Highest priority first: where a platform shows only one, the
        // strongest wins (a conflict over a change over the rest).
        return {{"conflicted", badge_icon("conflicted"), 4},
                {"modified", badge_icon("modified"), 3},
                {"added", badge_icon("added"), 2},
                {"clean", badge_icon("clean"), 1}};
    }

    std::string badge(const fs::path& p) override
    {
        try
        {
            return badges().badge(p);
        }
        catch (...)
        {
            return {};
        }
    }

    void watch_badges(badges_changed changed) override { badges().watch(std::move(changed)); }

    std::vector<menu_item> menu(const selection& sel) override
    {
        state_ = compute(sel);
        const uint32_t f = state_.flags;

        const menu_settings settings = read_settings();
        if (excluded(state_.first, settings.no_menu)) return {};
        if (settings.hide_outside && !(f & (EXT | GIT | FIG | IVF | BARE | INACC))) return {};
        std::vector<menu_item> top, sub;
        bool armed = false, added_since = false;
        for (const row& r : k_rows)
        {
            if (!r.label)
            {
                armed = true;
                continue;
            }
            shows where = where_shown(r, settings.where);
            // Known clean: nothing to diff, commit or revert, so not at the
            // top; still in the submenu (Commit to amend the last commit).
            if (where == shows::top && state_.known_clean &&
                (std::string_view(r.id) == "diff" || std::string_view(r.id) == "commit" ||
                 std::string_view(r.id) == "revert"))
                where = shows::submenu;
            if (where == shows::hidden || (where == shows::shift && !(f & EXT))) continue;
            if (!matches(r, f)) continue;
            std::string label = r.label;
            if (std::string_view(r.id) == "commit") label = commit_label(state_);
            // Once a file is remembered, the entry compares with it.
            if (r.command == run::diff_later)
                if (const fs::path saved = read_diff_later(); !saved.empty())
                    label = diff_with_label(saved);
            bool runs = r.command != run::none;
            // The git-svn entries, greyed with why when git svn isn't there.
            if (runs &&
                (r.command == run::svn_dcommit || r.command == run::svn_rebase ||
                 r.command == run::svn_fetch || r.command == run::svn_ignore) &&
                !git_svn_present())
            {
                runs = false;
                label += " (" + std::string(tortilla::k_no_git_svn) + ")";
            }
            // Drawn by src/shell/menu_icons.cpp, one per Settings entry.
            menu_item item{.id = r.id, .label = label, .icon = icon(group_of(r.id)), .enabled = runs};
            if (r.command == run::ignore)
            {
                // Without the status cache every item counts as tracked, so
                // which is which is the dialog's to find out: one entry, as
                // "Add to ignore list", whose dialog offers to stop tracking
                // those git tracks.
                item.label = r.label;
                if (std::string_view(r.id) == "deleteignore") item.label = "Add to &ignore list";
                if (where == shows::top) item.label = top_label(item.label);
                item.submenu = ignore_items(sel, r.id);
                if (item.submenu.empty()) continue;
            }
            if (where == shows::top)
            {
                item.label = top_label(item.label);
                top.push_back(std::move(item));
                continue;
            }
            // A separator only between two groups that both added entries.
            if (armed && added_since)
            {
                sub.push_back(menu_item::separator());
                added_since = false;
            }
            armed = false;
            sub.push_back(std::move(item));
            added_since = true;
        }

        std::vector<menu_item> out{menu_item::separator()};
        out.insert(out.end(), top.begin(), top.end());
        if (!sub.empty())
            out.push_back(
                {.label = "&Tortilla", .icon = app_icon(), .submenu = std::move(sub)});
        out.push_back(menu_item::separator());
        return out;
    }

    void invoke(std::string_view id, const selection& sel) override
    {
        // An ignore submenu's item: "<row>:name" or "<row>:mask".
        if (const size_t colon = id.find(':'); colon != std::string_view::npos)
        {
            const std::string_view base = id.substr(0, colon), kind = id.substr(colon + 1);
            std::vector<std::string> args{"ignore"};
            (void)base;  // both rows: the dialog finds what's tracked
            if (kind == "mask") args.push_back("--mask");
            for (const fs::path& p : sel.paths) args.push_back(utf8(p));
            if (sel.paths.empty()) return;
            rap::shell::launch(tortilla_exe(), args);
            return;
        }
        const row* r = find_row(id);
        if (!r) return;
        const std::string first = utf8(state_.first),
                          folder = utf8(state_.folder.empty() ? state_.first : state_.folder);
        switch (r->command)
        {
        case run::none:
        case run::ignore: return;  // its submenu's items, above
        case run::log: rap::shell::launch(tortilla_exe(), {"log", first}); return;
        case run::blame: rap::shell::launch(tortilla_exe(), {"blame", first}); return;
        case run::log_submodule:
            rap::shell::launch(tortilla_exe(), {"log", "--submodule", first});
            return;
        case run::diff:
            // Two files: one against the other [spec 4.2, row 12].
            if (sel.paths.size() == 2)
                rap::shell::launch(tortilla_exe(),
                                   {"compare", utf8(sel.paths[0]), utf8(sel.paths[1])});
            else
                rap::shell::launch(tortilla_exe(), {"diff", first});
            return;
        case run::diff_later:
        {
            // Ctrl forgets the remembered file [spec 4.4]; the first click
            // remembers this one, the next compares it with the remembered.
            const fs::path saved = read_diff_later();
#ifdef _WIN32
            if (GetKeyState(VK_CONTROL) < 0) return write_diff_later({});
#endif
            if (saved.empty()) return write_diff_later(state_.first);
            write_diff_later({});
            if (saved != state_.first)
                rap::shell::launch(tortilla_exe(), {"compare", utf8(saved), first});
            return;
        }
        case run::rebase: rap::shell::launch(tortilla_exe(), {"rebase", folder}); return;
        case run::settings: rap::shell::launch(tortilla_exe(), {"settings", first}); return;
        case run::clone: rap::shell::launch(tortilla_exe(), {"clone", folder}); return;
        case run::fetch: rap::shell::launch(tortilla_exe(), {"fetch", folder}); return;
        case run::pull: rap::shell::launch(tortilla_exe(), {"pull", folder}); return;
        case run::push: rap::shell::launch(tortilla_exe(), {"push", folder}); return;
        case run::branch: rap::shell::launch(tortilla_exe(), {"branch", folder}); return;
        case run::tag: rap::shell::launch(tortilla_exe(), {"tag", folder}); return;
        case run::switch_to: rap::shell::launch(tortilla_exe(), {"switch", folder}); return;
        case run::merge: rap::shell::launch(tortilla_exe(), {"merge", folder}); return;
        case run::merge_abort: rap::shell::launch(tortilla_exe(), {"mergeabort", folder}); return;
        case run::refbrowse: rap::shell::launch(tortilla_exe(), {"refbrowse", folder}); return;
        case run::repobrowser: rap::shell::launch(tortilla_exe(), {"repobrowser", folder}); return;
        case run::export_: rap::shell::launch(tortilla_exe(), {"export", folder}); return;
        case run::reflog: rap::shell::launch(tortilla_exe(), {"reflog", folder}); return;
        case run::stash_list: rap::shell::launch(tortilla_exe(), {"stashlist", folder}); return;
        case run::prevdiff: rap::shell::launch(tortilla_exe(), {"prevdiff", first}); return;
        case run::stash_save: rap::shell::launch(tortilla_exe(), {"stashsave", first}); return;
        case run::stash_apply: rap::shell::launch(tortilla_exe(), {"stashapply", folder}); return;
        case run::stash_pop: rap::shell::launch(tortilla_exe(), {"stashpop", folder}); return;
        case run::repo_create: rap::shell::launch(tortilla_exe(), {"repocreate", folder}); return;
        case run::rename: rap::shell::launch(tortilla_exe(), {"rename", first}); return;
        case run::edit_conflicts: rap::shell::launch(tortilla_exe(), {"conflicteditor", first}); return;
        case run::about: rap::shell::launch(tortilla_exe(), {"about"}); return;
        case run::bisect_start:
        case run::bisect_good:
        case run::bisect_bad:
        case run::bisect_skip:
        case run::bisect_reset:
        {
            const char* step = r->command == run::bisect_start  ? "start"
                               : r->command == run::bisect_good ? "good"
                               : r->command == run::bisect_bad  ? "bad"
                               : r->command == run::bisect_skip ? "skip"
                                                                : "reset";
            rap::shell::launch(tortilla_exe(), {"bisect", step, folder});
            return;
        }
        case run::help: rap::shell::launch(tortilla_exe(), {"help"}); return;
        case run::worktrees: rap::shell::launch(tortilla_exe(), {"worktrees", folder}); return;
        case run::sub_add: rap::shell::launch(tortilla_exe(), {"subadd", folder}); return;
        case run::sub_update: rap::shell::launch(tortilla_exe(), {"subupdate", folder}); return;
        case run::sub_sync: rap::shell::launch(tortilla_exe(), {"subsync", folder}); return;
        case run::svn_dcommit: rap::shell::launch(tortilla_exe(), {"svndcommit", folder}); return;
        case run::svn_rebase: rap::shell::launch(tortilla_exe(), {"svnrebase", folder}); return;
        case run::svn_fetch: rap::shell::launch(tortilla_exe(), {"svnfetch", folder}); return;
        case run::svn_ignore: rap::shell::launch(tortilla_exe(), {"svnignore", folder}); return;
        case run::format_patch: rap::shell::launch(tortilla_exe(), {"formatpatch", folder}); return;
        case run::review_patch: rap::shell::launch(tortilla_exe(), {"reviewpatch", first}); return;
        case run::import_patch:
        {
            std::vector<std::string> args{"importpatch"};
            for (const fs::path& p : sel.paths)
                if (is_patch(p)) args.push_back(utf8(p));
            if (args.size() == 1) args.push_back(folder);
            rap::shell::launch(tortilla_exe(), args);
            return;
        }
        case run::commit:
        case run::repostatus:
        case run::add:
        case run::revert:
        case run::resolve:
        case run::remove:
        case run::remove_keep:
        case run::cleanup:
        {
            std::vector<std::string> args{r->command == run::commit        ? "commit"
                                          : r->command == run::repostatus  ? "repostatus"
                                          : r->command == run::add         ? "add"
                                          : r->command == run::revert      ? "revert"
                                          : r->command == run::remove      ? "remove"
                                          : r->command == run::remove_keep ? "removekeep"
                                          : r->command == run::cleanup     ? "cleanup"
                                                                           : "resolve"};
            if (sel.paths.empty())
                args.push_back(folder);
            else
                for (const fs::path& p : sel.paths) args.push_back(utf8(p));
            rap::shell::launch(tortilla_exe(), args);
            return;
        }
        }
    }

private:
    state state_;
};

}  // namespace

RAPPORT_SHELL_PROVIDER(tortilla_provider)

#ifdef __APPLE__
std::string tortilla::finder_repositories()
{
    std::string recent;
    read_settings(&recent);
    return recent;
}
#endif
