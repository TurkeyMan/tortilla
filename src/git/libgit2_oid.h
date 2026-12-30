// Tortilla's oid and libgit2's git_oid, one to the other: for the .cpp
// files in src/git that talk to libgit2 (not for the rest, which don't see
// git2.h). libgit2 built with EXPERIMENTAL_SHA256 gives git_oid a type and
// room for SHA-256, and its parsers take the type; this hides the difference.
#pragma once

#include "git/repo.h"

#include <git2.h>

#include <algorithm>
#include <cstring>
#include <string_view>

namespace tortilla
{

#ifdef GIT_EXPERIMENTAL_SHA256
constexpr bool libgit2_sha256 = true;
#else
constexpr bool libgit2_sha256 = false;
#endif

inline oid to_oid(const git_oid* o)
{
    oid out;
#ifdef GIT_EXPERIMENTAL_SHA256
    if (o->type == GIT_OID_SHA256) out.size = oid::sha256_size;
#endif
    std::memcpy(out.bytes.data(), o->id, out.size);
    return out;
}

inline git_oid to_git(const oid& o)
{
    git_oid out{};
#ifdef GIT_EXPERIMENTAL_SHA256
    out.type = o.sha256() ? GIT_OID_SHA256 : GIT_OID_SHA1;
#endif
    std::memcpy(out.id, o.bytes.data(), std::min<size_t>(o.size, sizeof out.id));
    return out;
}

// The repository's object id format.
inline bool repo_sha256([[maybe_unused]] git_repository* r)
{
#ifdef GIT_EXPERIMENTAL_SHA256
    return r && git_repository_oid_type(r) == GIT_OID_SHA256;
#else
    return false;
#endif
}

inline size_t repo_hex_size(git_repository* r)
{
    return repo_sha256(r) ? size_t(oid::sha256_size) * 2 : size_t(oid::sha1_size) * 2;
}

// Hex (whole, or a prefix, as git_oid_fromstrn takes) to a git_oid of the
// given format.
inline int parse_git_oid(git_oid* out, std::string_view hex, [[maybe_unused]] bool sha256)
{
#ifdef GIT_EXPERIMENTAL_SHA256
    return git_oid_fromstrn(out, hex.data(), hex.size(), sha256 ? GIT_OID_SHA256 : GIT_OID_SHA1);
#else
    if (sha256) return -1;
    return git_oid_fromstrn(out, hex.data(), hex.size());
#endif
}

// ... of the repository's format.
inline int parse_git_oid(git_oid* out, std::string_view hex, git_repository* r)
{
    return parse_git_oid(out, hex, repo_sha256(r));
}

// ... of the format a whole id's length says (64 digits: SHA-256).
inline int parse_git_oid(git_oid* out, std::string_view hex)
{
    return parse_git_oid(out, hex, hex.size() == size_t(oid::sha256_size) * 2);
}

}  // namespace tortilla
