#include "git_source.hpp"

#include "hash.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <map>
#include <random>
#include <utility>

namespace crux::project {
namespace {
[[noreturn]] void fail(const std::string& code, const std::string& message) {
    throw Error(code, message);
}
constexpr size_t max_git_url = 2048;
constexpr size_t max_git_selector_bytes = 256;
// Bounded child output (diagnostics excerpt it) and a deadline per git step (a hung server).
constexpr size_t git_output_limit = size_t{64} * 1024;
constexpr size_t git_ls_remote_limit = size_t{4} * 1024 * 1024;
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
                                                   "GIT_CONFIG_SYSTEM",
                                                   "GIT_ALLOW_PROTOCOL"};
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
ProcessOutput run_git(const Scratch& where, const std::vector<std::string>& arguments,
                      bool allow_file_protocol = false, size_t output_limit = git_output_limit) {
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
                                        allow_file_protocol ? "protocol.file.allow=always"
                                                            : "protocol.file.allow=never",
                                        "-c",
                                        "advice.detachedHead=false",
                                        "-c",
                                        "init.defaultBranch=main"};
    command.insert(command.end(), arguments.begin(), arguments.end());
    const auto configuration = git_clean_configuration(where);
    try {
        return capture_process(command, output_limit, false, git_timeout_ms, nullptr,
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
    const bool allow_file = url.starts_with("file://");
    if (auto init = run_git(where, {"init", "-q"}, allow_file); init.exit_code != 0) {
        failed("init", init);
    }
    const auto in_tree = [&](const std::vector<std::string>& arguments) {
        return run_git(where, arguments, allow_file);
    };
    if (auto shallow = in_tree({"fetch", "-q", "--depth", "1", "--no-tags", "--", url, rev});
        shallow.exit_code != 0) {
        if (auto full = in_tree({"fetch", "-q", "--no-tags", "--", url, "+refs/*:refs/fetched/*"});
            full.exit_code != 0) {
            failed("fetch", full);
        }
    }
    auto commit = in_tree({"rev-parse", "--verify", "-q", rev + "^{commit}", "--"});
    if (commit.exit_code != 0 || commit.out.substr(0, rev.size()) != rev) {
        fail("PKG0002", "git dependency rev is not a commit of that repository: " + rev);
    }
    if (auto checkout = in_tree({"checkout", "-q", "--detach", rev, "--"});
        checkout.exit_code != 0) {
        failed("checkout", checkout);
    }
    // The git directory sits beside the tree and no `.git` link is written into it.
}
bool is_ssh_user_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
           c == '_' || c == '-';
}
bool is_ssh_host_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
           c == '-';
}
bool valid_ssh_host(std::string_view host) {
    return !host.empty() && host.front() != '-' && host.front() != '.' && host.back() != '.' &&
           host.find("..") == std::string_view::npos &&
           std::all_of(host.begin(), host.end(), is_ssh_host_char);
}
bool valid_ssh_user(std::string_view user) {
    return !user.empty() && user.front() != '-' &&
           std::all_of(user.begin(), user.end(), is_ssh_user_char);
}
bool valid_ssh_authority(std::string_view authority) {
    if (authority.empty() || authority.find('[') != std::string_view::npos ||
        authority.find(']') != std::string_view::npos) {
        return false;
    }
    std::string_view hostport = authority;
    if (const auto at = authority.find('@'); at != std::string_view::npos) {
        if (authority.find('@', at + 1) != std::string_view::npos) {
            return false;
        }
        if (!valid_ssh_user(authority.substr(0, at))) {
            return false;
        }
        hostport = authority.substr(at + 1);
    }
    if (const auto colon = hostport.find(':'); colon != std::string_view::npos) {
        if (hostport.find(':', colon + 1) != std::string_view::npos) {
            return false;
        }
        const auto port = hostport.substr(colon + 1);
        if (port.empty() || port.size() > 5 || port.front() == '0' ||
            !std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; })) {
            return false;
        }
        unsigned port_num = 0;
        for (char c : port) {
            port_num = port_num * 10 + static_cast<unsigned>(c - '0');
        }
        if (port_num == 0 || port_num > 65535) {
            return false;
        }
        hostport = hostport.substr(0, colon);
    }
    return valid_ssh_host(hostport);
}
} // namespace

