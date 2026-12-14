<h1 align="center"><a href="https://tortillagit.org/">Tortilla</a></h1>

<p align="center">A fast, native Git client that lives in your file manager.</p>

<p align="center">
  <a href="https://tortillagit.org/"><img src="data/icons/hicolor/256x256/apps/tortilla.png" width="256" alt="Visit the Tortilla website"></a>
</p>

<p align="center">
  <strong><a href="https://tortillagit.org/">tortillagit.org</a></strong> ·
  <strong><a href="https://github.com/TurkeyMan/tortilla/releases/latest">Download Tortilla</a></strong> ·
  <a href="#installing">Installation guide</a>
</p>

Right-click a file or folder in Windows Explorer, Finder or your Linux file manager
to commit changes, compare revisions, run blame or browse its history.
Open the log to explore the commit graph, rebase interactively or track down
a regression with bisect.

Pull requests and CI results from GitHub, GitLab, Gitea and Forgejo appear
right on the branches in the graph. You can create, merge and close pull
requests without leaving the log.

[![Tortilla on Windows showing the commit graph, branch and tag labels, commit details and changed files](https://tortillagit.org/screenshots/log-windows.webp)](https://tortillagit.org/screenshots/log-windows.webp)

## Why it's different

- **Native, for real.** Tortilla draws with each desktop's own toolkit: Win32
  on Windows; GTK 4, GTK 3 or Qt 6 on Linux, picked to match your desktop when
  it starts. Your theme, fonts, dark mode and scaling apply, because they're
  the toolkit's own. It's not a web page pretending to be an application.
- **Instant.** Written in C++ on [rapport](https://github.com/TurkeyMan/rapport),
  with libgit2 for reading the repository and git for the work. It opens at
  once, keeps up with a 240 Hz display, and anything slow runs off the UI
  thread.
- **Forge-aware.** A branch with a pull request shows its number and a CI mark
  on its label: passed, failed or running, and whether it can be merged. Hover
  for each check; right-click to open, merge or close it.
- **No setup to sign in.** If the GitHub CLI is signed in, Tortilla uses its
  sign-in as it is. Or sign in through the browser, or with a token, kept in
  your system keychain. Public repositories on github.com, gitlab.com and
  codeberg.org need no sign-in at all.
- **At home if you know TortoiseGit.** Its dialogs and menus, so the muscle
  memory carries over, now on Linux too.

## Features

- **File manager**: TortoiseGit's context menu in Explorer and six Linux file
  managers, with an icon on every entry and each entry's place (top level,
  submenu or hidden) up to you. Badges on file and folder icons show Clean,
  Modified, Conflicted and Added at a glance, in Explorer, Nautilus, Nemo,
  Caja and Dolphin.
- **Log**: the commit graph with branch, tag and remote labels; filters, date
  ranges and a Show menu (current branch, all, local, pull requests, my
  branches, branch tips only, only what's not merged); drag a label onto a
  commit to move the branch, double-click to switch. File and folder history
  that follows renames, and author pictures.
- **Sync**: the log's Fetch button fetches every remote side by side,
  fast-forwards branches you aren't on, and tells you when yours is behind;
  its badge says what a sync would bring before you click.
- **Pull requests**: on their branches' labels with CI marks and tooltips;
  Create Pull Request (offering only valid targets, forks included), Merge and
  Close.
- **Commit** and **Check for modifications**: pick files, amend, set the
  author or date, sign off, and restore a file after committing to split a
  change.
- **History tools**: interactive rebase (pick, squash, edit, skip, drag to
  reorder, add commits from a log), blame with a slider through the file's
  history, bisect, reflog, stash list, Format Patch, Export, the Repository
  Browser and Browse References.
- **Branches and the rest**: branch, tag, switch, merge, reset, stash,
  worktrees and submodules, with the right questions asked when the working
  tree has changes; conflicts in your merge tool.
- **Diff**: a built-in unified diff viewer, or your own tool (WinMerge, Beyond
  Compare, Meld, KDiff3 and more, detected for you). Open images in IfritView.
  In the built-in viewer, click a file or hunk heading to fold it. Click or
  drag the gap between changes to reveal unchanged lines. Use `N` and `P` to
  move between hunks, or hold Shift to move between files. `←` and `→` fold
  and unfold, `+` and `-` adjust extra context and `F` toggles the full file.
  Supported images appear side by side with their pixel dimensions. Added and
  deleted images show just the version that exists.
  Lines wrap by default. Turn off **Wrap lines** to scroll code horizontally.
  **Raw patch** and **Save As** keep Git's original output, even when
  **Ignore whitespace** is on.
- **Remotes**: clone, fetch, pull and push with progress; passwords and host
  keys asked in Tortilla's own window; Git LFS.
- **Accounts**: GitHub, GitLab, Gitea and Forgejo, each checked when you open
  Settings; Settings > Remotes says where you're signed in and why you might
  want to be.

See the [changelog](CHANGELOG.md), [browse screenshots on tortillagit.org](https://tortillagit.org/#screenshots)
or [get direct image links](docs/SCREENSHOTS.md).

## Platforms

- **Windows** 10 and 11, x86_64 and arm64: Win32 throughout, Explorer's context menu and
  icon badges. Tortilla runs git itself, so
  [Git for Windows](https://git-scm.com) needs to be installed.
- **Linux**, x86_64 and arm64: GTK 4, GTK 3 or Qt 6, whichever matches your
  desktop (`--ui=gtk4`, `--ui=gtk3` or `--ui=qt6` to choose; `--which-ui` lists
  what was detected). Context menus for Nautilus, Nemo, Caja, Thunar, Dolphin,
  and PCManFM-Qt and PCManFM; icon badges in Nautilus (beside the icon, or
  after the name in the list), Nemo, Caja and Dolphin. Thunar and PCManFM
  give extensions no way to badge icons.

- **macOS** (AppKit preview, Apple silicon, macOS 27 or later).
  Choose **Open repository** to browse the revision graph, filter history
  and inspect the files changed by a commit. Use the **+** button to open
  another tab. The preview also supports working tree status, diffs,
  Add, Revert, Commit, the repository and reference browsers, and Settings.
  Choose **Clone** to start from a remote. You can fetch, pull and push,
  create branches and tags, switch branches, merge and abort a merge.
  Git and SSH can prompt for credentials in the app.
  Drag commits to change their order in an interactive rebase, or drag
  commits from the log into the rebase list. Use **Resolve** to mark
  conflicts resolved after editing the files.
  The optional [Finder extension](#finder-integration) adds context menus,
  a toolbar button and status badges.
  See [Building on macOS](#macos).

## Installing

**[Download Tortilla for Windows, Linux or macOS](https://github.com/TurkeyMan/tortilla/releases/latest)**

Tortilla's first release is [0.1.0-alpha](https://github.com/TurkeyMan/tortilla/releases/tag/v0.1.0-alpha).
Under **Assets**, choose the file for your system and processor
(`x86_64` for Intel or AMD, `arm64` for 64-bit ARM).

| System | Download | How to install |
| --- | --- | --- |
| Windows | `-setup.exe` | Run the installer. A ZIP archive is also available. |
| macOS on Apple silicon | `.pkg` | Run the installer to add Tortilla to Applications. |
| Debian or Ubuntu | `.deb` | `sudo apt install ./tortilla-*.deb` |
| Fedora | `.rpm` | `sudo dnf install ./tortilla-*.rpm` |
| Arch Linux | `.pkg.tar.zst` | `sudo pacman -U tortilla-*.pkg.tar.zst` |

**Windows** requires [Git for Windows](https://git-scm.com). The Tortilla
installer adds the context menu for all users and asks to restart Explorer
so the icon badges appear straight away.

**macOS** uses AppKit. The preview package includes libgit2. The installer is unsigned
and the app is ad hoc signed, so macOS may block installation.

**Linux** packages include all supported desktop toolkits and file manager
integrations. Run the command above from your download directory, then
restart your file manager to see the menu.

<details>
<summary>Linux packaging and file manager details</summary>

On Arch you can also build it from a checkout: `cd packaging/arch && makepkg -si`.
A package repository can have the split packages instead (a package per user
interface, file manager and backend): configure with
`-DTORTILLA_PACKAGE_SPLIT=ON`.

Tortilla carries its own copy of rapport, in `/usr/lib/<arch>/tortilla` (or
`/usr/lib64/tortilla`, `/usr/lib/tortilla`): it never replaces, or is
replaced by, another application's.

PCManFM's menu is a set of files rather than an extension, so when Settings
chooses other top-level or hidden entries, Tortilla writes your own copy to
`~/.local/share/file-manager/actions/tortilla-user*.desktop` (and removes it
when the choices go back to the defaults); restart PCManFM-Qt to see the
change. Uninstalling leaves that copy behind; delete those files by hand.

</details>

For development builds, download the artifacts from a
[CI run](https://github.com/TurkeyMan/tortilla/actions/workflows/build.yml)
or [build from source](#building).

## Running

Mostly from the file manager's menu; from a terminal:

```sh
tortilla [log] [path]               # the log for the repository holding path
tortilla commit [path...]           # the Commit dialog
tortilla repostatus [path...]       # Check for modifications
tortilla rebase [path] [upstream]
tortilla blame file [rev]
tortilla diff [path] [rev] [rev2]   # no rev: the working tree against HEAD
tortilla pullrequest [path] [branch]
tortilla settings [path] [diff|menu|network|remotes|accounts]
```

`--all` starts the log with all branches. `--register-shell` adds the context
menu for just you, without installing; `--unregister-shell` removes it.
`src/main.cpp` lists every command.

## Building

### macOS

Use Xcode 27 on macOS 27. The native backend lives in Rapport.

```sh
git submodule update --init --recursive
brew install cmake ninja pkgconf libgit2
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_COMPILER=/usr/bin/clang++
cmake --build build --target tortilla -j 6
open build/bin/Tortilla.app
```

To open a specific window, pass a command and a repository path to the
app. For example, from the repository you want to inspect, run

```sh
open -n /Applications/Tortilla.app --args repostatus "$PWD"
open -n /Applications/Tortilla.app --args fetch "$PWD"
```

The app uses the same Git commands as the other platforms, including
`rebase`, `resolve`, `conflicteditor`, `blame`, `worktrees` and `stashlist`.
For a local build, use the path to `build/bin/Tortilla.app` under the
Tortilla checkout.

Drop a repository or file on the log to open it in a tab. Drag a tab
to reorder it, move it to another log window or open it in a new window.
Use ⌘O to open a repository, ⌘F to filter the log, ⌘R to refresh and
⌘K to open Commit. Press ⌘Return to commit. ⌘W closes the current tab
and ⇧⌘W closes the whole window. Use ⌘, to open Settings from the log
or welcome window and choose **Follow system**, **Light** or **Dark**.

When dragging commits onto another branch, hold Option to copy them.
Choose external tools in **Settings > Diff Viewer**. Tortilla looks in
`/Applications`, `~/Applications` and then `PATH`. FileMerge (included with
Xcode), Kaleidoscope, Beyond Compare, VS Code, Meld, KDiff3 and P4Merge
can compare files and resolve conflicts. Sublime Merge is available for
conflicts. Kaleidoscope, Beyond Compare and P4Merge can also compare images.

The `xcode-27` job builds the Apple silicon app with the pinned static
libgit2, runs the tests and creates an installer with `pkgbuild`. To run
the same steps locally, use `.github/ci/build-macos.sh` followed by
`.github/ci/package-macos.sh`. A `v*` tag publishes the installer alongside
the Windows and Linux downloads.

#### Finder integration

Open the installed copy of Tortilla. In **Settings > Context Menu**, click
**Finder Extensions...** and enable Tortilla in System Settings. Open a
repository's log once to add it to Finder. The extension follows Tortilla's
20 most recent repositories, including their subfolders.

Right-click a file in Finder and choose **Git Show log** to see its history.
You can also add Tortilla to the Finder toolbar via **View > Customize Toolbar**.
Badges mark clean, modified, added and conflicted items. Untracked and
ignored files have no badge.

Rapport supplies the Finder Sync extension and its private XPC helper.
Tortilla's shell provider supplies the repository list, Git menus, commands
and badges. The status cache starts on demand and exits after about
15 minutes of inactivity. You can quit the main app and keep using Finder.

### Windows

Install Visual Studio 2022 17.9 or later (tested; older 2022 releases untested),
or Visual Studio 2026, with the Desktop development with C++ workload,
including its bundled CMake tools, and Git for Windows. Visual Studio 2026
has not been tested locally. Clone over HTTPS:

```powershell
git clone --recursive https://github.com/TurkeyMan/tortilla.git
cd tortilla
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

`build.ps1` finds the newest Visual Studio installation with C++ tools and uses
its bundled CMake, even if an older CMake comes first on PATH. It builds Release
in `build\` and prints the path to `tortilla.exe`. An ordinary PowerShell is
enough; no Developer shell setup is needed. Alternatively, open the folder in
Visual Studio, or use a Developer PowerShell or Developer Command Prompt:

```sh
cmake --version
cmake -S . -B build
cmake --build build --config Release
```

CMake must be **3.25 or newer**. If `cmake --version` reports an older version,
use `build.ps1`, use Visual Studio's CMake, or update the CMake on PATH.

CMake downloads and builds a pinned libgit2 release when no installed package
is found. No SSH key, vcpkg or pkg-config is required. Vcpkg is optional:
`build.ps1` uses it when `VCPKG_ROOT` names a bootstrapped full checkout, keeping
its installation and caches under `build\vcpkg\`; Visual Studio's bundled
registry-free vcpkg tool is skipped. An explicitly supplied vcpkg toolchain also
continues to work with the raw CMake commands. Set
`TORTILLA_FETCH_LIBGIT2=OFF` to require an installed package.

### Linux

You need CMake 3.25, a C++23 compiler, libgit2, and the development files
for GTK 3, GTK 4 and/or Qt 6.

```sh
git clone --recursive https://github.com/TurkeyMan/tortilla.git
cd tortilla
cmake -S . -B build -G Ninja
cmake --build build
build/bin/tortilla log /path/to/a/repo
```

[docs/RELEASING.md](docs/RELEASING.md) says how a release is cut and checked.

## Licence

GPLv3: see [LICENSE](LICENSE), and [NOTICES.md](NOTICES.md) for third-party
notices.

## Credits

Tortilla is built on [rapport](https://github.com/TurkeyMan/rapport), the
native UI library it shares with IfritView (MIT). It follows
[TortoiseGit](https://tortoisegit.org)'s design, with thanks to everyone who
made it.
