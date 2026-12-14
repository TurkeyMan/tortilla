#pragma once
#include "git/diff_model.h"

#include <rapport/rapport.h>

#include <unordered_map>

namespace tortilla
{

// A viewport over the patch. Rows point into the model, including folded
// sections so that Find can open a match without opening everything.
class diff_view
{
public:
    explicit diff_view(rap::ui& ui)
        : ui_(ui)
    {
    }
    rap::canvas* canvas = nullptr;
    void attach();
    void set(diff_model, std::string dir, std::string old_path);
    bool empty() const { return model_.files.empty(); }
    void refilter(diff_model);
    void set_wrap(bool);
    void fold_all(bool fold);
    void move(int direction, bool files);
    void full_file();
    std::string selection() const;
    std::string find(const std::string& text, bool match_case, int direction, bool reveal = true);
    bool key(const rap::key_event&);

private:
    friend struct diff_view_test;
    enum class kind
    {
        message,
        file,
        image,
        hunk,
        gap,
        context,
        line
    };
    struct row
    {
        kind type;
        size_t file, hunk;
        std::string_view text;
        int old_line = 0, new_line = 0;
        size_t mark_begin = 0, mark_end = 0;
    };
    struct position
    {
        size_t row, byte;
        auto operator<=>(const position&) const = default;
    };
    void build();
    void filter();
    void reflow();
    std::string_view fragment(size_t n) const;
    size_t header(size_t file, size_t hunk, kind) const;
    void fold(size_t index, bool closed);
    void show(size_t index, size_t byte = 0);
    enum class expansion
    {
        above,
        below,
        around,
        full
    };
    void expand(size_t file, size_t gap, int amount, expansion how);
    size_t visible_position(size_t index, size_t byte = 0) const;
    void follow_scroll();
    void scroll(float x, float y);
    void paint(rap::painter&, rap::size_f);
    struct preview
    {
        std::unique_ptr<rap::image> before, after;
        size_t lines;
    };
    void paint_preview(rap::painter&, const preview&, float y) const;
    struct pinned_file
    {
        size_t index;
        float bottom;
    };
    std::optional<pinned_file> pinned_header() const;
    bool pointer(const rap::pointer_event&);
    size_t hit(float y) const;
    float text_left(const row&) const;
    float max_y() const;
    float max_x() const;
    rap::rect_f thumb(bool vertical) const;

    rap::ui& ui_;
    diff_model model_;
    std::unordered_map<size_t, preview> previews_;
    std::string dir_, old_path_;
    std::vector<row> rows_;
    std::vector<size_t> files_;
    // Each visual line starts at a byte offset in the original patch row.
    std::vector<position> visible_, matches_;
    bool wrap_ = true;
    size_t match_ = 0;
    position anchor_{}, caret_{};
    size_t current_ = 0;
    std::shared_ptr<bool> lifetime_;
    bool loading_ = false;
    std::string error_;
    float x_ = 0, y_ = 0, height_ = 21, cell_ = 8, gutter_ = 105, width_ = 0;
    rap::size_f size_{};
    enum class drag
    {
        none,
        text,
        gap,
        vertical,
        horizontal
    };
    drag drag_ = drag::none;
    float grab_ = 0;
    int drag_lines_ = 0;
};
}  // namespace tortilla
