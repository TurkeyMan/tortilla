// A unified diff viewer, standing in for TortoiseGitUDiff: shows the output
// of a git diff/show command with diff colouring.
#pragma once

#include <rapport/rapport.h>

#include <functional>
#include <string>
#include <vector>

namespace tortilla
{
class settings_changes;

// Owns itself; closes on Close or the window's close box, then calls
// `closed`. `save`, if given, replaces Save As's file dialog (Format Patch
// writes a selection's series into a folder); it gets the viewer's window.
void show_unified_diff(rap::ui&, const std::string& title, const std::string& dir,
                       const std::vector<std::string>& git_args, std::function<void()> closed = {},
                       std::function<void(rap::window*)> save = {});

// TortoiseGit's View Patch: the same window, kept open beside the log and
// handed each selection's Git command. Owns itself until closed, by
// the user or close(), then calls
// `closed`; after that the handle does nothing.
struct patch_viewer
{
    std::function<void(const std::string& title, const std::string& dir,
                       const std::vector<std::string>& args)>
        show;
    std::function<void()> close;
    // Close as part of its owner's settings transaction, without saving twice.
    std::function<void(settings_changes&)> close_into;
    // Its window, while it's open; null after.
    std::function<rap::window*()> window;
};
patch_viewer open_patch_viewer(rap::ui&, const std::string& title,
                               std::function<void(settings_changes&)> closed);

// Colour spans for unified diff text: headers bold, hunks in the accent
// colour, additions and removals in the theme's positive/negative colours.
std::vector<rap::text_view::span> diff_spans(const std::string& text);

// Byte offsets of every occurrence of `needle` in `text` (ASCII case
// folding unless `match_case`).
std::vector<size_t> find_all(const std::string& text, const std::string& needle, bool match_case);

}  // namespace tortilla
