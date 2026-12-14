#include "diff_model.h"

#include "git/command.h"
#include "git/diff_tool.h"
#include "git/repo.h"
#include "util/strings.h"

#include <git2.h>
#include <rapport/sys.h>

#include <algorithm>
#include <fstream>
#include <memory>

namespace tortilla
{
namespace
{
std::string_view line_text(std::string_view text)
{
    if (text.ends_with('\n')) text.remove_suffix(1);
    if (text.ends_with('\r')) text.remove_suffix(1);
    return text;
}

std::string_view take_line(std::string_view& text)
{
    size_t length = text.find('\n');
    if (length == text.npos)
        length = text.size();
    else
        ++length;
    auto line = text.substr(0, length);
    text.remove_prefix(length);
    return line_text(line);
}

void mark_changes(std::vector<diff_line>& lines)
{
    // Pair consecutive removals and additions in order. Trim equal ends
    // at UTF-8 boundaries, without a quadratic edit matrix on long lines.
    auto continuation = [](char c) { return (c & 0xc0) == 0x80; };
    for (size_t i = 0; i < lines.size();)
    {
        if (!lines[i].old_line || lines[i].new_line)
        {
            ++i;
            continue;
        }
        size_t first = i;
        while (i < lines.size() && lines[i].old_line && !lines[i].new_line) ++i;
        const size_t end = i;
        while (first < end && i < lines.size() && !lines[i].old_line && lines[i].new_line)
        {
            auto& a = lines[first++];
            auto& b = lines[i++];
            size_t n = std::min(a.text.size(), b.text.size()), left = 0, right = 0;
            while (left < n && a.text[left] == b.text[left]) ++left;
            while (left && left < n && continuation(a.text[left])) --left;
            while (right < n - left &&
                   a.text[a.text.size() - 1 - right] == b.text[b.text.size() - 1 - right])
                ++right;
            while (right && continuation(a.text[a.text.size() - right])) --right;
            if (left + right == 0) continue;
            a.mark_begin = b.mark_begin = left;
            a.mark_end = a.text.size() - right;
            b.mark_end = b.text.size() - right;
        }
    }
}
}  // namespace

diff_model parse_diff(std::string_view patch)
{
    static const int init = git_libgit2_init();
    (void)init;
    diff_model result;
    while (!patch.empty() && !patch.starts_with("diff --git "))
    {
        auto line = take_line(patch);
        if (line.starts_with("diff ") || line.starts_with("From ")) return {};
        result.preamble.push_back({0, 0, std::string(line)});
    }
    if (patch.empty() || patch.find("\ndiff --cc ") != patch.npos ||
        patch.find("\ndiff --combined ") != patch.npos)
        return {};

    // Parse a file at a time. In particular libgit2 rejects a binary
    // notice with spaces in its paths, even when the text files are fine.
    while (!patch.empty())
    {
        auto next = patch.find("\ndiff --git ");
        auto section = patch.substr(0, next == patch.npos ? patch.size() : next + 1);
        patch = next == patch.npos ? std::string_view{} : patch.substr(next + 1);
        auto part = section;
        auto names = take_line(part).substr(sizeof("diff --git ") - 1);
        auto& file = result.files.emplace_back();
        bool binary = false;
        std::string_view ids;
        while (!part.empty() && !part.starts_with("@@ "))
        {
            auto line = take_line(part);
            if (line.starts_with("index "))
            {
                ids = line.substr(6);
                ids = ids.substr(0, ids.find(' '));
                continue;
            }
            if (line.starts_with("--- ") || line.starts_with("+++ ")) continue;
            if (line == "GIT binary patch") return {};
            binary |= line.starts_with("Binary files ");
            file.metadata.push_back({0, 0, std::string(line)});
        }
        if (binary)
        {
            // No ---/+++ lines to disambiguate names. For the common
            // unchanged path, both halves after a/ and b/ agree exactly.
            size_t mid = names.size() / 2;
            if (mid > 2 && names.starts_with("a/") && names.substr(mid, 3) == " b/" &&
                names.substr(2, mid - 2) == names.substr(mid + 3))
                names.remove_prefix(mid + 3);
            file.name = names;
            if (auto dots = ids.find(".."); dots != ids.npos)
            {
                file.old_id = ids.substr(0, dots);
                file.new_id = ids.substr(dots + 2);
            }
            continue;
        }
        git_diff* raw = nullptr;
        if (git_diff_from_buffer(&raw, section.data(), section.size()) != 0) return {};
        std::unique_ptr<git_diff, decltype(&git_diff_free)> diff(raw, git_diff_free);
        git_patch* p = nullptr;
        if (git_diff_num_deltas(raw) != 1 || git_patch_from_diff(&p, raw, 0) != 0 || !p) return {};
        std::unique_ptr<git_patch, decltype(&git_patch_free)> owner(p, git_patch_free);
        const auto* d = git_patch_get_delta(p);
        file.name = d->new_file.path ? d->new_file.path : "";
        if (d->status == GIT_DELTA_DELETED || file.name.empty()) file.name = d->old_file.path;
        if (d->status == GIT_DELTA_RENAMED || d->status == GIT_DELTA_COPIED)
            file.name = std::string(d->old_file.path) + " → " + file.name;
        if (d->old_file.id_abbrev && !git_oid_is_zero(&d->old_file.id))
        {
            char id[GIT_OID_MAX_HEXSIZE + 1];
            git_oid_tostr(id, sizeof id, &d->old_file.id);
            file.old_id.assign(id, d->old_file.id_abbrev);
        }
        int old_end = 0, new_end = 0;
        for (size_t j = 0; j < git_patch_num_hunks(p); ++j)
        {
            const git_diff_hunk* header;
            size_t count;
            if (git_patch_get_hunk(&header, &count, p, j) != 0) return {};
            auto& h = file.hunks.emplace_back();
            h.title = trimmed(std::string_view(header->header, header->header_len));
            h.old_count = header->old_lines;
            h.new_count = header->new_lines;
            h.old_before = header->old_start - (h.old_count != 0);
            h.new_before = header->new_start - (h.new_count != 0);
            const int gap = h.old_before - old_end;
            if (gap < 0 || gap != h.new_before - new_end) return {};
            file.gaps.push_back({old_end, new_end, gap});
            old_end = h.old_before + h.old_count;
            new_end = h.new_before + h.new_count;
            h.lines.reserve(count);
            for (size_t k = 0; k < count; ++k)
            {
                const git_diff_line* line;
                if (git_patch_get_line_in_hunk(&line, p, j, k) != 0) return {};
                auto text = line_text({line->content, line->content_len});
                h.lines.push_back({std::max(0, line->old_lineno), std::max(0, line->new_lineno),
                                   std::string(text)});
                file.added += line->origin == GIT_DIFF_LINE_ADDITION;
                file.removed += line->origin == GIT_DIFF_LINE_DELETION;
            }
            mark_changes(h.lines);
        }
        if (!file.hunks.empty())
            file.gaps.push_back(
                {old_end, new_end, file.old_id.empty() || d->status == GIT_DELTA_DELETED ? 0 : -1});
    }
    return result;
}

namespace
{
constexpr size_t max_image_bytes = 16 << 20;

std::optional<rap::sys::decoded_image> read_image(git_odb* db, const std::string& id,
                                                  const std::filesystem::path& path)
{
    git_oid prefix, oid;
    if (id.size() < GIT_OID_MINPREFIXLEN || id.size() > GIT_OID_HEXSZ ||
        git_oid_fromstrn(&prefix, id.data(), id.size()) != 0)
        return {};
    if (git_oid_is_zero(&prefix)) return rap::sys::decoded_image{};  // added or deleted
    if (db && git_odb_exists_prefix(&oid, db, &prefix, id.size()) == 0)
    {
        size_t size;
        git_object_t type;
        if (git_odb_read_header(&size, &type, db, &oid) != 0 || type != GIT_OBJECT_BLOB ||
            size > max_image_bytes)
            return {};
        git_odb_object* raw = nullptr;
        if (git_odb_read(&raw, db, &oid) != 0) return {};
        std::unique_ptr<git_odb_object, decltype(&git_odb_object_free)> blob(raw,
                                                                             git_odb_object_free);
        return rap::sys::decode_image(
            {static_cast<const uint8_t*>(git_odb_object_data(raw)), size});
    }
    // Unstaged and --no-index blobs may not be in the object database.
    // Only show the file if its bytes still match the patch.
    std::error_code ec;
    if (path.empty() || !std::filesystem::is_regular_file(path, ec)) return {};
    auto size = std::filesystem::file_size(path, ec);
    if (ec || size > max_image_bytes) return {};
    std::vector<uint8_t> bytes(size);
    std::ifstream stream(path, std::ios::binary);
    if (!stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size()) ||
        git_odb_hash(&oid, bytes.data(), bytes.size(), GIT_OBJECT_BLOB) != 0 ||
        git_oid_ncmp(&oid, &prefix, id.size()) != 0)
        return {};
    return rap::sys::decode_image(bytes);
}
}  // namespace

