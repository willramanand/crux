#include "c_source.hpp"

#include "codegen/pool.hpp"
#include "config.hpp"
#include "git_source.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>

namespace crux::project {
namespace {

[[noreturn]] void fail_cs(const std::string& code, const std::string& message) {
    throw Error(code, message);
}

std::string sanitize_error_output(std::string_view text) {
    std::string out(text.substr(0, 1024));
    for (char& c : out) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (c != '\n' && (u < 0x20 || u == 0x7f || u > 0x7f)) {
            c = '?';
        }
    }
    return out;
}

fs::path confine_existing_path(const fs::path& base, const fs::path& rel, bool is_dir,
                               const std::string& where) {
    if (rel.empty() || rel.is_absolute() || rel.has_root_name() || rel.has_root_directory()) {
        fail_cs("PKG0001", where + " path must be relative to its dependency root");
    }
    for (const auto& part : rel) {
        if (part == "..") {
            fail_cs("PKG0001", where + " path cannot contain '..'");
        }
    }
    std::error_code ec;
    const auto canon_base = fs::canonical(base, ec);
    if (ec || canon_base.empty()) {
        fail_cs("PKG0002", where + " base directory is unavailable");
    }
    // Check no symlink along the path inside base.
    require_no_links(canon_base, rel, where);
    const auto full = fs::weakly_canonical(canon_base / rel, ec);
    const auto relative = full.lexically_relative(canon_base);
    if (ec || full.empty() || relative.empty() || *relative.begin() == ".." ||
        relative.is_absolute()) {
        fail_cs("PKG0001", where + " path resolves outside its dependency root");
    }
    if (is_dir ? !fs::is_directory(full, ec) : !fs::is_regular_file(full, ec)) {
        fail_cs("PKG0002", where + (is_dir ? " directory does not exist" : " file does not exist"));
    }
    return full;
}

std::vector<fs::path> split_include_env(std::string_view value) {
    std::vector<fs::path> out;
#ifdef _WIN32
    constexpr char sep = ';';
#else
    constexpr char sep = ':';
#endif
    size_t start = 0;
    while (start <= value.size()) {
        size_t end = value.find(sep, start);
        if (end == std::string_view::npos) {
            end = value.size();
        }
        const auto part = value.substr(start, end - start);
        start = end + 1;
        if (!part.empty()) {
            std::error_code ec;
            auto canon = fs::weakly_canonical(fs::path(part), ec);
            if (!ec && !canon.empty() && fs::is_directory(canon, ec)) {
                out.push_back(std::move(canon));
            }
        }
    }
    return out;
}

// Clang's own builtin resource include directory (`<clang>/../lib/clang/<ver>/include` or
// `<clang>/clang/<ver>/include`) holding `stddef.h`; the highest numeric version wins.
std::optional<fs::path> clang_builtin_include() {
    if (std::string_view(CRUX_CLANG_PATH).empty()) {
        return std::nullopt;
    }
    std::error_code ec;
    const fs::path clang_exe = fs::weakly_canonical(fs::path(CRUX_CLANG_PATH), ec);
    if (ec || clang_exe.empty() || !clang_exe.is_absolute()) {
        return std::nullopt;
    }
    std::vector<fs::path> found;
    const fs::path parent = clang_exe.parent_path();
    for (const fs::path& base : {parent.parent_path() / "lib" / "clang", parent / "clang"}) {
        std::error_code dir_ec;
        if (!fs::is_directory(base, dir_ec)) {
            continue;
        }
        std::error_code it_ec;
        for (fs::directory_iterator it(base, it_ec), end; !it_ec && it != end;
             it.increment(it_ec)) {
            std::error_code file_ec;
            const fs::path inc_dir = it->path() / "include";
            if (fs::is_regular_file(inc_dir / "stddef.h", file_ec)) {
                auto canon_inc = fs::weakly_canonical(inc_dir, file_ec);
                if (!file_ec && !canon_inc.empty()) {
                    found.push_back(std::move(canon_inc));
                } else {
                    found.push_back(inc_dir);
                }
            }
        }
    }
    if (found.empty()) {
        return std::nullopt;
    }
    return *std::max_element(found.begin(), found.end(), [](const fs::path& a, const fs::path& b) {
        const auto version = [](const fs::path& p) {
            const std::string name = p.parent_path().filename().string();
            int number = 0;
            const auto parsed = std::from_chars(name.data(), name.data() + name.size(), number);
            return parsed.ec == std::errc() ? number : 0;
        };
        return version(a) < version(b);
    });
}

std::vector<fs::path> host_system_include_roots() {
    std::vector<fs::path> roots;
    const auto append_all = [&](const std::vector<fs::path>& list) {
        for (const auto& p : list) {
            if (std::find(roots.begin(), roots.end(), p) == roots.end()) {
                roots.push_back(p);
            }
        }
    };
    const std::string configured = CRUX_HOST_INCLUDE;
    if (!configured.empty()) {
        append_all(split_include_env(configured));
    }
    if (const auto env_inc = environment_value("INCLUDE"); env_inc && !env_inc->empty()) {
        append_all(split_include_env(*env_inc));
    }
    // Clang's own builtin resource include directory (`<clang>/../lib/clang/<ver>/include`).
    if (!std::string_view(CRUX_CLANG_PATH).empty()) {
        std::error_code ec;
        const auto clang_dir = fs::path(CRUX_CLANG_PATH).parent_path();
        const auto clang_lib = fs::weakly_canonical(clang_dir.parent_path() / "lib" / "clang", ec);
        if (!ec && fs::is_directory(clang_lib, ec)) {
            roots.push_back(clang_lib);
        }
    }
    if (const auto builtin_inc = clang_builtin_include()) {
        if (std::find(roots.begin(), roots.end(), *builtin_inc) == roots.end()) {
            roots.push_back(*builtin_inc);
        }
    }
#ifdef _WIN32
    for (const char* env_name : {"ProgramFiles", "ProgramFiles(x86)", "SystemRoot"}) {
        if (const auto val = environment_value(env_name); val && !val->empty()) {
            std::error_code ec;
            auto canon = fs::weakly_canonical(fs::path(*val), ec);
            if (!ec && !canon.empty()) {
                roots.push_back(std::move(canon));
            }
        }
    }
#else
    for (const char* sys_dir : {"/usr/include", "/usr/local/include", "/usr/lib", "/lib"}) {
        std::error_code ec;
        auto canon = fs::weakly_canonical(fs::path(sys_dir), ec);
        if (!ec && fs::is_directory(canon, ec)) {
            roots.push_back(std::move(canon));
        }
    }
#endif
    return roots;
}

bool is_under_root(const fs::path& path, const fs::path& root) {
    if (root.empty()) {
        return false;
    }
    std::error_code ec;
    const auto c_path = fs::weakly_canonical(path, ec);
    const auto c_root = fs::weakly_canonical(root, ec);
    if (ec || c_path.empty() || c_root.empty()) {
        return false;
    }
    const auto rel = c_path.lexically_relative(c_root);
    return !rel.empty() && *rel.begin() != ".." && !rel.is_absolute();
}

std::string effective_std(const CSource& cs) {
    if (!cs.std_ver.empty()) {
        return cs.std_ver;
    }
    return cs.lang == "c++" ? "c++17" : "c11";
}

std::string spec_identity(const CSource& cs, const fs::path& base, const std::string& git_checksum,
                          const std::vector<std::string>& target_links) {
    std::ostringstream out;
    out << "name=" << cs.name << "\nlang=" << cs.lang << "\nstd=" << effective_std(cs)
        << "\ngit=" << cs.git << "\nrev=" << cs.rev << "\nchecksum=" << git_checksum
        << "\nsubdir=" << cs.subdir.generic_string() << "\nprefix=" << cs.symbol_prefix;
    if (cs.git.empty()) {
        out << "\nbase=" << fs::weakly_canonical(base).generic_string();
    }
    for (const auto& f : cs.files) {
        out << "\nfile=" << f.generic_string();
    }
    for (const auto& i : cs.includes) {
        out << "\ninc=" << i.generic_string();
    }
    for (const auto& [k, v] : cs.defines) {
        out << "\ndef=" << k << "=" << v;
    }
    for (const auto& l : target_links) {
        out << "\nlink=" << l;
    }
    out << "\nlicense=" << cs.license << "\nnotice=" << cs.notice.generic_string();
    return fingerprint(out.str());
}

void write_archive(const std::vector<fs::path>& objects, const fs::path& archive_path,
                   const std::string& where) {
    if (std::string_view(CRUX_ARCHIVER_PATH).empty()) {
        fail_cs("PKG0002", where + ": no archiver (lld-link / llvm-ar) configured");
    }
    const auto staged = archive_path.parent_path() / (archive_path.filename().string() + ".staged");
    std::error_code ec;
    fs::remove(staged, ec);
    std::vector<std::string> args{fs::path(CRUX_ARCHIVER_PATH).string()};
#ifdef _WIN32
    args.push_back("/lib");
    args.push_back("/nologo");
    args.push_back("/out:" + staged.string());
#else
    args.push_back("qcsDL");
    args.push_back(staged.string());
#endif
    for (const auto& obj : objects) {
        args.push_back(obj.string());
    }
    const auto res = capture_process(args, 65536, false, c_source_compile_timeout_ms);
    if (res.exit_code != 0) {
        fs::remove(staged, ec);
        fail_cs("PKG0001",
                where + " archiver failed:\n" + sanitize_error_output(res.err + res.out));
    }
    fs::rename(staged, archive_path, ec);
    if (ec) {
        fs::remove(staged, ec);
        fail_cs("PKG0003", where + ": failed to publish static archive");
    }
}

bool depfile_meta_matches(const fs::path& meta_path, const fs::path& obj_path,
                          const std::string& expected_key, const fs::path& source_base,
                          const std::vector<fs::path>& sys_roots) {
    std::error_code ec;
    if (!fs::is_regular_file(obj_path, ec) || !fs::is_regular_file(meta_path, ec)) {
        return false;
    }
    const auto meta = read_bounded(meta_path, max_c_source_depfile_bytes);
    if (meta.status != BoundedRead::Ok) {
        return false;
    }
    std::istringstream in(meta.text);
    std::string line;
    if (!std::getline(in, line) || line != "crux-cobj-1") {
        return false;
    }
    if (!std::getline(in, line) || line != expected_key) {
        return false;
    }
    while (std::getline(in, line)) {
        const auto tab = line.find('\t');
        if (tab == std::string::npos) {
            return false;
        }
        const auto digest = line.substr(0, tab);
        const fs::path dep(line.substr(tab + 1));
        if (!fs::is_regular_file(dep, ec)) {
            return false;
        }
        // Re-check confinement in case a symlink appeared since cache write.
        if (!is_under_root(dep, source_base) &&
            std::none_of(sys_roots.begin(), sys_roots.end(),
                         [&](const fs::path& r) { return is_under_root(dep, r); })) {
            return false;
        }
        if (file_fingerprint(dep) != digest) {
            return false;
        }
    }
    return true;
}

} // namespace

