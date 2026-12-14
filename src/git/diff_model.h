#pragma once

#include <rapport/sys.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tortilla
{

// One-based line numbers. Zero is an empty gutter (an addition, a deletion,
// or Git's "No newline" marker).
struct diff_line
{
    int old_line, new_line;
    std::string text;
    size_t mark_begin = 0, mark_end = 0;
};

struct diff_hunk
{
    std::string title;
    // Number of lines on each side preceding this hunk.
    int old_before, new_before, old_count, new_count;
    std::vector<diff_line> lines;
    bool folded = false;
};

// Between adjacent hunks, reveal lines from either end without ever
// showing the same line twice. The final gap's length needs the blob.
struct diff_gap
{
    int old_before, new_before;
    int count;  // -1 until the end of the file is known
    int top = 0, bottom = 0;
    int hidden() const { return count - top - bottom; }
    void reveal(int lines, bool from_bottom);
};

struct diff_file
{
    std::string name, old_id, new_id;
    std::vector<diff_line> metadata;
    std::vector<diff_hunk> hunks;
    std::vector<diff_gap> gaps;
    int added = 0, removed = 0;
    bool folded = false, full = false;
    std::optional<std::vector<std::string>> context;

    bool set_context(std::vector<std::string> old_lines);
};

struct diff_image
{
    size_t file;
    rap::sys::decoded_image before, after;
};

struct diff_model
{
    std::vector<diff_line> preamble;
    std::vector<diff_file> files;
    std::vector<diff_image> images;
};

// An empty model asks the viewer to keep showing Git's original text.
diff_model parse_diff(std::string_view patch);

// Decode on the patch worker. A missing or unsupported image keeps Git's notice.
class git_canceller;
void load_diff_images(diff_model&, const std::string& dir, const git_canceller&,
                      const std::string& old_path = {}, const std::string& new_path = {});

// Unchanged lines come from the old blob named by the patch itself, even
// when HEAD or the working tree has since moved. For --no-index only, the
// caller supplies the original path from the command, never from the patch.
std::optional<std::vector<std::string>>
diff_context(const std::string& dir, const std::string& old_id, const std::string& old_path);

}  // namespace tortilla