void load_diff_images(diff_model& model, const std::string& dir, const git_canceller& task,
                      const std::string& old_path, const std::string& new_path)
{
    auto candidate = [](const diff_file& f) { return !f.new_id.empty() && is_image_path(f.name); };
    if (std::none_of(model.files.begin(), model.files.end(), candidate)) return;
    auto r = repo::open(dir);
    git_odb* raw = nullptr;
    if (r) git_repository_odb(&raw, r->raw());
    std::unique_ptr<git_odb, decltype(&git_odb_free)> db(raw, git_odb_free);
    size_t budget = 64 << 20;
    for (size_t i = 0; i < model.files.size(); ++i)
    {
        if (task.cancelled() || !budget) break;
        const auto& f = model.files[i];
        if (!candidate(f)) continue;
        auto path = rap::sys::path_from_utf8(new_path);
        if (path.empty() && r && !r->workdir().empty())
        {
            auto relative = rap::sys::path_from_utf8(f.name);
            if (!relative.has_root_path() && relative == relative.lexically_normal() &&
                !f.name.starts_with("../"))
                path = rap::sys::path_from_utf8(r->workdir()) / relative;
        }
        auto before = read_image(db.get(), f.old_id, rap::sys::path_from_utf8(old_path));
        if (!before || task.cancelled()) continue;
        auto after = read_image(db.get(), f.new_id, path);
        if (!after) continue;
        auto bytes = before->pixels.size() + after->pixels.size();
        if (bytes > budget) break;
        budget -= bytes;
        if (bytes) model.images.push_back({i, std::move(*before), std::move(*after)});
    }
}