std::vector<fs::path> parse_c_source_depfile(std::string_view content, const fs::path& source_base,
                                             const std::vector<fs::path>& system_roots) {
    if (content.size() > max_c_source_depfile_bytes) {
        fail_cs("PKG0001", "[c-source] depfile exceeds 1 MiB safety limit");
    }
    if (content.find('\0') != std::string_view::npos) {
        fail_cs("PKG0001", "[c-source] depfile contains NUL byte");
    }
    // Unfold backslash line continuations (both `\\\r\n` and `\\\n`).
    std::string flat;
    flat.reserve(content.size());
    for (size_t i = 0; i < content.size(); ++i) {
        if (content[i] == '\\') {
            if (i + 1 < content.size() && content[i + 1] == '\n') {
                ++i;
                flat.push_back(' ');
                continue;
            }
            if (i + 2 < content.size() && content[i + 1] == '\r' && content[i + 2] == '\n') {
                i += 2;
                flat.push_back(' ');
                continue;
            }
        }
        flat.push_back(content[i]);
    }
    // Find `<target>: <deps...>` (`:` followed by space or end-of-line; ignore Windows drive
    // `C:\`).
    size_t colon = std::string::npos;
    for (size_t i = 0; i < flat.size(); ++i) {
        if (flat[i] == ':' && (i + 1 == flat.size() || flat[i + 1] == ' ' || flat[i + 1] == '\t' ||
                               flat[i + 1] == '\n' || flat[i + 1] == '\r')) {
            colon = i;
            break;
        }
    }
    if (colon == std::string::npos) {
        fail_cs("PKG0001", "[c-source] malformed depfile (missing ':' separator)");
    }

    std::vector<fs::path> deps;
    size_t pos = colon + 1;
    while (pos < flat.size()) {
        while (pos < flat.size() &&
               (flat[pos] == ' ' || flat[pos] == '\t' || flat[pos] == '\r' || flat[pos] == '\n')) {
            ++pos;
        }
        if (pos >= flat.size()) {
            break;
        }
        std::string token;
        while (pos < flat.size() && flat[pos] != ' ' && flat[pos] != '\t' && flat[pos] != '\r' &&
               flat[pos] != '\n') {
            if (flat[pos] == '\\' && pos + 1 < flat.size() &&
                (flat[pos + 1] == ' ' || flat[pos + 1] == '#' || flat[pos + 1] == '\\')) {
                token.push_back(flat[pos + 1]);
                pos += 2;
            } else if (flat[pos] == '$' && pos + 1 < flat.size() && flat[pos + 1] == '$') {
                token.push_back('$');
                pos += 2;
            } else {
                token.push_back(flat[pos]);
                ++pos;
            }
        }
        if (token.empty()) {
            continue;
        }
        if (deps.size() >= max_c_source_depfile_deps) {
            fail_cs("PKG0001", "[c-source] depfile exceeds max dependency limit (" +
                                   std::to_string(max_c_source_depfile_deps) + ")");
        }
        const fs::path raw_dep(token);
        const fs::path candidate = raw_dep.is_absolute() ? raw_dep : (source_base / raw_dep);
        std::error_code ec;
        const auto canon = fs::weakly_canonical(candidate, ec);
        if (ec || canon.empty()) {
            fail_cs("PKG0001", "[c-source] depfile references unresolvable path");
        }
        const bool in_source = is_under_root(canon, source_base);
        const bool in_system =
            std::any_of(system_roots.begin(), system_roots.end(),
                        [&](const fs::path& r) { return is_under_root(canon, r); });
        if (!in_source && !in_system) {
            fail_cs("PKG0001",
                    "[c-source] header escapes dependency root: " + sanitize_error_output(token));
        }
        if (!raw_dep.is_absolute() || !in_system) {
            for (const auto& seg : raw_dep) {
                if (seg == "..") {
                    fail_cs("PKG0001", "[c-source] depfile contains parent traversal '..'");
                }
            }
        }
        if (in_source && std::find(deps.begin(), deps.end(), canon) == deps.end()) {
            deps.push_back(canon);
        }
    }
    return deps;
}

