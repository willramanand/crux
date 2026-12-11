#pragma once

#include "project.hpp"

// RF2.c PK.1 (docs/architecture/packages.md `## PK.1 Git dependencies`): git + rev
// dependencies. A checkout lives in a content-addressed cache keyed by (url, rev), without its
// `.git` directory; its tree checksum is what crux.lock pins. Fetched content is untrusted: no
// hooks, filters or submodules run, links and special files are refused, and the checksum is
// checked before any manifest in the tree is read.
namespace crux::project {
struct GitSource {
    std::string url, rev, checksum; // checksum: BLAKE3 tree digest, 64 lower-case hex
};
// Whether a missing checkout may be fetched now: `crux fetch` / build without `--offline`.
enum class GitFetch { allowed, offline, unprepared };
// https://, ssh://, file://, or SCP-style user@host:path URLs only, at most 2048 bytes of
// printable ASCII without spaces, backslash, brackets, or leading '-' (never read as a git option).
bool valid_git_url(std::string_view url);
// A full commit hash: 40 (SHA-1) or 64 (SHA-256) lower-case hex digits; branch and tag names are
// refused so the lock always pins content.
bool valid_git_rev(std::string_view rev);
// Manifest `rev` selector (G0.1): a full 40/64-hex commit hash or a short 7..63-hex prefix.
bool valid_git_rev_spec(std::string_view rev);
// Manifest `tag` / `branch` selector (G0.1): 1..256 bytes of safe printable ASCII without
// whitespace, control bytes, leading '-', '..', '//', '@{', '.lock', or git ref metacharacters.
bool valid_git_ref(std::string_view ref);
// Manifest `subdir` selector (G0.1): 1..256 bytes, `/`-separated relative segments without
// whitespace, control bytes, leading '-', '.', '..', '\', or ':'.
bool valid_git_subdir(std::string_view subdir);
// Manifest `package` selector (G0.1): 1..256 bytes of [A-Za-z0-9_-], no leading '-', no '..'.
bool valid_git_package_name(std::string_view package);

// G0.1 SemVer 2.0.0 version and requirement matching (Cargo/CPM style).
struct SemVer {
    uint64_t major = 0, minor = 0, patch = 0;
    std::vector<std::string> pre;
    bool operator==(const SemVer& other) const;
    bool operator<(const SemVer& other) const;
    bool operator<=(const SemVer& other) const {
        return *this < other || *this == other;
    }
    bool operator>(const SemVer& other) const {
        return other < *this;
    }
    bool operator>=(const SemVer& other) const {
        return !(*this < other);
    }
};
std::optional<SemVer> parse_semver(std::string_view text);
bool valid_semver_req(std::string_view req);
bool semver_req_matches(const SemVer& version, std::string_view req);

struct GitTagRef {
    std::string tag;
    std::string rev;
};
// Resolves a tag or branch via `git ls-remote` (clean config, `--` separator, bounded output).
// Prefers peeled `^{}` commit OIDs for annotated tags.
std::string git_resolve_tag(const std::string& url, const std::string& tag, GitFetch fetch);
std::string git_resolve_branch(const std::string& url, const std::string& branch, GitFetch fetch);
std::vector<GitTagRef> git_list_tags(const std::string& url, GitFetch fetch);
// Resolves a manifest `rev` spec (full 40/64-hex or short 7..63-hex prefix) to a full commit hash,
// fetching and caching the checkout if short and not yet cached.
std::string git_resolve_short_rev(const std::string& url, const std::string& rev_spec,
                                  GitFetch fetch);
// Selects the highest semver tag from `tags` matching `reqs` (using `<package>-vX.Y.Z` /
// `<package>-X.Y.Z` when `package` is set and any such tag exists; or `<subdir_basename>-vX.Y.Z` /
// `<subdir_basename>-X.Y.Z` when `subdir` basename is set and matches `reqs`; else bare `vX.Y.Z` /
// `X.Y.Z`).
std::optional<GitTagRef> select_semver_tag(const std::vector<GitTagRef>& tags,
                                           const std::vector<std::string>& reqs,
                                           std::string_view package = {},
                                           std::string_view subdir = {});
std::string_view git_subdir_basename(std::string_view subdir);
// Returns true if `tag` is a semver tag (for `package` if non-empty) matching all `reqs`.
bool tag_matches_semver_reqs(std::string_view tag, const std::vector<std::string>& reqs,
                             std::string_view package = {}, bool has_pkg_prefixed_tags = false);
bool has_package_semver_tags(const std::vector<GitTagRef>& tags, std::string_view package);
bool has_package_semver_tags(const std::vector<std::string>& tags, std::string_view package);
// `$CRUX_HOME/git` when CRUX_HOME is set (absolute), else `%LOCALAPPDATA%\crux\git` on Windows
// and `$XDG_CACHE_HOME/crux/git` (else `~/.cache/crux/git`) elsewhere.
fs::path git_cache_root();
// The canonical checkout of (url, rev), fetched first when missing and `fetch` allows it. The
// tree is checked (regular files and directories only) and its checksum computed once per
// process; the result is registered for git_origin.
fs::path git_checkout(const std::string& url, const std::string& rev, GitFetch fetch);
// `crux update ALIAS` (D-B19): removes the cached checkout of (url, rev) so the next
// git_checkout fetches it again. Same URL / rev checks as git_checkout; a missing entry is fine.
void discard_git_checkout(const std::string& url, const std::string& rev);
// The source a git_checkout result came from, or null for any other directory.
const GitSource* git_origin(const fs::path& root);
// Where `path` sits in a fetched checkout: the checkout's source and root, and `path` relative to
// that root (generic form; empty at the root itself). Null for a path outside every checkout
// fetched by this process. A package nested in a checkout (a multi-package repository) takes its
// identity and containment from here, not from its own root.
struct GitLocation {
    const GitSource* source;
    fs::path checkout;
    std::string subdir;
};
std::optional<GitLocation> git_location(const fs::path& path);
// BLAKE3 over the sorted (relative path, size, bytes) of every regular file under `root`; a
// symlink, junction or special file is PKG0007.
std::string tree_checksum(const fs::path& root);
} // namespace crux::project