bool valid_git_url(std::string_view url) {
    if (url.empty() || url.size() > max_git_url || url.front() == '-') {
        return false;
    }
    if (std::any_of(url.begin(), url.end(), [](char c) {
            const auto byte = static_cast<unsigned char>(c);
            return byte <= 0x20 || byte >= 0x7f || c == '\\'; // safe printable ASCII, no '\'
        })) {
        return false;
    }
    if (url.starts_with("file://")) {
        return url.size() > 7;
    }
    if (url.starts_with("https://")) {
        const auto rest = url.substr(8);
        if (rest.empty()) {
            return false;
        }
        const auto end_auth = rest.find_first_of("/?#");
        const auto authority = end_auth == std::string_view::npos ? rest : rest.substr(0, end_auth);
        if (authority.empty() || authority.front() == '-') {
            return false;
        }
        if (const auto at = authority.rfind('@'); at != std::string_view::npos) {
            const auto user = authority.substr(0, at);
            const auto hostport = authority.substr(at + 1);
            if (user.empty() || user.front() == '-' || hostport.empty() ||
                hostport.front() == '-') {
                return false;
            }
        }
        return true;
    }
    if (url.starts_with("ssh://")) {
        const auto rest = url.substr(6);
        const auto slash = rest.find('/');
        if (slash == std::string_view::npos || slash == 0 || slash + 1 >= rest.size()) {
            return false;
        }
        return valid_ssh_authority(rest.substr(0, slash));
    }
    if (url.find("://") != std::string_view::npos || url.find('[') != std::string_view::npos ||
        url.find(']') != std::string_view::npos) {
        return false;
    }
    // SCP-style private SSH URL: <user>@<host>:<repo_path>
    const auto at = url.find('@');
    const auto colon = url.find(':');
    if (at == std::string_view::npos || colon == std::string_view::npos || colon <= at + 1 ||
        url.find('@', at + 1) != std::string_view::npos ||
        url.find(':', colon + 1) != std::string_view::npos) {
        return false;
    }
    const auto user = url.substr(0, at);
    const auto host = url.substr(at + 1, colon - (at + 1));
    const auto path = url.substr(colon + 1);
    if (!valid_ssh_user(user) || !valid_ssh_host(host)) {
        return false;
    }
    return !path.empty() && path.front() != '-' && path.find("..") == std::string_view::npos;
}
bool valid_git_rev(std::string_view rev) {
    return (rev.size() == 40 || rev.size() == 64) && lower_hex(rev);
}
bool valid_git_rev_spec(std::string_view rev) {
    return rev.size() >= 7 && rev.size() <= 64 && lower_hex(rev);
}
bool valid_git_ref(std::string_view ref) {
    if (ref.empty() || ref.size() > max_git_selector_bytes || ref.front() == '-' ||
        ref.front() == '/' || ref.back() == '/' || ref.back() == '.') {
        return false;
    }
    if (ref.find("..") != std::string_view::npos || ref.find("//") != std::string_view::npos ||
        ref.find("@{") != std::string_view::npos || ref.ends_with(".lock") ||
        ref.find(".lock/") != std::string_view::npos) {
        return false;
    }
    return std::all_of(ref.begin(), ref.end(), [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= 0x20 || byte >= 0x7f) {
            return false;
        }
        return c != '~' && c != '^' && c != ':' && c != '?' && c != '*' && c != '[' && c != '\\';
    });
}
bool valid_git_subdir(std::string_view subdir) {
    if (subdir.empty() || subdir.size() > max_git_selector_bytes || subdir.front() == '-') {
        return false;
    }
    for (size_t start = 0; start <= subdir.size();) {
        auto end = subdir.find('/', start);
        if (end == std::string_view::npos) {
            end = subdir.size();
        }
        const auto seg = subdir.substr(start, end - start);
        if (seg.empty() || seg == "." || seg == ".." || seg.front() == '-' ||
            std::any_of(seg.begin(), seg.end(), [](char c) {
                const auto byte = static_cast<unsigned char>(c);
                return byte <= 0x20 || byte >= 0x7f || c == '\\' || c == ':';
            })) {
            return false;
        }
        if (end == subdir.size()) {
            break;
        }
        start = end + 1;
    }
    return true;
}
bool valid_git_package_name(std::string_view package) {
    if (package.empty() || package.size() > max_git_selector_bytes || package.front() == '-' ||
        package.find("..") != std::string_view::npos) {
        return false;
    }
    return std::all_of(package.begin(), package.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-';
    });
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
        fail("PKG0001", "git dependency URLs use https://, ssh://, file://, or user@host:path, "
                        "at most " +
                            std::to_string(max_git_url) +
                            " bytes without spaces, '\\', brackets, or control characters");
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
namespace {
bool is_digits(std::string_view s) {
    return !s.empty() &&
           std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}
std::optional<uint64_t> parse_u64_strict(std::string_view s) {
    if (s.empty() || s.size() > 18 || (s.size() > 1 && s.front() == '0') || !is_digits(s)) {
        return std::nullopt;
    }
    uint64_t val = 0;
    for (char c : s) {
        val = val * 10 + static_cast<uint64_t>(c - '0');
    }
    return val;
}
bool valid_semver_ident(std::string_view s, bool check_numeric_leading_zero) {
    if (s.empty()) {
        return false;
    }
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              c == '-')) {
            return false;
        }
    }
    if (check_numeric_leading_zero && is_digits(s) && s.size() > 1 && s.front() == '0') {
        return false;
    }
    return true;
}
bool parse_dot_idents(std::string_view s, std::vector<std::string>* out,
                      bool check_numeric_leading_zero) {
    if (s.empty()) {
        return false;
    }
    for (size_t start = 0;;) {
        const auto dot = s.find('.', start);
        const auto part =
            s.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
        if (!valid_semver_ident(part, check_numeric_leading_zero)) {
            return false;
        }
        if (out) {
            out->emplace_back(part);
        }
        if (dot == std::string_view::npos) {
            return true;
        }
        start = dot + 1;
    }
}
struct SemVerComparator {
    enum class Op { Exact, Gt, Ge, Lt, Le, Tilde, Caret } op = Op::Caret;
    uint64_t major = 0, minor = 0, patch = 0;
    unsigned parts = 0; // 1, 2, or 3
    std::vector<std::string> pre;
};
std::string_view trim_spaces(std::string_view s) {
    while (!s.empty() && s.front() == ' ') {
        s.remove_prefix(1);
    }
    while (!s.empty() && s.back() == ' ') {
        s.remove_suffix(1);
    }
    return s;
}
std::optional<std::vector<SemVerComparator>> parse_semver_req(std::string_view req,
                                                              bool& is_wildcard) {
    is_wildcard = false;
    if (req.empty() || req.size() > max_git_selector_bytes || req.front() == '-' ||
        req.find("..") != std::string_view::npos) {
        return std::nullopt;
    }
    if (std::any_of(req.begin(), req.end(), [](char c) {
            const auto b = static_cast<unsigned char>(c);
            return b < 0x20 || b >= 0x7f;
        })) {
        return std::nullopt;
    }
    req = trim_spaces(req);
    if (req.empty()) {
        return std::nullopt;
    }
    if (req == "*") {
        is_wildcard = true;
        return std::vector<SemVerComparator>{};
    }
    std::vector<SemVerComparator> out;
    for (size_t start = 0;;) {
        const auto comma = req.find(',', start);
        auto part = trim_spaces(req.substr(
            start, comma == std::string_view::npos ? std::string_view::npos : comma - start));
        if (part.empty() || out.size() >= 16) {
            return std::nullopt;
        }
        SemVerComparator cmp;
        if (part.starts_with(">=")) {
            cmp.op = SemVerComparator::Op::Ge;
            part.remove_prefix(2);
        } else if (part.starts_with("<=")) {
            cmp.op = SemVerComparator::Op::Le;
            part.remove_prefix(2);
        } else if (part.starts_with('>')) {
            cmp.op = SemVerComparator::Op::Gt;
            part.remove_prefix(1);
        } else if (part.starts_with('<')) {
            cmp.op = SemVerComparator::Op::Lt;
            part.remove_prefix(1);
        } else if (part.starts_with('=')) {
            cmp.op = SemVerComparator::Op::Exact;
            part.remove_prefix(1);
        } else if (part.starts_with('^')) {
            cmp.op = SemVerComparator::Op::Caret;
            part.remove_prefix(1);
        } else if (part.starts_with('~')) {
            cmp.op = SemVerComparator::Op::Tilde;
            part.remove_prefix(1);
        }
        part = trim_spaces(part);
        if (part.empty()) {
            return std::nullopt;
        }
        const auto plus = part.find('+');
        if (plus != std::string_view::npos) {
            if (!parse_dot_idents(part.substr(plus + 1), nullptr, false)) {
                return std::nullopt;
            }
            part = part.substr(0, plus);
        }
        const auto dash = part.find('-');
        std::string_view pre_str;
        if (dash != std::string_view::npos) {
            pre_str = part.substr(dash + 1);
            if (!parse_dot_idents(pre_str, &cmp.pre, true)) {
                return std::nullopt;
            }
            part = part.substr(0, dash);
        }
        std::vector<uint64_t> nums;
        for (size_t p = 0;;) {
            const auto dot = part.find('.', p);
            const auto seg =
                part.substr(p, dot == std::string_view::npos ? std::string_view::npos : dot - p);
            const auto num = parse_u64_strict(seg);
            if (!num || nums.size() >= 3) {
                return std::nullopt;
            }
            nums.push_back(*num);
            if (dot == std::string_view::npos) {
                break;
            }
            p = dot + 1;
        }
        if (dash != std::string_view::npos && nums.size() != 3) {
            return std::nullopt;
        }
        cmp.parts = static_cast<unsigned>(nums.size());
        cmp.major = nums[0];
        cmp.minor = nums.size() >= 2 ? nums[1] : 0;
        cmp.patch = nums.size() >= 3 ? nums[2] : 0;
        out.push_back(std::move(cmp));
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    return out;
}
bool comparator_matches(const SemVer& v, const SemVerComparator& c) {
    const SemVer base{c.major, c.minor, c.patch, c.pre};
    const SemVer no_pre{c.major, c.minor, c.patch, {}};
    switch (c.op) {
    case SemVerComparator::Op::Exact:
        if (c.parts == 3) {
            return v == base;
        }
        if (c.parts == 2) {
            return v >= no_pre && v < SemVer{c.major, c.minor + 1, 0, {}};
        }
        return v >= no_pre && v < SemVer{c.major + 1, 0, 0, {}};
    case SemVerComparator::Op::Gt:
        if (c.parts == 3) {
            return v > base;
        }
        if (c.parts == 2) {
            return v >= SemVer{c.major, c.minor + 1, 0, {}};
        }
        return v >= SemVer{c.major + 1, 0, 0, {}};
    case SemVerComparator::Op::Ge:
        return v >= (c.parts == 3 ? base : no_pre);
    case SemVerComparator::Op::Lt:
        return v < (c.parts == 3 ? base : no_pre);
    case SemVerComparator::Op::Le:
        if (c.parts == 3) {
            return v <= base;
        }
        if (c.parts == 2) {
            return v < SemVer{c.major, c.minor + 1, 0, {}};
        }
        return v < SemVer{c.major + 1, 0, 0, {}};
    case SemVerComparator::Op::Tilde:
        if (v < (c.parts == 3 ? base : no_pre)) {
            return false;
        }
        if (c.parts == 1) {
            return v < SemVer{c.major + 1, 0, 0, {}};
        }
        return v < SemVer{c.major, c.minor + 1, 0, {}};
    case SemVerComparator::Op::Caret:
        if (v < (c.parts == 3 ? base : no_pre)) {
            return false;
        }
        if (c.parts == 1) {
            return v < SemVer{c.major + 1, 0, 0, {}};
        }
        if (c.parts == 2) {
            if (c.major > 0) {
                return v < SemVer{c.major + 1, 0, 0, {}};
            }
            return v < SemVer{0, c.minor + 1, 0, {}};
        }
        if (c.major > 0) {
            return v < SemVer{c.major + 1, 0, 0, {}};
        }
        if (c.minor > 0) {
            return v < SemVer{0, c.minor + 1, 0, {}};
        }
        return v < SemVer{0, 0, c.patch + 1, {}};
    }
    return false;
}
struct ScratchDir {
    fs::path path;
    ScratchDir(const ScratchDir&) = delete;
    ScratchDir& operator=(const ScratchDir&) = delete;
    explicit ScratchDir(fs::path p) : path(std::move(p)) {}
    ~ScratchDir() {
        if (!path.empty()) {
            try {
                remove_tree(path);
            } catch (...) {
                path.clear();
            }
        }
    }
    void release() noexcept {
        path.clear();
    }
};
Scratch create_git_scratch(const fs::path& cache, const std::string& prefix,
                           bool allow_file_protocol = false) {
    std::error_code error;
    fs::create_directories(cache, error);
    const auto scratch_root = cache / (prefix + temporary_suffix());
    const Scratch where{scratch_root / "no-hooks", scratch_root / "repo.git", scratch_root / "tree",
                        scratch_root / "no-config"};
    ScratchDir cleanup{scratch_root};
    fs::create_directories(where.tree, error);
    if (error) {
        fail("PKG0002", "cannot create the git scratch directory " + where.tree.string());
    }
    require_clean_config_git(where);
    if (auto init = run_git(where, {"init", "-q"}, allow_file_protocol); init.exit_code != 0) {
        fail("PKG0002", "git dependency init failed (exit " + std::to_string(init.exit_code) +
                            "): " + shown(init.err));
    }
    cleanup.release();
    return where;
}
void check_fetch_allowed(const std::string& url, GitFetch fetch) {
    if (!valid_git_url(url)) {
        fail("PKG0001", "git dependency URLs use https://, ssh://, file://, or user@host:path, "
                        "at most " +
                            std::to_string(max_git_url) +
                            " bytes without spaces, '\\', brackets, or control characters");
    }
    if (fetch == GitFetch::offline) {
        fail("PKG0002",
             "git dependency is not in the cache and --offline forbids fetching: " + url);
    }
    if (fetch == GitFetch::unprepared) {
        fail("PKG0007", "dependencies are not prepared; run crux fetch explicitly before checking");
    }
}
std::vector<std::pair<std::string, std::string>> parse_ls_remote_lines(std::string_view out) {
    std::vector<std::pair<std::string, std::string>> entries;
    for (size_t pos = 0; pos < out.size();) {
        auto nl = out.find('\n', pos);
        if (nl == std::string_view::npos) {
            nl = out.size();
        }
        auto line = out.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        pos = nl + 1;
        if (line.empty()) {
            continue;
        }
        const auto tab = line.find('\t');
        if (tab == std::string_view::npos) {
            continue;
        }
        const auto oid = line.substr(0, tab);
        const auto ref = line.substr(tab + 1);
        if (!valid_git_rev(oid) || ref.empty()) {
            continue;
        }
        entries.emplace_back(std::string(oid), std::string(ref));
    }
    return entries;
}
std::optional<std::pair<SemVer, bool>> parse_tag_version(std::string_view tag,
                                                         std::string_view package) {
    if (!package.empty() && tag.size() > package.size() + 1 && tag.starts_with(package) &&
        tag[package.size()] == '-') {
        auto rest = tag.substr(package.size() + 1);
        if (rest.starts_with('v')) {
            rest.remove_prefix(1);
        }
        if (auto sv = parse_semver(rest)) {
            return std::pair{*sv, true};
        }
    }
    auto bare = tag;
    if (bare.starts_with('v')) {
        bare.remove_prefix(1);
    }
    if (auto sv = parse_semver(bare)) {
        return std::pair{*sv, false};
    }
    return std::nullopt;
}
} // namespace