void diff_gap::reveal(int lines, bool from_bottom)
{
    if (count < 0) return;
    int& side = from_bottom ? bottom : top;
    side = std::clamp(side + lines, 0, side + hidden());
}

bool diff_file::set_context(std::vector<std::string> old_lines)
{
    if (gaps.empty() || old_lines.size() < size_t(gaps.back().old_before)) return false;
    for (const auto& h : hunks)
        for (const auto& l : h.lines)
            if (l.old_line &&
                (size_t(l.old_line) > old_lines.size() || old_lines[l.old_line - 1] != l.text))
                return false;
    gaps.back().count = int(old_lines.size()) - gaps.back().old_before;
    context = std::move(old_lines);
    return true;
}

std::optional<std::vector<std::string>>
diff_context(const std::string& dir, const std::string& old_id, const std::string& old_path)
{
    std::vector<std::string> lines;
    if (!old_path.empty())
    {
        std::ifstream input(rap::sys::path_from_utf8(old_path), std::ios::binary);
        if (!input) return {};
        for (std::string line; std::getline(input, line);) lines.emplace_back(line_text(line));
        if (input.bad()) return {};
        return lines;
    }
    auto r = repo::open(dir);
    git_oid id;
    if (!r || old_id.empty() || git_oid_fromstrn(&id, old_id.data(), old_id.size()) != 0) return {};
    git_blob* raw = nullptr;
    if (git_blob_lookup_prefix(&raw, r->raw(), &id, old_id.size()) != 0) return {};
    std::unique_ptr<git_blob, decltype(&git_blob_free)> blob(raw, git_blob_free);
    std::string_view data(static_cast<const char*>(git_blob_rawcontent(raw)),
                          size_t(git_blob_rawsize(raw)));
    while (!data.empty()) lines.emplace_back(take_line(data));
    return lines;
}
}  // namespace tortilla
