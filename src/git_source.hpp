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
// https://, ssh:// or file:// URLs only, at most 2048 bytes of printable ASCII without spaces,
// no leading '-' (never read as a git option).
bool valid_git_url(std::string_view url);
// A full commit hash: 40 (SHA-1) or 64 (SHA-256) lower-case hex digits; branch and tag names are
// refused so the lock always pins content.
bool valid_git_rev(std::string_view rev);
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