bool SemVer::operator==(const SemVer& other) const {
    return major == other.major && minor == other.minor && patch == other.patch && pre == other.pre;
}
bool SemVer::operator<(const SemVer& other) const {
    if (major != other.major) {
        return major < other.major;
    }
    if (minor != other.minor) {
        return minor < other.minor;
    }
    if (patch != other.patch) {
        return patch < other.patch;
    }
    if (pre.empty() != other.pre.empty()) {
        return !pre.empty(); // prerelease < release
    }
    const size_t n = std::min(pre.size(), other.pre.size());
    for (size_t i = 0; i < n; ++i) {
        if (pre[i] == other.pre[i]) {
            continue;
        }
        const bool a_num = is_digits(pre[i]);
        const bool b_num = is_digits(other.pre[i]);
        if (a_num != b_num) {
            return a_num; // numeric identifiers always have lower precedence than non-numeric
        }
        if (a_num) {
            if (pre[i].size() != other.pre[i].size()) {
                return pre[i].size() < other.pre[i].size();
            }
            return pre[i] < other.pre[i];
        }
        return pre[i] < other.pre[i];
    }
    return pre.size() < other.pre.size();
}
std::optional<SemVer> parse_semver(std::string_view text) {
    if (text.empty() || text.size() > max_git_selector_bytes) {
        return std::nullopt;
    }
    const auto plus = text.find('+');
    if (plus != std::string_view::npos) {
        if (!parse_dot_idents(text.substr(plus + 1), nullptr, false)) {
            return std::nullopt;
        }
        text = text.substr(0, plus);
    }
    SemVer out;
    const auto dash = text.find('-');
    if (dash != std::string_view::npos) {
        if (!parse_dot_idents(text.substr(dash + 1), &out.pre, true)) {
            return std::nullopt;
        }
        text = text.substr(0, dash);
    }
    const auto d1 = text.find('.');
    const auto d2 = d1 == std::string_view::npos ? std::string_view::npos : text.find('.', d1 + 1);
    if (d1 == std::string_view::npos || d2 == std::string_view::npos ||
        text.find('.', d2 + 1) != std::string_view::npos) {
        return std::nullopt;
    }
    const auto maj = parse_u64_strict(text.substr(0, d1));
    const auto min = parse_u64_strict(text.substr(d1 + 1, d2 - d1 - 1));
    const auto pat = parse_u64_strict(text.substr(d2 + 1));
    if (!maj || !min || !pat) {
        return std::nullopt;
    }
    out.major = *maj;
    out.minor = *min;
    out.patch = *pat;
    return out;
}
bool valid_semver_req(std::string_view req) {
    bool wildcard = false;
    return parse_semver_req(req, wildcard).has_value();
}
bool semver_req_matches(const SemVer& version, std::string_view req) {
    bool wildcard = false;
    const auto cmps = parse_semver_req(req, wildcard);
    if (!cmps) {
        return false;
    }
    if (wildcard) {
        return version.pre.empty();
    }
    for (const auto& c : *cmps) {
        if (!comparator_matches(version, c)) {
            return false;
        }
    }
    if (!version.pre.empty()) {
        const bool same_patch_pre = std::any_of(cmps->begin(), cmps->end(), [&](const auto& c) {
            return !c.pre.empty() && c.major == version.major && c.minor == version.minor &&
                   c.patch == version.patch;
        });
        if (!same_patch_pre) {
            return false;
        }
    }
    return true;
}
bool has_package_semver_tags(const std::vector<GitTagRef>& tags, std::string_view package) {
    if (package.empty()) {
        return false;
    }
    return std::any_of(tags.begin(), tags.end(), [&](const GitTagRef& item) {
        const auto parsed = parse_tag_version(item.tag, package);
        return parsed && parsed->second;
    });
}
bool has_package_semver_tags(const std::vector<std::string>& tags, std::string_view package) {
    if (package.empty()) {
        return false;
    }
    return std::any_of(tags.begin(), tags.end(), [&](const std::string& tag) {
        const auto parsed = parse_tag_version(tag, package);
        return parsed && parsed->second;
    });
}
bool tag_matches_semver_reqs(std::string_view tag, const std::vector<std::string>& reqs,
                             std::string_view package, bool has_pkg_prefixed_tags) {
    const auto parsed = parse_tag_version(tag, package);
    if (!parsed) {
        return false;
    }
    if (has_pkg_prefixed_tags && !parsed->second) {
        return false;
    }
    return std::all_of(reqs.begin(), reqs.end(), [&](const std::string& req) {
        return semver_req_matches(parsed->first, req);
    });
}
std::string_view git_subdir_basename(std::string_view subdir) {
    while (!subdir.empty() && subdir.back() == '/') {
        subdir.remove_suffix(1);
    }
    const auto slash = subdir.rfind('/');
    return slash == std::string_view::npos ? subdir : subdir.substr(slash + 1);
}
std::optional<GitTagRef> select_semver_tag(const std::vector<GitTagRef>& tags,
                                           const std::vector<std::string>& reqs,
                                           std::string_view package, std::string_view subdir) {
    const auto pick_with = [&](std::string_view pkg_prefix, bool only_prefixed) {
        std::optional<std::pair<SemVer, GitTagRef>> best;
        for (const auto& item : tags) {
            const auto parsed = parse_tag_version(item.tag, pkg_prefix);
            if (!parsed || (only_prefixed && !parsed->second)) {
                continue;
            }
            const bool ok = std::all_of(reqs.begin(), reqs.end(), [&](const std::string& req) {
                return semver_req_matches(parsed->first, req);
            });
            if (!ok) {
                continue;
            }
            if (!best || best->first < parsed->first ||
                (best->first == parsed->first && best->second.tag < item.tag)) {
                best = {parsed->first, item};
            }
        }
        return best ? std::optional<GitTagRef>(best->second) : std::nullopt;
    };
    if (!package.empty()) {
        const bool pkg_only = has_package_semver_tags(tags, package);
        return pick_with(package, pkg_only);
    }
    const auto sub_base = git_subdir_basename(subdir);
    if (!sub_base.empty()) {
        if (auto prefixed = pick_with(sub_base, true)) {
            return prefixed;
        }
    }
    return pick_with("", false);
}

