#include "git_source.hpp"

#include "hash.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <map>
#include <random>

namespace crux::project {
namespace {
[[noreturn]] void fail(const std::string& code, const std::string& message) {
    throw Error(code, message);
}
constexpr size_t max_git_url = 2048;
// Bounded child output (diagnostics excerpt it) and a deadline per git step (a hung server).
constexpr size_t git_output_limit = size_t{64} * 1024;
constexpr unsigned git_timeout_ms = 10 * 60 * 1000;

// H5.5 rule: fetched names and git's own messages are untrusted text in a diagnostic; shown as
// at most 256 bytes of printable ASCII (other bytes become '?').
std::string shown(std::string_view text) {
    std::string result(text.substr(0, 256));
    std::replace_if(
        result.begin(), result.end(),
        [](char c) {
            return c != '\n' && (static_cast<unsigned char>(c) < 0x20 || c == 0x7f ||
                                 static_cast<unsigned char>(c) > 0x7f);
        },
        '?');
    return result;
}
bool lower_hex(std::string_view text) {
    return std::all_of(text.begin(), text.end(),
                       [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
std::map<fs::path, GitSource>& registry() {
    static std::map<fs::path, GitSource> sources;
    return sources;
}
std::optional<fs::path> absolute_environment(const char* name) {
    const auto value = environment_value(name);
    if (!value || value->empty()) {
        return std::nullopt;
    }
    fs::path path(*value);
    return path.is_absolute() ? std::optional<fs::path>(path) : std::nullopt;
}
// CRUX_GIT names the program; otherwise the first `git` on PATH. The spawn helpers take a path
// (no shell, no PATH search), so the lookup is ours.
std::string git_program() {
    if (const auto chosen = absolute_environment("CRUX_GIT")) {
        return chosen->string();
    }
#ifdef _WIN32
    constexpr char separator = ';';
    constexpr const char* name = "git.exe";
#else
    constexpr char separator = ':';
    constexpr const char* name = "git";
#endif
    const auto path = environment_value("PATH").value_or(std::string{});
    for (size_t start = 0; start <= path.size();) {
        auto end = path.find(separator, start);
        if (end == std::string::npos) {
            end = path.size();
        }
        const auto directory = path.substr(start, end - start);
        start = end + 1;
        if (directory.empty()) {
            continue;
        }
        std::error_code error;
        const auto candidate = fs::path(directory) / name;
        if (candidate.is_absolute() && fs::is_regular_file(candidate, error)) {
            return candidate.string();
        }
    }
    fail("PKG0002", "git dependencies need a git program on PATH (or an absolute CRUX_GIT)");
}
// Every git call: no hooks, no fsmonitor, no symlinks, no end-of-line or LFS rewriting (the
// checksum must not depend on the host), no submodules, fsck on received objects, and only the
// https / ssh / file transports (never ext:: or other helpers).
// Where one fetch works. The repository and work tree are named on every call: a command-line
// flag beats the environment, so a GIT_DIR the user's shell (a pre-push hook, say) exported can
// never point these calls at the user's own repository.
struct Scratch {
    fs::path hooks; // never created: no hook can exist
    fs::path repository, tree;
    fs::path config; // never created: the child's (empty) global config file
};
// Repository-locating variables git exports to its hooks, and the variables that inject
// configuration (`git -c` from a parent git, GIT_CONFIG_COUNT / _KEY_n / _VALUE_n); a child
// must not inherit them.
const std::vector<std::string>& git_location_variables() {
    static const std::vector<std::string> names = {"GIT_DIR",
                                                   "GIT_WORK_TREE",
                                                   "GIT_INDEX_FILE",
                                                   "GIT_COMMON_DIR",
                                                   "GIT_OBJECT_DIRECTORY",
                                                   "GIT_ALTERNATE_OBJECT_DIRECTORIES",
                                                   "GIT_NAMESPACE",
                                                   "GIT_CEILING_DIRECTORIES",
                                                   "GIT_DISCOVERY_ACROSS_FILESYSTEM",
                                                   "GIT_PREFIX",
                                                   "GIT_CONFIG",
                                                   "GIT_CONFIG_PARAMETERS",
                                                   "GIT_CONFIG_COUNT",
                                                   "GIT_CONFIG_SYSTEM"};
    return names;
}
// D-B18: git runs with a clean configuration. The system and the user's global config files are
// never read (no credential helper, `url.<base>.insteadOf` rewrite, hooks path, alias or filter
// from them), and git never prompts on the terminal (a private https repository fails instead of
// hanging; ssh keys / agents still work, they are not git config).
std::vector<std::pair<std::string, std::string>> git_clean_configuration(const Scratch& where) {
    return {{"GIT_CONFIG_NOSYSTEM", "1"},
            {"GIT_CONFIG_GLOBAL", where.config.string()},
            {"GIT_TERMINAL_PROMPT", "0"}};
}
// `git version 2.45.1.windows.1` -> {2, 45}; nullopt when the text has no such prefix.
std::optional<std::pair<unsigned, unsigned>> parse_git_version(std::string_view text) {
    constexpr std::string_view prefix = "git version ";
    if (!text.starts_with(prefix)) {
        return std::nullopt;
    }
    text.remove_prefix(prefix.size());
    const auto number = [&]() -> std::optional<unsigned> {
        unsigned value = 0;
        size_t digits = 0;
        while (digits < text.size() && digits < 6 && text[digits] >= '0' && text[digits] <= '9') {
            value = value * 10 + static_cast<unsigned>(text[digits] - '0');
            ++digits;
        }
        text.remove_prefix(digits);
        return digits == 0 ? std::nullopt : std::optional<unsigned>(value);
    };
    const auto major = number();
    if (!major || text.empty() || text.front() != '.') {
        return std::nullopt;
    }
    text.remove_prefix(1);
    const auto minor = number();
    if (!minor) {
        return std::nullopt;
    }
    return std::pair{*major, *minor};
}
// GIT_CONFIG_GLOBAL (the clean-config rule above) needs git 2.32: an older git ignores it and
// reads the user's global config file, so fetching with one is refused, never silently unclean.
// Checked once per program per process.
void require_clean_config_git(const Scratch& where) {
    static std::map<std::string, bool> checked;
    const auto program = git_program();
    if (checked.contains(program)) {
        return;
    }
    const auto configuration = git_clean_configuration(where);
    ProcessOutput output;
    try {
        output = capture_process({program, "--version"}, git_output_limit, false, git_timeout_ms,
                                 nullptr, &git_location_variables(), &configuration);
    } catch (const std::exception& error) {
        fail("PKG0002", std::string("git could not run: ") + error.what());
    }
    const auto version = parse_git_version(output.out);
    if (output.exit_code != 0 || !version || *version < std::pair<unsigned, unsigned>{2, 32}) {
        fail("PKG0002", "git dependencies need git 2.32 or newer (an older git ignores "
                        "GIT_CONFIG_GLOBAL and would read your global git config); found: " +
                            shown(output.out.substr(0, output.out.find('\n'))));
    }
    checked.emplace(program, true);
}
ProcessOutput run_git(const Scratch& where, const std::vector<std::string>& arguments) {
    std::vector<std::string> command = {git_program(),
                                        "--git-dir=" + where.repository.string(),
                                        "--work-tree=" + where.tree.string(),
                                        "-c",
                                        "core.hooksPath=" + where.hooks.string(),
                                        "-c",
                                        "core.fsmonitor=false",
                                        "-c",
                                        "core.symlinks=false",
                                        "-c",
                                        "core.autocrlf=false",
                                        "-c",
                                        "core.eol=lf",
                                        "-c",
                                        "filter.lfs.smudge=",
                                        "-c",
                                        "filter.lfs.process=",
                                        "-c",
                                        "filter.lfs.required=false",
                                        "-c",
                                        "submodule.recurse=false",
                                        "-c",
                                        "transfer.fsckObjects=true",
                                        "-c",
                                        "protocol.allow=never",
                                        "-c",
                                        "protocol.https.allow=always",
                                        "-c",
                                        "protocol.ssh.allow=always",
                                        "-c",
                                        "protocol.file.allow=always",
                                        "-c",
                                        "advice.detachedHead=false",
                                        "-c",
                                        "init.defaultBranch=main"};
    command.insert(command.end(), arguments.begin(), arguments.end());
    const auto configuration = git_clean_configuration(where);
    try {
        return capture_process(command, git_output_limit, false, git_timeout_ms, nullptr,
                               &git_location_variables(), &configuration);
    } catch (const std::exception& error) {
        fail("PKG0002", std::string("git could not run: ") + error.what());
    }
}
void remove_tree(const fs::path& path) {
    // Git writes its object files read-only; clear that so removal works on Windows too.
    std::error_code error;
    for (auto it = fs::recursive_directory_iterator(path, error);
         !error && it != fs::recursive_directory_iterator(); it.increment(error)) {
        std::error_code ignored;
        if (!it->is_symlink(ignored)) {
            fs::permissions(it->path(), fs::perms::owner_write, fs::perm_options::add, ignored);
        }
    }
    fs::remove_all(path, error);
}
std::string temporary_suffix() {
    std::random_device device;
    std::uniform_int_distribution<uint64_t> pick;
    return hash_hex(std::to_string(pick(device)) + std::to_string(pick(device))).substr(0, 16);
}
// The fetch itself: init a work tree whose git directory sits beside it, fetch exactly `rev`
// (shallow first; a server that refuses a hash want gets a full fetch), verify the commit, check
// it out; the tree holds only the package's files (no `.git` link).
void fetch_into(const fs::path& scratch, const std::string& url, const std::string& rev) {
    const Scratch where{scratch / "no-hooks", scratch / "repo.git", scratch / "tree",
                        scratch / "no-config"};
    const auto& tree = where.tree;
    const auto failed = [&](const char* step, const ProcessOutput& output) {
        const auto detail = shown(output.err);
        fail("PKG0002", std::string("git dependency ") + step + " failed (exit " +
                            std::to_string(output.exit_code) + "): " + detail);
    };
    require_clean_config_git(where);
    std::error_code made;
    fs::create_directories(tree, made);
    if (made) {
        fail("PKG0002", "cannot create the git checkout directory " + tree.string());
    }
    if (auto init = run_git(where, {"init", "-q"}); init.exit_code != 0) {
        failed("init", init);
    }
    const auto in_tree = [&](const std::vector<std::string>& arguments) {
        return run_git(where, arguments);
    };
    if (auto shallow = in_tree({"fetch", "-q", "--depth", "1", "--no-tags", "--", url, rev});
        shallow.exit_code != 0) {
        if (auto full = in_tree({"fetch", "-q", "--no-tags", "--", url, "+refs/*:refs/fetched/*"});
            full.exit_code != 0) {
            failed("fetch", full);
        }
    }
    auto commit = in_tree({"rev-parse", "--verify", "-q", rev + "^{commit}"});
    if (commit.exit_code != 0 || commit.out.substr(0, rev.size()) != rev) {
        fail("PKG0002", "git dependency rev is not a commit of that repository: " + rev);
    }
    if (auto checkout = in_tree({"checkout", "-q", "--detach", rev}); checkout.exit_code != 0) {
        failed("checkout", checkout);
    }
    // The git directory sits beside the tree and no `.git` link is written into it.
}
} // namespace

bool valid_git_url(std::string_view url) {
    if (url.empty() || url.size() > max_git_url || url.front() == '-') {
        return false;
    }
    if (std::any_of(url.begin(), url.end(), [](char c) {
            const auto byte = static_cast<unsigned char>(c);
            return byte <= 0x20 || byte >= 0x7f; // printable ASCII only
        })) {
        return false;
    }
    for (const std::string_view scheme : {"https://", "ssh://", "file://"}) {
        if (url.starts_with(scheme) && url.size() > scheme.size()) {
            return true;
        }
    }
    return false;
}
bool valid_git_rev(std::string_view rev) {
    return (rev.size() == 40 || rev.size() == 64) && lower_hex(rev);
}
fs::path git_cache_root() {
    if (const auto home = absolute_environment("CRUX_HOME")) {
        return *home / "git";
    }
#ifdef _WIN32
    if (const auto local = absolute_environment("LOCALAPPDATA")) {
        return *local / "crux" / "git";
    }
#else
    if (const auto xdg = absolute_environment("XDG_CACHE_HOME")) {
        return *xdg / "crux" / "git";
    }
    if (const auto home = absolute_environment("HOME")) {
        return *home / ".cache" / "crux" / "git";
    }
#endif
    fail("PKG0002", "cannot locate the git dependency cache; set CRUX_HOME to an absolute path");
}
std::string tree_checksum(const fs::path& root) {
    std::vector<std::pair<std::string, fs::path>> files;
    std::error_code error;
    for (auto it = fs::recursive_directory_iterator(root, error);
         !error && it != fs::recursive_directory_iterator(); it.increment(error)) {
        const auto status = it->symlink_status(error);
        if (error) {
            break;
        }
        // A link or junction could point outside the checkout; git with core.symlinks=false
        // writes none, so one here means the cache was tampered with.
        if (fs::is_symlink(status) || (!fs::is_regular_file(status) && !fs::is_directory(status))) {
            fail("PKG0007", "git dependency checkout holds a link or special file: " +
                                shown(it->path().lexically_relative(root).generic_string()));
        }
        if (fs::is_regular_file(status)) {
            files.emplace_back(it->path().lexically_relative(root).generic_string(), it->path());
        }
    }
    if (error) {
        fail("PKG0007", "cannot read the git dependency checkout " + root.string());
    }
    std::sort(files.begin(), files.end());
    Hasher hasher;
    hasher.update("crux-git-tree-1\n");
    std::vector<char> buffer(1 << 16);
    for (const auto& [name, path] : files) {
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            fail("PKG0007", "cannot read the git dependency file " + shown(name));
        }
        const auto size = fs::file_size(path, error);
        if (error) {
            fail("PKG0007", "cannot read the git dependency file " + shown(name));
        }
        hasher.update(name).update("\0", 1).update(std::to_string(size)).update("\0", 1);
        uint64_t seen = 0;
        while (input) {
            input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const auto got = static_cast<size_t>(input.gcount());
            seen += got;
            hasher.update(buffer.data(), got);
        }
        if (seen != size) {
            fail("PKG0007", "git dependency file changed while it was read: " + shown(name));
        }
    }
    return hasher.hex_digest();
}
namespace {
std::string cache_key(const std::string& url, const std::string& rev) {
    return hash_hex(url + '\n' + rev).substr(0, 32);
}
void check_source(const std::string& url, const std::string& rev) {
    if (!valid_git_url(url)) {
        fail("PKG0001", "git dependency URLs use https://, ssh:// or file://, at most " +
                            std::to_string(max_git_url) +
                            " bytes without spaces or control characters");
    }
    if (!valid_git_rev(rev)) {
        fail("PKG0001", "git dependency rev must be a full 40- or 64-digit lower-case commit hash "
                        "(branches and tags are not pinned content)");
    }
}
// A discard renames the checkout to `<key>.old-<suffix>` and then removes it; a process killed
// between the two leaves that directory. The first cache open of a process removes such
// leftovers (never `.tmp-` scratch: that may be another process's fetch in flight).
fs::path open_git_cache() {
    static bool swept = false;
    auto cache = git_cache_root();
    if (swept) {
        return cache;
    }
    swept = true;
    std::error_code error;
    std::vector<fs::path> leftovers;
    for (auto it = fs::directory_iterator(cache, error); !error && it != fs::directory_iterator();
         it.increment(error)) {
        const auto name = it->path().filename().string();
        const auto dot = name.find(".old-");
        std::error_code ignored;
        if (dot == 32 && lower_hex(std::string_view(name).substr(0, 32)) &&
            it->is_directory(ignored) && !it->is_symlink(ignored)) {
            leftovers.push_back(it->path());
        }
    }
    for (const auto& path : leftovers) {
        remove_tree(path);
    }
    return cache;
}
} // namespace
void discard_git_checkout(const std::string& url, const std::string& rev) {
    check_source(url, rev);
    const auto cache = open_git_cache();
    const auto directory = cache / cache_key(url, rev);
    std::error_code error;
    if (!fs::is_directory(directory, error)) {
        return;
    }
    // Renamed aside first: a concurrent reader sees the old tree or none, never a partial one.
    const auto aside = cache / (cache_key(url, rev) + ".old-" + temporary_suffix());
    fs::rename(directory, aside, error);
    if (error) {
        fail("PKG0002", "cannot discard the cached git checkout " + directory.string());
    }
    remove_tree(aside);
}
fs::path git_checkout(const std::string& url, const std::string& rev, GitFetch fetch) {
    check_source(url, rev);
    const auto cache = open_git_cache();
    const auto key = cache_key(url, rev);
    auto directory = cache / key;
    std::error_code error;
    if (!fs::is_directory(directory, error)) {
        if (fetch == GitFetch::offline) {
            fail("PKG0002",
                 "git dependency is not in the cache and --offline forbids fetching: " + url);
        }
        if (fetch == GitFetch::unprepared) {
            fail("PKG0007", "dependencies are not prepared; run crux fetch explicitly before "
                            "checking");
        }
        fs::create_directories(cache, error);
        const auto scratch = cache / (key + ".tmp-" + temporary_suffix());
        fs::create_directories(scratch, error);
        if (error) {
            fail("PKG0002", "cannot create the git dependency cache " + cache.string());
        }
        try {
            fetch_into(scratch, url, rev);
            fs::rename(scratch / "tree", directory, error);
            // Lost a race with another fetch of the same key: its tree is the same commit.
            if (error && !fs::is_directory(directory)) {
                fail("PKG0002", "cannot publish the git dependency checkout " + directory.string());
            }
        } catch (...) {
            remove_tree(scratch);
            throw;
        }
        remove_tree(scratch);
    }
    directory = fs::canonical(directory);
    if (const auto found = registry().find(directory); found != registry().end()) {
        return directory;
    }
    registry().emplace(directory, GitSource{url, rev, tree_checksum(directory)});
    return directory;
}
const GitSource* git_origin(const fs::path& root) {
    const auto found = registry().find(root);
    return found == registry().end() ? nullptr : &found->second;
}
std::optional<GitLocation> git_location(const fs::path& path) {
    std::error_code error;
    const auto canonical = fs::weakly_canonical(path, error);
    if (error) {
        return std::nullopt;
    }
    for (auto at = canonical;; at = at.parent_path()) {
        if (const auto* source = git_origin(at)) {
            auto subdir = canonical.lexically_relative(at).generic_string();
            return GitLocation{source, at, subdir == "." ? std::string{} : std::move(subdir)};
        }
        if (!at.has_relative_path() || at == at.parent_path()) {
            return std::nullopt;
        }
    }
}
} // namespace crux::project