CSourceBuildResult prepare_c_sources(const Graph& graph, const FeatureSets& feature_sets,
                                     const TargetDescription& target, const std::string& profile,
                                     int opt_level, const std::string& debug_level, GitFetch fetch,
                                     bool compile, const fs::path* cache_dir) {
    CSourceBuildResult out;
    const auto& entry = graph.packages.at(graph.entry);
    const auto sys_roots = host_system_include_roots();
    const bool custom_cache = cache_dir != nullptr && !cache_dir->empty();
    const auto state_dir = state_dir_name(entry.root);
    const fs::path cache_root =
        custom_cache ? (*cache_dir / "c-source") : (entry.root / state_dir / "c-source");

    if (compile) {
        if (custom_cache) {
            fs::create_directories(*cache_dir);
            require_no_links(*cache_dir, fs::path("c-source"), "c-source cache");
        } else {
            require_no_links(entry.root, fs::path(state_dir) / "c-source", "c-source cache");
        }
        fs::create_directories(cache_root);
    }

    struct Seen {
        std::string spec_hash;
        std::string pkg_id;
    };
    std::map<std::string, Seen> seen;
    std::set<std::string> synthetic_modules;

    for (const auto& [pkg_id, pkg] : graph.packages) {
        const auto enabled_it = feature_sets.find(pkg_id);
        const std::vector<std::string> no_feats;
        const auto& enabled_feats =
            enabled_it == feature_sets.end() ? no_feats : enabled_it->second;

        for (const auto& [cs_name, cs] : pkg.c_sources) {
            const std::string where = "[c-source." + cs_name + "]";
            if (!cs.feature.empty()) {
                if (std::find(enabled_feats.begin(), enabled_feats.end(), cs.feature) ==
                    enabled_feats.end()) {
                    continue; // feature gate closed
                }
            }

            if (cs.lang == "c++") {
                out.used_cpp = true;
            }

            // 1. Resolve dependency root (git checkout or contained local path or pkg.root).
            fs::path base;
            std::string git_checksum;
            if (!cs.git.empty()) {
                if (fetch == GitFetch::unprepared) {
                    // Check without network? Callers using check still validate checkout existence
                    // when git_checkout is invoked with offline/unprepared.
                }
                const auto checkout = git_checkout(cs.git, cs.rev, fetch);
                if (const auto* origin = git_origin(checkout)) {
                    git_checksum = origin->checksum;
                }
                base = cs.subdir.empty()
                           ? checkout
                           : confine_existing_path(checkout, cs.subdir, true, where + " subdir");
            } else if (!cs.path.empty()) {
                base = confine_existing_path(pkg.root, cs.path, true, where + " path");
            } else {
                std::error_code ec;
                base = fs::canonical(pkg.root, ec);
                if (ec || base.empty()) {
                    fail_cs("PKG0002", where + ": package root unavailable");
                }
            }

            // Collect target links (`all` + OS-specific).
            std::vector<std::string> cs_links;
            for (const char* key : {"all", target.os}) {
                if (auto it = cs.links.find(key); it != cs.links.end()) {
                    for (const auto& lib : it->second) {
                        if (std::find(cs_links.begin(), cs_links.end(), lib) == cs_links.end()) {
                            cs_links.push_back(lib);
                        }
                    }
                }
            }

            // Dedup / clash check (D-GX.16).
            const auto hash = spec_identity(cs, base, git_checksum, cs_links);
            if (auto it = seen.find(cs_name); it != seen.end()) {
                if (it->second.spec_hash != hash) {
                    std::string message = where;
                    message.append(" conflicts with another package's [c-source.").append(cs_name);
                    message.append("] (different source, files, or defines)");
                    fail_cs("PKG0001", message);
                }
                continue; // identical spec deduplicates
            }
            seen.emplace(cs_name, Seen{hash, pkg_id});

            // Record lock metadata row.
            CSourceLock lock_row;
            lock_row.name = cs_name;
            lock_row.source = cs.git.empty() ? "path" : "git";
            lock_row.git = cs.git;
            lock_row.rev = cs.rev;
            lock_row.checksum = git_checksum;
            lock_row.license = cs.license;
            lock_row.notice = cs.notice.generic_string();
            out.lock_rows.push_back(lock_row);

            // Validate notice file if declared.
            if (!cs.notice.empty()) {
                (void)confine_existing_path(base, cs.notice, false, where + " notice");
            }

            // Confine all files, includes, and headers strictly inside `base`.
            std::vector<fs::path> src_files;
            src_files.reserve(cs.files.size());
            for (const auto& f : cs.files) {
                src_files.push_back(confine_existing_path(base, f, false, where + " files"));
            }
            std::vector<fs::path> inc_dirs;
            inc_dirs.reserve(cs.includes.size());
            for (const auto& inc : cs.includes) {
                inc_dirs.push_back(confine_existing_path(base, inc, true, where + " includes"));
            }
            std::vector<fs::path> hdr_files;
            hdr_files.reserve(cs.headers.size());
            for (const auto& h : cs.headers) {
                hdr_files.push_back(confine_existing_path(base, h, false, where + " headers"));
            }

            // Append target links cleanly.
            for (const auto& lib : cs_links) {
                if (std::find(out.link_libraries.begin(), out.link_libraries.end(), lib) ==
                    out.link_libraries.end()) {
                    out.link_libraries.push_back(lib);
                }
            }

            const fs::path cs_cache = cache_root / cs_name;
            // Synthetic `[c-import]` bridge if headers are declared.
            if (!hdr_files.empty()) {
                const std::string mod_name = cs.module.empty() ? ("c::" + cs_name) : cs.module;
                if (!synthetic_modules.insert(mod_name).second) {
                    std::string message = where;
                    message.append(" module '").append(mod_name);
                    message.append("' duplicates another c-source module");
                    fail_cs("PKG0001", message);
                }
                CImport synth;
                synth.name = "csource_" + cs_name;
                synth.module = mod_name;
                synth.includes = inc_dirs;
                synth.clang_builtins = true;
                synth.env_bases.push_back(base);
                for (const auto& [k, v] : cs.defines) {
                    synth.defines.push_back(v.empty() ? k : std::string(k).append("=").append(v));
                }
                if (hdr_files.size() == 1) {
                    synth.header = hdr_files[0];
                } else {
                    if (compile) {
                        require_no_links(cache_root, cs_name, "c-source cache directory");
                        fs::create_directories(cs_cache);
                        std::string umbrella;
                        for (const auto& h : hdr_files) {
                            umbrella += "#include \"" + h.generic_string() + "\"\n";
                        }
                        const auto umb_path = cs_cache / "umbrella.h";
                        require_no_links(cache_root, fs::path(cs_name) / "umbrella.h",
                                         "umbrella header");
                        write_file(umb_path, umbrella);
                        synth.header = umb_path;
                        synth.env_bases.push_back(fs::canonical(cs_cache));
                    } else {
                        synth.header = hdr_files[0];
                    }
                }
                out.synthetic_c_imports.push_back(std::move(synth));
            }

            if (!compile) {
                continue; // `crux fetch` only fetched checkouts & validated paths
            }

            if (std::string_view(CRUX_CLANG_PATH).empty()) {
                fail_cs("PKG0002", where + ": no clang binary configured for C compilation");
            }
            require_no_links(cache_root, cs_name, "c-source cache directory");
            fs::create_directories(cs_cache);

            // Compile each translation unit with object cache (`crux-cobj-1`) & bounded depfile.
            std::vector<fs::path> objects(src_files.size());
            struct PendingTu {
                size_t idx = 0;
                fs::path src;
                std::string src_digest;
                std::string compile_key;
                fs::path obj_path;
                fs::path dep_path;
                fs::path meta_path;
            };
            std::vector<PendingTu> pending;
            const std::string opt_flag = opt_level == 0 ? "-O0" : (opt_level >= 3 ? "-O3" : "-O2");
            const std::string std_flag = "-std=" + effective_std(cs);
            const std::string lang_flag = cs.lang == "c++" ? "c++" : "c";
            const auto builtin_inc = clang_builtin_include();

            for (size_t idx = 0; idx < src_files.size(); ++idx) {
                const auto& src = src_files[idx];
                const auto src_digest = file_fingerprint(src);
                std::ostringstream key_buf;
                key_buf << "crux-cobj-1|" << profile << "|" << target.llvm_triple << "|" << opt_flag
                        << "|" << debug_level << "|" << cs.lang << "|" << effective_std(cs) << "|"
                        << (builtin_inc ? builtin_inc->generic_string() : "") << "|" << hash << "|"
                        << idx << "|" << src_digest;
                const auto compile_key = fingerprint(key_buf.str());
                const auto stem = "obj_" + std::to_string(idx) + "_" + compile_key.substr(0, 12);
                const auto obj_path = cs_cache / (stem + ".o");
                const auto dep_path = cs_cache / (stem + ".d");
                const auto meta_path = cs_cache / (stem + ".meta");

                objects[idx] = obj_path;
                if (depfile_meta_matches(meta_path, obj_path, compile_key, base, sys_roots)) {
                    continue;
                }
                pending.push_back(
                    PendingTu{idx, src, src_digest, compile_key, obj_path, dep_path, meta_path});
            }

            const bool any_recompiled = !pending.empty();
            if (any_recompiled) {
                std::vector<std::string> base_argv{
                    fs::path(CRUX_CLANG_PATH).string(),
                    "-x",
                    lang_flag,
                    "-c",
                    std_flag,
                    "-target",
                    target.llvm_triple,
                    opt_flag,
                    "-ffunction-sections",
                    "-fdata-sections",
                    "-MD",
                };
                if (cs.lang == "c++") {
                    base_argv.emplace_back("-fno-exceptions");
                    base_argv.emplace_back("-fno-rtti");
                    if (std::string_view(target.os) == "windows") {
                        base_argv.emplace_back("-D_HAS_EXCEPTIONS=0");
                    }
                }
                if (debug_level != "none") {
                    base_argv.emplace_back("-g");
                }
                for (const auto& inc : inc_dirs) {
                    base_argv.emplace_back("-I");
                    base_argv.push_back(inc.string());
                }
                if (std::string_view(target.os) == "windows") {
                    if (builtin_inc) {
                        base_argv.emplace_back("-isystem");
                        base_argv.push_back(builtin_inc->string());
                    }
                    const std::string host_inc = CRUX_HOST_INCLUDE;
                    for (const auto& sys_inc : split_include_env(host_inc)) {
                        base_argv.emplace_back("-isystem");
                        base_argv.push_back(sys_inc.string());
                    }
                    if (host_inc.empty()) {
                        if (const auto env_inc = environment_value("INCLUDE");
                            env_inc && !env_inc->empty()) {
                            for (const auto& sys_inc : split_include_env(*env_inc)) {
                                base_argv.emplace_back("-isystem");
                                base_argv.push_back(sys_inc.string());
                            }
                        }
                    }
                }
                for (const auto& [k, v] : cs.defines) {
                    base_argv.push_back(
                        v.empty() ? ("-D" + k) : std::string("-D").append(k).append("=").append(v));
                }

                std::mutex err_mu;
                size_t err_tu_idx = SIZE_MAX;
                std::string err_code;
                std::string err_msg;
                auto record_error = [&](size_t tu_idx, std::string code, std::string msg) {
                    const std::lock_guard<std::mutex> lock(err_mu);
                    if (tu_idx < err_tu_idx) {
                        err_tu_idx = tu_idx;
                        err_code = std::move(code);
                        err_msg = std::move(msg);
                    }
                };

                auto compile_tu = [&](size_t p_idx) -> bool {
                    const auto& item = pending[p_idx];
                    try {
                        std::vector<std::string> argv = base_argv;
                        argv.emplace_back("-MF");
                        argv.push_back(item.dep_path.string());
                        argv.push_back(item.src.string());
                        argv.emplace_back("-o");
                        argv.push_back(item.obj_path.string());

                        const auto res =
                            capture_process(argv, 65536, false, c_source_compile_timeout_ms);
                        if (res.exit_code != 0) {
                            record_error(item.idx, "PKG0001",
                                         where + " compilation failed for " +
                                             item.src.filename().string() + ":\n" +
                                             sanitize_error_output(res.err + res.out));
                            return false;
                        }

                        // Read & strictly confine depfile before caching metadata.
                        const auto dep_read =
                            read_bounded(item.dep_path, max_c_source_depfile_bytes);
                        if (dep_read.status != BoundedRead::Ok) {
                            record_error(item.idx, "PKG0001",
                                         where + ": missing or oversized depfile after compile");
                            return false;
                        }
                        const auto deps = parse_c_source_depfile(dep_read.text, base, sys_roots);
                        std::ostringstream meta_out;
                        meta_out << "crux-cobj-1\n" << item.compile_key << "\n";
                        meta_out << item.src_digest << "\t" << item.src.string() << "\n";
                        for (const auto& d : deps) {
                            std::error_code dep_ec;
                            if (!fs::is_regular_file(d, dep_ec)) {
                                record_error(item.idx, "PKG0001",
                                             where + ": depfile entry missing");
                                return false;
                            }
                            meta_out << file_fingerprint(d) << "\t" << d.string() << "\n";
                        }
                        write_file(item.meta_path, meta_out.str());
                        return true;
                    } catch (const Error& e) {
                        record_error(item.idx, e.code, e.what());
                        return false;
                    } catch (const std::exception& e) {
                        record_error(item.idx, "PKG0001", e.what());
                        return false;
                    }
                };

                if (pending.size() >= 2) {
                    const auto exceptions =
                        run_pool(default_workers(pending.size()), pending.size(), compile_tu);
                    for (const auto& ex : exceptions) {
                        if (ex) {
                            std::rethrow_exception(ex);
                        }
                    }
                } else {
                    (void)compile_tu(0);
                }

                if (err_tu_idx != SIZE_MAX) {
                    fail_cs(err_code, err_msg);
                }
            }

            const fs::path archive_path = cs_cache / ("lib" + cs_name + ".a");
            std::error_code ec;
            if (any_recompiled || !fs::is_regular_file(archive_path, ec)) {
                require_no_links(cache_root, fs::path(cs_name) / ("lib" + cs_name + ".a"),
                                 "c-source archive");
                write_archive(objects, archive_path, where);
            }
            const auto archive_abs = fs::canonical(archive_path);
            out.input_digests.push_back(archive_abs.string() + "=" + file_fingerprint(archive_abs));
            out.archives.push_back(archive_abs);
        }
    }

    return out;
}

} // namespace crux::project