std::string git_resolve_tag(const std::string& url, const std::string& tag, GitFetch fetch) {
    if (!valid_git_ref(tag)) {
        fail("PKG0001", "git dependency tag must be 1..256 bytes of safe printable ASCII "
                        "without spaces, '..', or leading '-'");
    }
    check_fetch_allowed(url, fetch);
    const bool allow_file = url.starts_with("file://");
    const auto cache = open_git_cache();
    const auto where = create_git_scratch(cache, "ls-", allow_file);
    const ScratchDir cleanup{where.repository.parent_path()};
    const std::string ref = "refs/tags/" + tag;
    const auto out = run_git(where, {"ls-remote", "--tags", "--", url, ref, ref + "^{}"},
                             url.starts_with("file://"), git_ls_remote_limit);
    if (out.exit_code != 0 || out.truncated) {
        fail("PKG0002", "git ls-remote failed for " + url + ": " + shown(out.err));
    }
    std::string direct, peeled;
    for (const auto& [oid, line_ref] : parse_ls_remote_lines(out.out)) {
        if (line_ref == ref + "^{}") {
            peeled = oid;
        } else if (line_ref == ref) {
            direct = oid;
        }
    }
    const std::string& chosen = !peeled.empty() ? peeled : direct;
    if (chosen.empty()) {
        fail("PKG0002", "git tag '" + tag + "' not found in " + url);
    }
    return chosen;
}
std::string git_resolve_branch(const std::string& url, const std::string& branch, GitFetch fetch) {
    if (!valid_git_ref(branch)) {
        fail("PKG0001", "git dependency branch must be 1..256 bytes of safe printable ASCII "
                        "without spaces, '..', or leading '-'");
    }
    check_fetch_allowed(url, fetch);
    const bool allow_file = url.starts_with("file://");
    const auto cache = open_git_cache();
    const auto where = create_git_scratch(cache, "ls-", allow_file);
    const ScratchDir cleanup{where.repository.parent_path()};
    const std::string ref = "refs/heads/" + branch;
    const auto out = run_git(where, {"ls-remote", "--heads", "--", url, ref},
                             url.starts_with("file://"), git_ls_remote_limit);
    if (out.exit_code != 0 || out.truncated) {
        fail("PKG0002", "git ls-remote failed for " + url + ": " + shown(out.err));
    }
    for (const auto& [oid, line_ref] : parse_ls_remote_lines(out.out)) {
        if (line_ref == ref) {
            return oid;
        }
    }
    fail("PKG0002", "git branch '" + branch + "' not found in " + url);
}
std::vector<GitTagRef> git_list_tags(const std::string& url, GitFetch fetch) {
    check_fetch_allowed(url, fetch);
    const bool allow_file = url.starts_with("file://");
    const auto cache = open_git_cache();
    const auto where = create_git_scratch(cache, "ls-", allow_file);
    const ScratchDir cleanup{where.repository.parent_path()};
    const auto out = run_git(where, {"ls-remote", "--tags", "--", url}, url.starts_with("file://"),
                             git_ls_remote_limit);
    if (out.exit_code != 0 || out.truncated) {
        fail("PKG0002", "git ls-remote failed for " + url + ": " + shown(out.err));
    }
    std::map<std::string, std::pair<std::string, std::string>> by_tag;
    constexpr std::string_view prefix = "refs/tags/";
    for (const auto& [oid, line_ref] : parse_ls_remote_lines(out.out)) {
        if (!line_ref.starts_with(prefix)) {
            continue;
        }
        auto name = line_ref.substr(prefix.size());
        const bool is_peeled = name.ends_with("^{}");
        if (is_peeled) {
            name.resize(name.size() - 3);
        }
        if (!valid_git_ref(name)) {
            continue;
        }
        auto& slot = by_tag[name];
        if (is_peeled) {
            slot.second = oid;
        } else {
            slot.first = oid;
        }
    }
    std::vector<GitTagRef> result;
    result.reserve(by_tag.size());
    for (auto& [tag, oids] : by_tag) {
        std::string chosen = !oids.second.empty() ? std::move(oids.second) : std::move(oids.first);
        if (!chosen.empty()) {
            result.push_back({tag, std::move(chosen)});
        }
    }
    return result;
}
std::string git_resolve_short_rev(const std::string& url, const std::string& rev_spec,
                                  GitFetch fetch) {
    if (!valid_git_url(url)) {
        fail("PKG0001", "git dependency URLs use https://, ssh://, file://, or user@host:path, "
                        "at most " +
                            std::to_string(max_git_url) +
                            " bytes without spaces, '\\', brackets, or control characters");
    }
    if (!valid_git_rev_spec(rev_spec)) {
        fail("PKG0001", "git dependency rev must be a 7- to 64-digit lower-case hex commit hash");
    }
    if (valid_git_rev(rev_spec)) {
        return rev_spec;
    }
    check_fetch_allowed(url, fetch);
    const bool allow_file = url.starts_with("file://");
    const auto cache = open_git_cache();
    const auto where = create_git_scratch(cache, "rev-", allow_file);
    const ScratchDir cleanup{where.repository.parent_path()};
    if (auto fetched = run_git(
            where, {"fetch", "-q", "--no-tags", "--", url, "+refs/*:refs/fetched/*"}, allow_file);
        fetched.exit_code != 0) {
        fail("PKG0002", "git dependency fetch failed (exit " + std::to_string(fetched.exit_code) +
                            "): " + shown(fetched.err));
    }
    const auto disambig = run_git(where, {"rev-parse", "--disambiguate=" + rev_spec}, allow_file,
                                  git_ls_remote_limit);
    if (disambig.exit_code != 0 || disambig.truncated) {
        fail("PKG0002",
             "git dependency short rev lookup failed for " + url + ": " + shown(disambig.err));
    }
    std::vector<std::string> commits;
    for (size_t start = 0; start < disambig.out.size();) {
        auto end = disambig.out.find('\n', start);
        if (end == std::string_view::npos) {
            end = disambig.out.size();
        }
        auto line = disambig.out.substr(start, end - start);
        while (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        start = end + 1;
        if (!valid_git_rev(line) || !line.starts_with(rev_spec)) {
            continue;
        }
        auto kind = run_git(where, {"cat-file", "-t", "--", line}, allow_file);
        while (!kind.out.empty() && (kind.out.back() == '\n' || kind.out.back() == '\r')) {
            kind.out.pop_back();
        }
        if (kind.exit_code == 0 && kind.out == "commit") {
            commits.push_back(std::move(line));
            if (commits.size() >= 3) {
                break;
            }
        }
    }
    if (commits.empty()) {
        fail("PKG0002",
             "git dependency short rev could not be resolved in " + url + ": " + rev_spec);
    }
    if (commits.size() > 1) {
        fail("PKG0002", "ambiguous git dependency short rev '" + rev_spec + "' in " + url +
                            " (matches multiple commits: " + commits[0].substr(0, 12) + ", " +
                            commits[1].substr(0, 12) + (commits.size() > 2 ? ", ..." : "") + ")");
    }
    const std::string full_rev = commits[0];
    const auto key = cache_key(url, full_rev);
    auto directory = cache / key;
    std::error_code error;
    if (!fs::is_directory(directory, error)) {
        if (auto checkout =
                run_git(where, {"checkout", "-q", "--detach", full_rev, "--"}, allow_file);
            checkout.exit_code != 0) {
            fail("PKG0002", "git dependency checkout failed (exit " +
                                std::to_string(checkout.exit_code) + "): " + shown(checkout.err));
        }
        fs::rename(where.tree, directory, error);
        if (error && !fs::is_directory(directory)) {
            fail("PKG0002", "cannot publish the git dependency checkout " + directory.string());
        }
    }
    directory = fs::canonical(directory);
    if (!registry().contains(directory)) {
        registry().emplace(directory, GitSource{url, full_rev, tree_checksum(directory)});
    }
    return full_rev;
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
