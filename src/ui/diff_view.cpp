#include "diff_view.h"
#include "diff_window.h"
#include "i18n.h"

#include <algorithm>
#include <cmath>
#include <thread>
#include <unordered_map>

namespace tortilla
{
namespace
{
// Render tab stops consistently across painters. Selection stays in bytes.
size_t columns(std::string_view text)
{
    size_t col = 0;
    for (unsigned char c : text)
        if (c == '\t')
            col += 4 - col % 4;
        else if ((c & 0xc0) != 0x80)
            ++col;
    return col;
}

std::string display(std::string_view text)
{
    std::string s;
    size_t col = 0;
    for (unsigned char c : text)
    {
        if (c == '\t')
        {
            auto count = 4 - col % 4;
            s.append(count, ' ');
            col += count;
        }
        else
        {
            s += char(c);
            col += (c & 0xc0) != 0x80;
        }
    }
    return s;
}

size_t byte_at(std::string_view text, int column)
{
    int col = 0;
    for (size_t i = 0; i < text.size(); ++i)
    {
        unsigned char c = text[i];
        if ((c & 0xc0) == 0x80) continue;
        if (col >= column) return i;
        col += c == '\t' ? 4 - col % 4 : 1;
    }
    return text.size();
}

void keep_sections(diff_file& file, diff_file& old)
{
    file.folded = old.folded;
    for (auto& h : file.hunks)
    {
        auto match =
            std::lower_bound(old.hunks.begin(), old.hunks.end(), h.old_before,
                             [](const diff_hunk& a, int start) { return a.old_before < start; });
        if (match != old.hunks.end() && match->old_before == h.old_before) h.folded = match->folded;
    }
    if (!old.context || old.old_id != file.old_id || !file.set_context(std::move(*old.context)))
        return;
    file.full = old.full;
    // Only reuse expanded ranges when they still describe the same lines.
    for (auto& gap : file.gaps)
    {
        auto match =
            std::lower_bound(old.gaps.begin(), old.gaps.end(), gap.old_before,
                             [](const diff_gap& a, int start) { return a.old_before < start; });
        if (match != old.gaps.end() && match->old_before == gap.old_before &&
            match->count == gap.count)
        {
            gap.top = match->top;
            gap.bottom = match->bottom;
        }
    }
}
}  // namespace

void diff_view::attach()
{
    canvas->on_paint([this](rap::painter& p, rap::size_f sz) { paint(p, sz); });
    canvas->on_pointer([this](const rap::pointer_event& e) { return pointer(e); });
    canvas->on_key([this](const rap::key_event& e) { return key(e); });
    canvas->on_scroll(
        [this](const rap::scroll_event& e)
        {
            float dx = e.dx, dy = e.dy;
            if ((e.modifiers & rap::mod_shift) && !dx) std::swap(dx, dy);
            float k = e.precise ? 1 : height_ * 3;
            scroll(x_ + dx * k, y_ + dy * k);
            if (drag_ == drag::none) follow_scroll();
            return true;
        });
}

void diff_view::set(diff_model model, std::string dir, std::string old_path)
{
    lifetime_ = std::make_shared<bool>(true);
    loading_ = false;
    error_.clear();
    previews_.clear();
    auto upload = [&](const rap::sys::decoded_image& d) -> std::unique_ptr<rap::image>
    {
        if (!d.width) return {};
        return ui_.create_image(d.width, d.height, d.format, d.pixels.data(), size_t(d.width) * 4);
    };
    for (const auto& pair : model.images)
    {
        auto before = upload(pair.before), after = upload(pair.after);
        if ((pair.before.width && !before) || (pair.after.width && !after)) continue;
        int h = std::max(pair.before.height, pair.after.height);
        size_t lines = std::clamp((h + 20) / 21, 4, 12) + 2;
        previews_.emplace(pair.file, preview{std::move(before), std::move(after), lines});
    }
    model.images.clear();
    model_ = std::move(model);
    dir_ = std::move(dir);
    old_path_ = std::move(old_path);
    current_ = 0;
    drag_ = drag::none;
    x_ = y_ = 0;
    build();
    if (!empty()) current_ = header(0, 0, model_.files[0].hunks.empty() ? kind::file : kind::hunk);
}

void diff_view::refilter(diff_model model)
{
    // A whitespace-only file or hunk can disappear above the viewport.
    // Anchor the first visible source line, including its wrapped fragment.
    float x = x_, y = y_;
    std::unordered_map<std::string_view, size_t> files;
    for (size_t i = 0; i < model.files.size(); ++i) files.emplace(model.files[i].name, i);
    size_t file = model.files.size(), byte = 0;
    int old_line = 0, new_line = 0;
    size_t n = size_t(y / height_) + 1;
    if (pinned_header())
    {
        for (; n < visible_.size() && n * height_ - y < size_.h; ++n)
        {
            const auto& r = rows_[visible_[n].row];
            if (!r.old_line && !r.new_line) continue;
            auto it = files.find(model_.files[r.file].name);
            if (it == files.end()) continue;
            file = it->second;
            old_line = r.old_line;
            new_line = r.new_line;
            byte = visible_[n].byte;
            break;
        }
    }

    for (auto& old : model_.files)
        if (auto it = files.find(old.name); it != files.end())
            keep_sections(model.files[it->second], old);
    set(std::move(model), dir_, old_path_);
    if (file < files_.size())
    {
        for (size_t j = files_[file]; j < rows_.size() && rows_[j].file == file; ++j)
        {
            const auto& r = rows_[j];
            if (new_line ? r.new_line != new_line : r.old_line != old_line) continue;
            y += (float(visible_position(j, byte)) - float(n)) * height_;
            break;
        }
    }
    scroll(x, y);
    follow_scroll();
}

void diff_view::build()
{
    rows_.clear();
    files_.clear();
    drag_ = drag::none;
    matches_.clear();
    anchor_ = caret_ = {};
    width_ = 0;
    auto line = [&](kind k, size_t i, size_t j, const diff_line& l)
    { rows_.push_back({k, i, j, l.text, l.old_line, l.new_line, l.mark_begin, l.mark_end}); };
    for (auto& l : model_.preamble) line(kind::message, 0, 0, l);
    for (size_t i = 0; i < model_.files.size(); ++i)
    {
        auto& f = model_.files[i];
        files_.push_back(rows_.size());
        rows_.push_back({kind::file, i, 0, f.name});
        if (auto it = previews_.find(i); it != previews_.end())
        {
            // Reserve whole rows so scrolling, folding and pinned headers use
            // the same layout as a text diff.
            rows_.insert(rows_.end(), it->second.lines, row{kind::image, i, 0, {}});
            continue;
        }
        for (auto& l : f.metadata) line(kind::message, i, 0, l);
        for (size_t j = 0; j < f.gaps.size(); ++j)
        {
            const auto& gap = f.gaps[j];
            auto context = [&](int start, int end)
            {
                for (int n = start; n < end; ++n)
                    rows_.push_back({kind::context, i, j, (*f.context)[gap.old_before + n],
                                     gap.old_before + n + 1, gap.new_before + n + 1});
            };
            if (f.full)
                context(0, gap.count);
            else
            {
                context(0, gap.top);
                if (gap.hidden()) rows_.push_back({kind::gap, i, j, {}});
                context(gap.count - gap.bottom, gap.count);
            }
            if (j == f.hunks.size()) break;
            const auto& h = f.hunks[j];
            rows_.push_back({kind::hunk, i, j, h.title});
            for (const auto& l : h.lines) line(kind::line, i, j, l);
        }
    }
    size_t digits = 4;
    for (auto& r : rows_)
    {
        if (r.type == kind::line || r.type == kind::context || r.type == kind::hunk)
            width_ = std::max(width_, float(columns(r.text)));
        if (std::max(r.old_line, r.new_line) >= 10000)
            digits = std::max(digits, std::to_string(std::max(r.old_line, r.new_line)).size());
    }
    gutter_ = float(2 * digits + 5);
    filter();
    scroll(x_, y_);
}

void diff_view::filter()
{
    visible_.clear();
    for (size_t i = 0; i < rows_.size(); ++i)
    {
        const auto& r = rows_[i];
        if (i >= model_.preamble.size() && r.type != kind::file)
        {
            const auto& f = model_.files[r.file];
            if (f.folded || (r.type == kind::line && f.hunks[r.hunk].folded)) continue;
        }
        visible_.push_back({i, 0});
        if (!size_.w || r.type == kind::file || r.type == kind::gap ||
            (!wrap_ && r.type != kind::message))
            continue;
        const int limit = std::max(1, int((size_.w - text_left(r) - 15) / cell_));
        if (r.text.size() <= size_t(limit) && !r.text.contains('\t')) continue;
        auto rest = r.text;
        while (!rest.empty())
        {
            auto count = byte_at(rest, limit);
            if (count == rest.size()) break;
            auto space = rest.substr(0, count).find_last_of(" \t");
            if (space != rest.npos && space >= count / 2) count = space + 1;
            rest.remove_prefix(count);
            visible_.push_back({i, r.text.size() - rest.size()});
        }
    }
}

void diff_view::set_wrap(bool wrap)
{
    if (wrap_ == wrap) return;
    wrap_ = wrap;
    reflow();
    scroll(0, y_);
    canvas->focus();
}

void diff_view::reflow()
{
    if (visible_.empty()) return;
    // Keep the same text at the top when the window or wrap mode changes.
    size_t n = std::min(size_t(y_ / height_), visible_.size() - 1);
    auto top = visible_[n];
    float offset = y_ - n * height_;
    filter();
    y_ = visible_position(top.row, top.byte) * height_ + offset;
}

std::string_view diff_view::fragment(size_t n) const
{
    auto [i, from] = visible_[n];
    auto text = rows_[i].text;
    if (n + 1 < visible_.size() && visible_[n + 1].row == i)
        text = text.substr(0, visible_[n + 1].byte);
    return text.substr(from);
}

size_t diff_view::header(size_t file, size_t hunk, kind type) const
{
    if (type == kind::file) return files_[file];
    for (size_t i = files_[file] + 1; i < rows_.size() && rows_[i].file == file; ++i)
        if (rows_[i].type == type && rows_[i].hunk == hunk) return i;
    return files_[file];
}

void diff_view::fold_all(bool fold)
{
    for (auto& f : model_.files)
    {
        f.folded = fold;
        for (auto& h : f.hunks) h.folded = false;
    }
    if (!empty()) current_ = header(0, 0, kind::file);
    anchor_ = caret_ = {};
    filter();
    scroll(0, 0);
    canvas->focus();
}

void diff_view::fold(size_t index, bool closed)
{
    auto& r = rows_[index];
    auto& f = model_.files[r.file];
    if (r.type == kind::file)
        f.folded = closed;
    else if (r.type == kind::hunk)
        f.hunks[r.hunk].folded = closed;
    current_ = index;
    anchor_ = caret_ = {};
    filter();
    const auto top = visible_position(index) * height_;
    scroll(x_, std::min(top, y_));
}

size_t diff_view::visible_position(size_t index, size_t byte) const
{
    const position target{index, byte};
    auto it = std::lower_bound(visible_.begin(), visible_.end(), target);
    // A match can start partway through a wrapped line.
    if (byte && it != visible_.begin() && (it == visible_.end() || *it != target)) --it;
    return size_t(it - visible_.begin());
}

void diff_view::follow_scroll()
{
    if (visible_.empty()) return;
    const float pos = visible_position(current_) * height_ - y_;
    if (pos < 0 || pos >= size_.h) current_ = visible_[hit(height_ + 1)].row;
}

void diff_view::show(size_t index, size_t byte)
{
    const auto& r = rows_[index];
    auto& f = model_.files[r.file];
    if (f.folded || (r.hunk < f.hunks.size() && f.hunks[r.hunk].folded))
    {
        f.folded = false;
        if (r.hunk < f.hunks.size()) f.hunks[r.hunk].folded = false;
        filter();
    }
    current_ = index;
    auto n = visible_position(index, byte);
    scroll(0, (float(n) - (r.type == kind::file ? 0 : 2)) * height_);
}

void diff_view::move(int direction, bool files)
{
    if (empty()) return;
    auto& r = rows_[current_];
    size_t from = files ? header(r.file, 0, kind::file) : current_;
    if (!files && r.type == kind::line) from = header(r.file, r.hunk, kind::hunk);
    for (size_t n = 0; n < rows_.size(); ++n)
    {
        from = direction > 0 ? (from + 1) % rows_.size() : (from ? from - 1 : rows_.size() - 1);
        if (rows_[from].type == (files ? kind::file : kind::hunk))
        {
            show(from);
            break;
        }
    }
    canvas->focus();
}

void diff_view::full_file()
{
    if (empty()) return;
    auto r = rows_[current_];
    auto& f = model_.files[r.file];
    if (f.hunks.empty()) return;
    expand(r.file, std::min(r.hunk, f.hunks.size() - 1), 0, expansion::full);
}

void diff_view::expand(size_t i, size_t j, int amount, expansion how)
{
    auto& f = model_.files[i];
    if (loading_) return;
    if (!f.context && (!f.old_id.empty() || !old_path_.empty()))
    {
        loading_ = true;
        canvas->invalidate();
        std::thread(
            [this, &ui = ui_, dir = dir_, path = old_path_, id = f.old_id,
             alive = std::weak_ptr(lifetime_), i, j, amount, how]
            {
                auto lines = diff_context(dir, id, path);
                if (alive.expired()) return;
                ui.post(
                    [this, alive, lines = std::move(lines), i, j, amount, how]() mutable
                    {
                        if (!alive.lock()) return;
                        loading_ = false;
                        if (lines && model_.files[i].set_context(std::move(*lines)))
                            expand(i, j, amount, how);
                        else
                        {
                            error_ = _("Context unavailable for this patch");
                            canvas->invalidate();
                        }
                    });
            })
            .detach();
        return;
    }
    if (!f.context && !f.set_context({})) return;
    error_.clear();
    const size_t h = how == expansion::below && j ? j - 1 : std::min(j, f.hunks.size() - 1);
    const auto offset = visible_position(header(i, h, kind::hunk)) * height_ - y_;
    f.folded = false;
    if (how == expansion::full)
    {
        f.full = !f.full;
        for (auto& section : f.hunks) section.folded = false;
    }
    else
    {
        f.full = false;
        auto& gap = f.gaps[j];
        gap.reveal(amount == 0 ? gap.hidden() : amount, how != expansion::below);
        if (how == expansion::around) f.gaps[j + 1].reveal(amount, false);
    }
    build();
    current_ = header(i, h, kind::hunk);
    // Keep the original change stationary when new lines appear above it.
    if (how != expansion::below)
    {
        auto pos = visible_position(current_) * height_;
        scroll(x_, pos - std::clamp(offset, height_, std::max(height_, size_.h - height_ * 2)));
    }
}

float diff_view::max_y() const
{
    return std::max(0.f, visible_.size() * height_ - size_.h + 12);
}
float diff_view::max_x() const
{
    if (wrap_) return 0;
    return std::max(0.f, (width_ + gutter_ + 3) * cell_ - size_.w);
}
void diff_view::scroll(float x, float y)
{
    x_ = std::clamp(x, 0.f, max_x());
    y_ = std::clamp(y, 0.f, max_y());
    canvas->invalidate();
}

rap::rect_f diff_view::thumb(bool vertical) const
{
    float length = (vertical ? size_.h : size_.w) - 12;
    float max = vertical ? max_y() : max_x();
    if (length <= 0 || !max) return {};
    float size = std::min(length, std::max(26.f, length * length / (length + max)));
    float pos = (vertical ? y_ : x_) * (length - size) / max;
    return vertical ? rap::rect_f{size_.w - 9, pos, 6, size}
                    : rap::rect_f{pos, size_.h - 9, size, 6};
}

float diff_view::text_left(const row& r) const
{
    return r.type == kind::line || r.type == kind::context ? gutter_ * cell_
           : r.type == kind::message                       ? 10
                                                           : 26;
}

void diff_view::paint_preview(rap::painter& p, const preview& pair, float y) const
{
    const bool both = pair.before && pair.after;
    const float width = both ? size_.w / 2 : size_.w;
    const float height = pair.lines * height_;
    if (width <= 24) return;
    using role = rap::theme_color;
    if (both) p.rect({width, y, 1, height}, 0, role::divider, {});
    auto side = [&](const rap::image& img, float left, const std::string& label)
    {
        float w = img.width(), h = img.height();
        float scale = std::min({(width - 24) / w, (height - height_ - 16) / h,
                                std::clamp(80.f / std::max(w, h), 1.f, 4.f)});
        int dw = std::max(1, int(std::round(w * scale)));
        int dh = std::max(1, int(std::round(h * scale)));
        float x = std::round(left + (width - dw) / 2);
        float top = std::round(y + height_ + (height - height_ - dh) / 2);
        auto title =
            label + "  " + std::to_string(img.width()) + " × " + std::to_string(img.height());
        rap::text_style style{.fg = role::neutral};
        auto size = p.measure(title, style);
        p.push_clip({left, y, width, height});
        p.text({left + (width - size.w) / 2, y + (height_ - size.h) / 2 + 3}, title, style);
        rap::rect_f dst{x, top, float(dw), float(dh)};
        p.rect(dst, 0, role::alternate_base, {});
        for (int j = 0; j < dh; j += 10)
            for (int i = j % 20; i < dw; i += 20)
                p.rect({x + i, top + j, float(std::min(10, dw - i)), float(std::min(10, dh - j))},
                       0, role::divider, {});
        p.image(img, {0, 0, w, h}, dst, scale > 1 ? rap::filter::nearest : rap::filter::linear);
        p.pop_clip();
    };
    if (pair.before) side(*pair.before, 0, both ? _("Before") : _("Deleted"));
    if (pair.after) side(*pair.after, both ? width : 0, both ? _("After") : _("Added"));
}

void diff_view::paint(rap::painter& p, rap::size_f sz)
{
    using role = rap::theme_color;
    constexpr rap::scheme_color cyan{{0, 104, 143}, {119, 200, 252}};
    constexpr rap::scheme_color add{{222, 247, 229}, {29, 57, 45}},
        del{{255, 230, 232}, {67, 40, 46}};
    constexpr rap::scheme_color add_mark{{159, 227, 179}, {46, 104, 69}},
        del_mark{{255, 183, 186}, {129, 54, 64}};
    rap::text_style mono{.fg = role::text, .monospace = true};
    const auto font = p.measure("0", mono);
    bool resized = size_.w != sz.w || cell_ != std::max(1.f, font.w);
    size_ = sz;
    height_ = std::ceil(font.h) + 7;
    cell_ = std::max(1.f, font.w);
    if (resized) reflow();
    y_ = std::min(y_, max_y());
    x_ = std::min(x_, max_x());
    auto fill = [&](float x, float y, float w, rap::paint color)
    {
        if (w > 0) p.rect({x, y, w, height_}, 0, color, {});
    };
    auto text = [&](float x, float y, const std::string& value, rap::paint ink, bool bold = false)
    {
        p.text({x, y + (height_ - font.h) / 2}, value,
               {.fg = ink, .bold = bold, .monospace = true});
    };
    p.rect({0, 0, sz.w, sz.h}, 0, role::base, {});
    if (visible_.empty()) return;
    auto [start, end] = std::minmax(anchor_, caret_);
    size_t drawn_image = files_.size();
    auto draw = [&](size_t n, float y)
    {
        auto [index, from] = visible_[n];
        const auto& r = rows_[index];
        if (r.type == kind::image)
        {
            if (drawn_image != r.file)
            {
                drawn_image = r.file;
                paint_preview(p, previews_.at(r.file), y - (index - files_[r.file] - 1) * height_);
            }
            return;
        }
        auto part = fragment(n);
        auto block = [&](float x, size_t a, size_t b, rap::paint c)
        {
            auto column = [&](size_t at)
            { return cell_ * columns(part.substr(0, at > from ? at - from : 0)); };
            float left = column(a);
            fill(x + left, y, column(b) - left, c);
        };
        const auto& f = model_.files[r.file];
        if (r.type == kind::file || r.type == kind::hunk)
        {
            bool file = r.type == kind::file;
            bool closed = file ? f.folded : f.hunks[r.hunk].folded;
            fill(0, y, sz.w, role::base);
            fill(0, y, sz.w, file ? role::window : role::alternate_base);
            if (from + part.size() == r.text.size())
                p.rect({0, y + height_ - 1, sz.w, 1}, 0, role::divider, {});
            if (!from)
            {
                float cy = y + height_ / 2;
                std::vector<rap::point_f> arrow =
                    closed ? std::vector<rap::point_f>{{11, cy - 5}, {17, cy}, {11, cy + 5}}
                           : std::vector<rap::point_f>{{9, cy - 3}, {19, cy - 3}, {14, cy + 3}};
                p.polygon(arrow, file ? rap::paint(role::window_text) : rap::paint(cyan), {});
            }
            float right = sz.w - 15;
            if (file)
            {
                auto label = [&](std::string s, rap::paint c)
                {
                    right -= cell_ * s.size();
                    text(right, y, s, c);
                    right -= cell_ * 2;
                };
                if (!f.hunks.empty() && sz.w > 370)
                {
                    const std::string title = f.full ? _("Changes only") : _("Full file");
                    right -= p.measure(title, mono).w;
                    text(right, y, title, cyan);
                    right -= cell_ * 2;
                }
                if (f.removed) label("-" + std::to_string(f.removed), role::negative);
                if (f.added) label("+" + std::to_string(f.added), role::positive);
            }
            p.push_clip({26, y, std::max(0.f, right - 26), height_});
            float origin = 26 - (file ? 0 : x_);
            if (start.row == index && end.row == index && start != end)
                block(origin, start.byte, end.byte, rap::color{58, 145, 245, 105});
            text(origin, y, display(part), file ? rap::paint(role::window_text) : rap::paint(cyan),
                 file);
            p.pop_clip();
            return;
        }
        if (r.type == kind::gap)
        {
            auto n = f.gaps[r.hunk].hidden();
            std::string s = n < 0 ? _("Show remaining lines")
                                  : rap::i18n::format(_("Show {0} unchanged lines"), n);
            if (drag_ == drag::gap && index == current_ && drag_lines_)
                s = rap::i18n::format(drag_lines_ > 0 ? _("Show {0} lines below")
                                                      : _("Show {0} lines above"),
                                      std::abs(drag_lines_));
            fill(0, y, sz.w, role::window);
            if (r.hunk && (n < 0 || n > 10)) text(12, y, "↓ 10", cyan);
            if (r.hunk < f.hunks.size() && n > 10) text(sz.w - 60, y, "↑ 10", cyan);
            p.push_clip({56, y, std::max(0.f, sz.w - 120), height_});
            text(std::max(58.f, (sz.w - p.measure(s, mono).w) / 2), y, s, cyan);
            p.pop_clip();
            return;
        }
        bool plus = !r.old_line && r.new_line, minus = r.old_line && !r.new_line;
        float left = text_left(r);
        if (plus || minus) fill(0, y, sz.w, plus ? add : del);
        if (r.type == kind::line || r.type == kind::context)
        {
            auto number = [&](int n, float x)
            {
                if (from || !n) return;
                auto s = std::to_string(n);
                text(x - cell_ * s.size(), y, s, role::neutral);
            };
            number(r.old_line, (gutter_ - 3) * cell_ / 2 - cell_);
            number(r.new_line, left - 3 * cell_);
            fill(left - 2.5f * cell_, y, 1, role::divider);
            if (!from && (plus || minus))
                text(left - 1.9f * cell_, y, plus ? "+" : "-",
                     plus ? role::positive : role::negative, true);
        }
        p.push_clip({left, y, std::max(0.f, sz.w - left), height_});
        float x = left - (r.type == kind::message ? 0 : x_);
        if (r.mark_end > r.mark_begin)
            block(x, r.mark_begin, r.mark_end, plus ? add_mark : del_mark);
        if (index >= start.row && index <= end.row && start != end)
            block(x, index == start.row ? start.byte : 0,
                  index == end.row ? end.byte : r.text.size(), rap::color{58, 145, 245, 105});
        text(x, y, display(part), r.type == kind::message ? role::neutral : role::text);
        p.pop_clip();
    };
    auto pinned = pinned_header();
    const float top = pinned ? pinned->bottom : 0;
    if (top > 0)
    {
        p.push_clip({0, 0, sz.w, std::min(top, sz.h)});
        draw(pinned->index, top - height_);
        p.pop_clip();
    }
    if (sz.h > top)
    {
        p.push_clip({0, top, sz.w, sz.h - top});
        const size_t first = size_t(y_ / height_) + (pinned ? 1 : 0);
        for (size_t n = first; n < visible_.size() && n * height_ - y_ < sz.h; ++n)
            draw(n, n * height_ - std::round(y_));
        p.pop_clip();
    }
    for (bool vertical : {true, false})
    {
        auto bar = thumb(vertical);
        if (bar.w > 0) p.rect(bar, 3, role::mid, {});
    }
    if (loading_ || !error_.empty())
    {
        fill(0, sz.h - height_, sz.w, role::window);
        text(12, sz.h - height_, loading_ ? _("Loading context…") : error_, role::window_text);
    }
}

std::optional<diff_view::pinned_file> diff_view::pinned_header() const
{
    const size_t first = size_t(y_ / height_);
    if (first >= visible_.size() || visible_[first].row < model_.preamble.size()) return {};
    // The next file pushes the pinned heading up as soon as they touch.
    float bottom = height_;
    if (first + 1 < visible_.size() && rows_[visible_[first + 1].row].type == kind::file)
        bottom = (first + 1) * height_ - std::round(y_);
    return pinned_file{visible_position(files_[rows_[visible_[first].row].file]), bottom};
}

size_t diff_view::hit(float y) const
{
    if (y < height_)
        if (auto pinned = pinned_header(); pinned && y < pinned->bottom) return pinned->index;
    auto n = size_t(std::max(0.f, (y + std::round(y_)) / height_));
    return std::min(n, visible_.size() - 1);
}

bool diff_view::pointer(const rap::pointer_event& e)
{
    using type = rap::pointer_event_type;
    if (visible_.empty()) return false;
    if (e.type == type::release)
    {
        if (drag_ == drag::gap)
        {
            auto r = rows_[current_];
            if (r.type != kind::gap)
            {
                drag_ = drag::none;
                return true;
            }
            const auto& f = model_.files[r.file];
            bool bottom =
                drag_lines_ ? drag_lines_ < 0 : e.pos.x > size_.w - 65 && r.hunk < f.hunks.size();
            bool top = e.pos.x < 58 && r.hunk;
            int amount = drag_lines_ ? std::abs(drag_lines_) : (bottom || top) ? 10 : 0;
            drag_ = drag::none;
            expand(r.file, r.hunk, amount, bottom || !r.hunk ? expansion::above : expansion::below);
        }
        drag_ = drag::none;
        return true;
    }
    if (e.type != type::press && e.type != type::move) return false;
    auto [x, y] = e.pos;
    if (e.type == type::press)
    {
        if (e.button != 1) return false;
        canvas->focus();
        error_.clear();
        for (bool vertical : {true, false})
        {
            auto bar = thumb(vertical);
            if (bar.w && (vertical ? x >= size_.w - 11 : y >= size_.h - 11))
            {
                drag_ = vertical ? drag::vertical : drag::horizontal;
                float delta = vertical ? y - bar.y : x - bar.x;
                float length = vertical ? bar.h : bar.w;
                grab_ = delta >= 0 && delta < length ? delta : length / 2;
                break;
            }
        }
    }
    if (drag_ == drag::vertical || drag_ == drag::horizontal)
    {
        bool v = drag_ == drag::vertical;
        auto bar = thumb(v);
        float k = std::max(1.f, (v ? size_.h - bar.h : size_.w - bar.w) - 12);
        if (v)
            scroll(x_, max_y() * (y - grab_) / k);
        else
            scroll(max_x() * (x - grab_) / k, y_);
        return true;
    }
    if (drag_ == drag::gap)
    {
        auto& r = rows_[current_];
        if (r.type != kind::gap)
        {
            drag_ = drag::none;
            return true;
        }
        auto& f = model_.files[r.file];
        int n = int((y - grab_) / height_);
        if ((n > 0 && !r.hunk) || (n < 0 && r.hunk == f.hunks.size())) n = 0;
        int hidden = f.gaps[r.hunk].hidden();
        drag_lines_ = hidden < 0 ? n : std::clamp(n, -hidden, hidden);
        canvas->invalidate();
        return true;
    }
    auto n = hit(y);
    auto [index, from] = visible_[n];
    auto& r = rows_[index];
    if (r.type == kind::image && drag_ == drag::none)
    {
        canvas->set_cursor(rap::cursor::default_);
        return true;
    }
    bool button = r.type == kind::file || r.type == kind::hunk || r.type == kind::gap;
    if (e.type == type::move && drag_ == drag::none)
    {
        canvas->set_cursor(r.type == kind::gap ? rap::cursor::resize_ns
                           : button            ? rap::cursor::pointer
                                               : rap::cursor::text);
        return true;
    }
    if (e.type == type::press)
    {
        auto& f = model_.files[r.file];
        auto previous = rows_[current_];
        current_ = index;
        if (r.type == kind::file)
        {
            if (!f.hunks.empty() && size_.w > 370 && x > size_.w - (f.full ? 14 : 11) * cell_ - 14)
            {
                if (previous.file == r.file && previous.hunk < f.hunks.size())
                    current_ = header(r.file, previous.hunk, kind::hunk);
                full_file();
            }
            else
                fold(index, !f.folded);
            return true;
        }
        if (r.type == kind::hunk)
        {
            fold(index, !f.hunks[r.hunk].folded);
            return true;
        }
        if (r.type == kind::gap)
        {
            grab_ = y;
            drag_lines_ = 0;
            drag_ = drag::gap;
            return true;
        }
        drag_ = drag::text;
    }
    if (drag_ != drag::text) return false;
    float dx = r.type == kind::message ? 0 : x_;
    size_t byte = from + byte_at(fragment(n), int(std::round((x + dx - text_left(r)) / cell_)));
    caret_ = {index, byte};
    if (e.type == type::press)
    {
        if (!(e.modifiers & rap::mod_shift)) anchor_ = caret_;
        if (e.clicks >= 2 || x < text_left(r))
        {
            anchor_.byte = 0;
            anchor_.row = index;
            caret_.byte = r.text.size();
        }
    }
    if (y < 0 || y > size_.h) scroll(x_, y_ + (y < 0 ? -height_ : height_));
    canvas->invalidate();
    return true;
}

std::string diff_view::selection() const
{
    if (anchor_ == caret_) return {};
    auto [a, b] = std::minmax(anchor_, caret_);
    std::string out;
    bool first = true;
    for (auto [i, from_byte] : visible_)
    {
        if (from_byte) continue;
        if (i > b.row) break;
        if (i < a.row || rows_[i].type == kind::gap || rows_[i].type == kind::image) continue;
        if (!first) out += '\n';
        first = false;
        auto from = i == a.row ? a.byte : 0;
        out += rows_[i].text.substr(from, i == b.row ? b.byte - from : std::string_view::npos);
    }
    return out;
}

std::string diff_view::find(const std::string& query, bool match_case, int direction, bool reveal)
{
    if (!direction || matches_.empty())
    {
        matches_.clear();
        match_ = 0;
        if (!query.empty())
            for (size_t i = 0; i < rows_.size(); ++i)
            {
                if (rows_[i].text.empty()) continue;
                for (auto at : find_all(std::string(rows_[i].text), query, match_case))
                    matches_.push_back({i, at});
            }
    }
    else
        match_ = direction > 0 ? (match_ + 1) % matches_.size()
                               : (match_ ? match_ - 1 : matches_.size() - 1);
    if (matches_.empty())
    {
        anchor_ = caret_ = {};
        canvas->invalidate();
        return query.empty() ? std::string() : _("Not found");
    }
    if (!reveal && !visible_.empty())
    {
        auto it = std::lower_bound(matches_.begin(), matches_.end(), visible_[hit(height_)]);
        if (it != matches_.end()) match_ = size_t(it - matches_.begin());
    }
    auto m = matches_[match_];
    if (reveal) show(m.row, m.byte);
    anchor_ = m;
    caret_ = {m.row, m.byte + query.size()};
    auto& r = rows_[m.row];
    if (reveal && !wrap_ && r.type != kind::message && r.type != kind::file)
        scroll(std::max(0.f, columns(r.text.substr(0, caret_.byte)) * cell_ + text_left(r) + 30 -
                                 size_.w),
               y_);
    return rap::i18n::format(_("{0} of {1}"), match_ + 1, matches_.size());
}

bool diff_view::key(const rap::key_event& e)
{
    using rap::key;
    if (!e.press || empty() || drag_ != drag::none) return false;
    if (e.modifiers & (rap::mod_ctrl | rap::mod_meta))
    {
        if (e.key != key::character) return false;
        if (e.codepoint == 'c')
        {
            if (anchor_ != caret_) ui_.set_clipboard(selection());
            return true;
        }
        if (e.codepoint == 'a')
        {
            anchor_ = {};
            caret_ = {rows_.size() - 1, rows_.back().text.size()};
            canvas->invalidate();
            return true;
        }
        return false;
    }
    if (e.modifiers & rap::mod_alt) return false;
    switch (e.key)
    {
    case key::up: scroll(x_, y_ - height_); break;
    case key::down: scroll(x_, y_ + height_); break;
    case key::home: scroll(0, 0); break;
    case key::end: scroll(0, max_y()); break;
    case key::page_up: scroll(x_, y_ - size_.h + 2 * height_); break;
    case key::space:
    case key::page_down: scroll(x_, y_ + size_.h - 2 * height_); break;
    case key::left:
    case key::right:
    {
        bool close = e.key == key::left;
        auto& r = rows_[current_];
        auto& f = model_.files[r.file];
        if (r.type == kind::file || f.folded || r.hunk >= f.hunks.size() ||
            (close && f.hunks[r.hunk].folded))
            fold(header(r.file, 0, kind::file), close);
        else
            fold(header(r.file, r.hunk, kind::hunk), close);
        break;
    }
    case key::character:
        switch (e.codepoint)
        {
        case 'p':
        case 'n': move(e.codepoint == 'n' ? 1 : -1, e.modifiers & rap::mod_shift); break;
        case 'f': full_file(); break;
        case '=':
        case '+':
        case '-':
        {
            auto r = rows_[current_];
            auto& f = model_.files[r.file];
            if (f.hunks.empty()) return false;
            auto j = std::min(r.hunk, f.hunks.size() - 1);
            expand(r.file, j, e.codepoint == '-' ? -10 : 10, expansion::around);
            break;
        }
        default: return false;
        }
        break;
    default: return false;
    }
    if (e.key != key::character && e.key != key::left && e.key != key::right) follow_scroll();
    return true;
}
}  // namespace tortilla
