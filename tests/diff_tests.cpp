#include "diff_tests.h"

#include "git/diff_model.h"
#include "test_support.h"

#include <filesystem>
#include <fstream>

namespace tortilla::test
{
void run_diff_tests(const std::string& scratch)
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
    auto show = parse_diff(git({"show", "--format=fuller", "HEAD"}));
    check(!show.preamble.empty() && show.files.size() == 1,
          "diff: git show retains the commit message");
    std::ofstream(rap::sys::path_from_utf8(dir + "/added.txt"), std::ios::binary) << "new";
    git({"add", "."});
    auto staged = parse_diff(git({"diff", "--cached"}));
    check(staged.files.size() == 2 && staged.files[1].added == 1 &&
              staged.files[1].old_id.empty() && staged.files[1].hunks[0].lines.back().new_line == 0,
          "diff: new file and no-newline marker");
    check(parse_diff("diff --cc foo\n@@@\n").files.empty() &&
              parse_diff("diff --git a/a b/a\n@@ broken\n").files.empty(),
          "diff: combined and malformed patches use the text viewer");
}
}  // namespace tortilla::test
