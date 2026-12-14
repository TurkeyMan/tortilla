#include "diff_tests.h"

#include "git/command.h"
#include "git/diff_model.h"
#include "git/patch_text.h"
#include "test_support.h"
#include "ui/diff_view.h"
#include "ui/repo_icon.h"

#include <filesystem>
#include <fstream>

namespace tortilla
{
struct diff_view_test
{
    static void resize(diff_view& view, float width)
    {
        view.size_ = {width, 200};
        view.reflow();
    }
    static void scroll(diff_view& view, float x, float y) { view.scroll(x, y); }
    static float x(const diff_view& view) { return view.x_; }
    static float y(const diff_view& view) { return view.y_; }
    static float horizontal_range(const diff_view& view) { return view.max_x(); }
    static size_t lines(const diff_view& view) { return view.visible_.size(); }
};
}  // namespace tortilla

namespace tortilla::test
{
void run_diff_tests(rap::ui& ui, const std::string& scratch)
{
    const std::string dir = scratch + "/diff-view";
    std::filesystem::create_directories(rap::sys::path_from_utf8(dir));
    auto git = [&](std::vector<std::string> args)
    {
        auto r = run_git(dir, args, git_output::stdout_only);
        check(r.ok(), "diff: fixture git command");
        return r.output;
    };
    git({"init", "-q"});
    auto path = rap::sys::path_from_utf8(dir + "/a file.txt");
    std::string original, changed;
    for (int n = 1; n <= 60; ++n)
    {
        std::string line = "row " + std::to_string(n) + "\n";
        original += n == 6 ? "one 🥑 here\n" : line;
        changed += n == 6 ? "one 🥕 here\n" : n == 40 ? "inserted\n" + line : line;
    }
    std::ofstream(path, std::ios::binary) << original;
    git({"add", "."});
    git({"-c", "user.name=Test", "-c", "user.email=test@example.com", "commit", "-qm", "old"});
    std::ofstream(path, std::ios::binary) << changed;
    auto model = parse_diff(git({"diff", "HEAD"}));
    check(model.files.size() == 1, "diff: one file");
    if (model.files.empty()) return;
    auto& f = model.files.front();
    check(f.name == "a file.txt" && f.hunks.size() == 2 && f.added == 2 && f.removed == 1,
          "diff: hunk and change counts for a path with spaces");
    if (f.hunks.size() != 2 || f.hunks.front().lines.size() < 5) return;
    auto& a = f.hunks.front().lines[3];
    auto& b = f.hunks.front().lines[4];
    check(a.old_line == 6 && !a.new_line && !b.old_line && b.new_line == 6 &&
              a.text.substr(a.mark_begin, a.mark_end - a.mark_begin) == "🥑" &&
              b.text.substr(b.mark_begin, b.mark_end - b.mark_begin) == "🥕",
          "diff: split gutters and whole UTF-8 characters in inline changes");
    check(f.gaps.size() == 3 && f.gaps[0].count == 2 && f.gaps[1].old_before == 9 &&
              f.gaps[1].count == 27,
          "diff: omitted lines above and between hunks");
    git({"-c", "user.name=Test", "-c", "user.email=test@example.com", "commit", "-qam", "new"});
    std::ofstream(path) << "unrelated\n";
    auto context = diff_context(dir, f.old_id, {});
    check(!f.set_context({"wrong"}) && context && f.set_context(std::move(*context)) &&
              f.gaps.back().count == 18 && f.gaps.back().new_before == 43 &&
              f.context->back() == "row 60",
          "diff: context comes from the patch's old blob after HEAD moves");
    auto& gap = f.gaps[1];
    gap.reveal(10, true);
    gap.reveal(30, false);
    check(gap.top == 17 && gap.bottom == 10 && gap.hidden() == 0,
          "diff: context expansions meet once");
    gap.reveal(-30, false);
    check(gap.hidden() == 17, "diff: shrinking one edge leaves the other in place");
    // Use the same viewport and keyboard commands as the two diff windows.
    {
        diff_view view(ui);
        using namespace rap::layout;
        auto w = create_window(ui, window{"Diff", {canvas{}.focusable(true).bind(view.canvas)}});
        view.attach();
        view.set(std::move(model), dir, {});
        auto all = [&]
        {
            view.key({.key = rap::key::character, .codepoint = 'a', .modifiers = rap::mod_ctrl});
            return view.selection();
        };
        view.fold_all(true);
        check(all() == "a file.txt", "diff: collapse all leaves the file heading");
        view.find("INSERTED", false, 0);
        check(view.selection() == "inserted" && all().contains("inserted"),
              "diff: Find opens folded sections");
        view.key({.key = rap::key::left});
        check(!all().contains("inserted") && all().contains("🥕"),
              "diff: fold just the current hunk");
        view.key({.key = rap::key::right});
        view.move(-1, false);
        check(all().contains("inserted") && !all().contains("row 15\n"),
              "diff: return to the first change");
        view.key({.key = rap::key::character, .codepoint = '+'});
        check(all().contains("row 15\n") && !all().contains("row 21\n"),
              "diff: reveal ten lines around a hunk");
        auto filtered_patch = git({"diff", "-w", "HEAD^", "HEAD"});
        view.refilter(parse_diff(filtered_patch));
        check(all().contains("row 15\n") && !all().contains("row 21\n"),
              "diff: ignore whitespace keeps expanded context");
        view.key({.key = rap::key::character, .codepoint = '-'});
        check(!all().contains("row 15\n"), "diff: remove extra context");
        view.full_file();
        check(all().contains("row 21\n") && all().ends_with("row 60"),
              "diff: full file includes trailing context");
        view.full_file();
        check(!all().contains("row 21\n"), "diff: toggle back to changes");

        std::string long_line = std::string(75, 'x') + "🥑 tail";
        view.set(parse_diff("diff --git a/foo b/foo\n--- a/foo\n+++ b/foo\n@@ -1 +1 @@\n-old\n+" +
                            long_line + "\n"),
                 dir, {});
        diff_view_test::resize(view, 240);
        auto wrapped = diff_view_test::lines(view);
        auto selected = all();
        check(selected.ends_with(long_line) && diff_view_test::horizontal_range(view) == 0,
              "diff: wrapping preserves original text and disables sideways scrolling");
        view.find("xx🥑 tail", true, 0);
        check(view.selection() == "xx🥑 tail", "diff: find across a soft wrap");
        view.set_wrap(false);
        check(diff_view_test::horizontal_range(view) > 0 && diff_view_test::lines(view) < wrapped &&
                  all() == selected,
              "diff: unwrapping restores horizontal scrolling");
        view.set_wrap(true);
        diff_view_test::resize(view, 1100);
        check(diff_view_test::lines(view) < wrapped && all() == selected,
              "diff: wrapping follows the window width");

        const std::string spaces =
            "diff --git a/a b/a\n--- a/a\n+++ b/a\n@@ -1 +1 @@\n-abc\n+ abc\n";
        std::string code = "diff --git a/b b/b\n--- a/b\n+++ b/b\n@@ -1 +1,30 @@\n-old\n";
        for (int n = 0; n < 30; ++n) code += "+" + long_line + std::to_string(n) + "\n";
        view.set(parse_diff(spaces + code), dir, {});
        diff_view_test::resize(view, 240);
        for (bool wrap : {true, false})
        {
            view.set_wrap(wrap);
            diff_view_test::scroll(view, 30, 451.5f);
            const float x = diff_view_test::x(view), y = diff_view_test::y(view);
            view.refilter(parse_diff(code));
            const float filtered = diff_view_test::y(view);
            check(filtered > 0 && filtered < y && diff_view_test::x(view) == x,
                  "diff: removing a whitespace-only file keeps the same line in view");
            view.find("tail", true, 0, false);
            check(diff_view_test::y(view) == filtered && diff_view_test::x(view) == x,
                  "diff: refreshing Find leaves the viewport alone");
            view.refilter(parse_diff(spaces + code));
            check(diff_view_test::y(view) == y && diff_view_test::x(view) == x,
                  "diff: toggling whitespace back restores the exact scroll offset");
        }
        view.set(parse_diff(code), dir, {});
        check(!diff_view_test::x(view) && !diff_view_test::y(view),
              "diff: opening another patch starts at the top");
    }
    auto show = parse_diff(git({"show", "--format=fuller", "HEAD"}));
    check(!show.preamble.empty() && show.files.size() == 1,
          "diff: git show retains the commit message");
    std::ofstream(rap::sys::path_from_utf8(dir + "/added.txt"), std::ios::binary) << "new";
    git({"add", "."});
    auto staged = parse_diff(git({"diff", "--cached"}));
    check(staged.files.size() == 2 && staged.files[1].added == 1 &&
              staged.files[1].old_id.empty() && staged.files[1].hunks[0].lines.back().new_line == 0,
          "diff: new file and no-newline marker");
    git({"reset", "-q", "HEAD"});
    std::ofstream(path, std::ios::binary) << "  " << changed;
    auto normal = patch_in_process(dir, {"diff", "HEAD"});
    auto ignored = patch_in_process(dir, {"diff", "HEAD"}, true);
    check(normal && !normal->empty() && ignored && ignored->empty(),
          "diff: libgit2 can ignore whitespace without git");
    std::ofstream(path, std::ios::binary).write("a\0b", 3);
    git({"add", "."});
    const auto binary = parse_diff(git({"diff", "--cached"}));
    check(binary.files.size() == 2 && binary.files[0].name == "a file.txt" &&
              binary.files[0].hunks.empty() && !binary.files[1].hunks.empty() &&
              !binary.files[0].metadata.empty(),
          "diff: retain binary file notices");
    // The platform decoder is optional on a headless Linux runner.
    const auto& small = k_icon_layers.front();
    const auto& large = k_icon_layers.back();
    const std::string name = "test icon.png";
    auto image = rap::sys::path_from_utf8(dir + "/" + name);
    auto write = [&](std::span<const uint8_t> bytes)
    {
        std::ofstream(image, std::ios::binary)
            .write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    };
    git_canceller task;
    write(small.icon);
    git({"add", name});
    auto added = parse_diff(git({"diff", "--cached", "--", name}));
    check(added.files.size() == 1 && added.files[0].name == name && !added.files[0].new_id.empty(),
          "diff: keep binary object ids for a path with spaces");
    if (rap::sys::decode_image(small.icon))
    {
        load_diff_images(added, dir, task);
        check(added.images.size() == 1 && !added.images[0].before.width &&
                  added.images[0].after.width == small.size,
              "diff: added image has only an after");
        write(large.icon);
        auto patch = git({"diff", "--", name});
        auto unstaged = parse_diff(patch);
        load_diff_images(unstaged, dir, task);
        check(unstaged.images.size() == 1 && unstaged.images[0].before.width == small.size &&
                  unstaged.images[0].after.width == large.size,
              "diff: compare index and worktree images");
        diff_view view(ui);
        using namespace rap::layout;
        auto window = create_window(
            ui, rap::layout::window{"Images", {canvas{}.focusable(true).bind(view.canvas)}});
        view.attach();
        view.set(std::move(unstaged), dir, {});
        const auto expanded = diff_view_test::lines(view);
        view.fold_all(true);
        check(expanded > 2 && diff_view_test::lines(view) == 1,
              "diff: folding an image leaves just its heading");
        view.fold_all(false);
        check(diff_view_test::lines(view) == expanded, "diff: expanding restores the preview");
        write(small.body);
        auto stale = parse_diff(patch);
        load_diff_images(stale, dir, task);
        check(stale.images.empty(), "diff: never substitute a different working tree image");
        view.set(std::move(stale), dir, {});
        check(diff_view_test::lines(view) == 2,
              "diff: unavailable previews keep the binary notice");
        std::filesystem::remove(image);
        auto removed = parse_diff(git({"diff", "--", name}));
        load_diff_images(removed, dir, task);
        check(removed.images.size() == 1 && removed.images[0].before.width == small.size &&
                  !removed.images[0].after.width,
              "diff: deleted image has only a before");
    }
    check(parse_diff("diff --cc foo\n@@@\n").files.empty() &&
              parse_diff("diff --git a/a b/a\n@@ broken\n").files.empty(),
          "diff: combined and malformed patches use the text viewer");
}
}  // namespace tortilla::test
