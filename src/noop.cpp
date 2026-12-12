#include "noop.hpp"

#include "codegen/pool.hpp"
#include "config.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <mutex>
#include <sstream>
#include <string_view>
#include <system_error>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace fs = std::filesystem;

namespace crux {
void Counters::count_ir(const std::string& ir) {
    bool body = false;
    for (size_t at = 0; at < ir.size();) {
        auto end = ir.find('\n', at);
        if (end == std::string::npos) {
            end = ir.size();
        }
        const std::string_view line(ir.data() + at, end - at);
        if (line.starts_with("define ")) {
            ++functions_lowered;
            body = true;
        } else if (line == "}") {
            body = false;
        } else if (body && line.starts_with("  ") && !line.starts_with("  ;")) {
            ++ir_instructions;
        }
        at = end + 1;
    }
}

std::string Counters::explain_objects() const {
    return "[cache] object_bytes_reused=" + std::to_string(object_bytes_reused) +
           " object_digest_hits=" + std::to_string(object_digest_hits) +
           " object_bytes_streamed=" + std::to_string(object_bytes_streamed) + '\n';
}

std::string Timings::json(bool llvm_loaded) const {
    std::ostringstream out;
    const double total =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - origin)
            .count();
    double timed = 0;
    out << "{\"schema_version\":\"0.2\",\"cache_hit\":" << (hit ? "true" : "false")
        << ",\"llvm_loaded\":" << (llvm_loaded ? "true" : "false") << ",\"milliseconds\":{";
    size_t i = 0;
    std::string nested;
    for (const auto& [name, ms] : stages) {
        out << (i++ ? "," : "") << json_string(name) << ':' << ms;
        if (nested_stage(name)) {
            // Listed so readers sum the top-level stages without copying nested_stage().
            nested += (nested.empty() ? "" : ",") + json_string(name);
        } else {
            timed += ms;
        }
    }
    const auto& c = counters;
    out << "},\"nested_stages\":[" << nested << "],\"total_ms\":" << total
        << ",\"untimed_ms\":" << std::max(0.0, total - timed)
        << ",\"counters\":{\"functions_lowered\":" << c.functions_lowered
        << ",\"ir_instructions\":" << c.ir_instructions << ",\"cgus_built\":" << c.cgus_built
        << ",\"cgus_reused\":" << c.cgus_reused << ",\"processes_spawned\":" << c.processes_spawned
        << ",\"bytes_hashed\":" << c.bytes_hashed << ",\"borrow_work\":" << c.borrow_work
        << ",\"instances\":" << c.instances << ",\"modules_checked\":" << c.modules_checked
        << ",\"object_bytes_reused\":" << c.object_bytes_reused
        << ",\"object_digest_hits\":" << c.object_digest_hits
        << ",\"object_bytes_streamed\":" << c.object_bytes_streamed
        << ",\"link_input_bytes\":" << c.link_input_bytes
        << ",\"units_summarized\":" << c.units_summarized
        << ",\"units_tainted\":" << c.units_tainted << ",\"fns_tainted\":" << c.fns_tainted
        << ",\"bodies_unparsed\":" << c.bodies_unparsed
        << ",\"instances_placed\":" << c.instances_placed << ",\"fast_cgus\":" << c.fast_cgus
        << ",\"llvm_cgus\":" << c.llvm_cgus << ",\"std_snapshot_hit\":" << c.std_snapshot_hit;
    out << "},\"summary\":" << (summary_json.empty() ? "{}" : summary_json) << "}\n";
    return out.str();
}

bool Timings::nested_stage(const std::string& name) {
    return name.find('.') != std::string::npos || name == "llvm_ir" ||
           name == "object_generation" || name == "llvm_passes" || name == "llvm_mc_emit" ||
           name == "fast_x64" || name == "sink_check" || name == "summary_write";
}

std::string Timings::driver_origin(std::chrono::steady_clock::time_point start) {
    const auto now = std::chrono::steady_clock::now();
    const auto ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count();
    return std::to_string(ns) + ':' +
           std::to_string(std::chrono::duration<double, std::milli>(now - start).count());
}

void Timings::adopt_driver_origin() {
    const auto value = environment_value("CRUX_INTERNAL_TIMINGS_ORIGIN");
    if (!value) {
        return;
    }
    // The origin is for this cruxc only: drop it so linkers / tools it spawns never inherit it.
#ifdef _WIN32
    _putenv_s("CRUX_INTERNAL_TIMINGS_ORIGIN", ""); // an empty value removes it
#else
    ::unsetenv("CRUX_INTERNAL_TIMINGS_ORIGIN");
#endif
    // steady_clock is one system-wide monotonic clock on both hosts (QPC, CLOCK_MONOTONIC), so a
    // parent's reading is comparable here. Malformed or future values are ignored.
    const auto colon = value->find(':');
    if (colon == std::string::npos) {
        return;
    }
    // A hand-set bad value only loses the driver split.
    const std::string& text = *value;
    long long ns = 0;
    double driver_ms = 0;
    const char* const begin = text.c_str();
    const char* const end = begin + text.size();
    const auto parsed_ns = std::from_chars(begin, begin + colon, ns);
    const auto parsed_ms = std::from_chars(begin + colon + 1, end, driver_ms);
    if (parsed_ns.ec != std::errc() || parsed_ns.ptr != begin + colon ||
        parsed_ms.ec != std::errc() || parsed_ms.ptr != end) {
        return;
    }
    const std::chrono::steady_clock::time_point start{
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::nanoseconds(ns))};
    if (start > origin || driver_ms < 0) {
        return;
    }
    origin = start;
    stages["driver"] += driver_ms;
}

bool llvm_library_mapped() {
    const fs::path library = CRUX_LLVM_LIBRARY;
    if (library.empty()) {
        return false;
    }
#ifdef _WIN32
    HMODULE module = nullptr;
    return ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, library.c_str(),
                                &module) != 0;
#else
    void* handle = ::dlopen(library.c_str(), RTLD_NOLOAD | RTLD_LAZY);
    if (handle) {
        ::dlclose(handle);
    }
    return handle != nullptr;
#endif
}

NoopToolchain noop_toolchain(const fs::path& compiler, std::string_view build_id) {
    NoopToolchain result;
    result.build_id = build_id;
    const auto missing = environment_value("CRUX_INTERNAL_MISSING_TOOL");
    // Code generation runs in process (fast-builds P1b 11a): the configured LLVM library is the
    // code generator. Its path, size and mtime identify it without loading it (a cache hit never
    // maps LLVM, D19), so the key names the configured version, not LLVMGetVersion; a loaded
    // library of another major version fails on first use.
    const fs::path llvm_library = CRUX_LLVM_LIBRARY;
    std::error_code unreadable;
    const auto llvm_size = fs::file_size(llvm_library, unreadable);
    const auto llvm_time =
        unreadable ? fs::file_time_type{} : fs::last_write_time(llvm_library, unreadable);
    result.llvm_missing = static_cast<bool>(unreadable) || missing == "llvm";
    result.llvm = std::string(CRUX_LLVM_VERSION) + "\n" + llvm_library.string() + "\n" +
                  std::to_string(llvm_size) + "\n" +
                  std::to_string(llvm_time.time_since_epoch().count());
    std::string environment;
    for (const auto* name :
         {"CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH", "COMPILER_PATH",
          "GCC_EXEC_PREFIX", "LIBRARY_PATH", "LIB", "LIBPATH", "INCLUDE", "CL", "_CL_",
          // lld-link reads extra options from these, like cl.exe from CL / _CL_.
          "LINK", "_LINK_"}) {
        auto value = environment_value(name);
        environment += std::string(name) + '=' + (value ? fingerprint(*value) : "unset") + '\n';
    }
    result.environment = fingerprint(environment);
    const fs::path linker_path = CRUX_LINKER_PATH;
    result.linker_missing = !fs::is_regular_file(linker_path) || missing == "linker";
    if (!result.linker_missing) {
        result.linker = linker_path.string() + '\n' +
                        std::to_string(fs::last_write_time(linker_path).time_since_epoch().count());
    }
    // Keep the resolved executable metadata as well as its verified build ID.
    // The resolved file: a symlinked cruxc retargeted to another build must not keep the old
    // identity just because the link path stayed.
    std::error_code compiler_error;
    auto path = fs::canonical(compiler, compiler_error);
    if (compiler_error) {
        compiler_error.clear();
        path = fs::absolute(compiler, compiler_error).lexically_normal();
    }
    const auto size = compiler_error ? 0 : fs::file_size(path, compiler_error);
    const auto time =
        compiler_error ? fs::file_time_type{} : fs::last_write_time(path, compiler_error);
    if (!compiler_error) {
        result.compiler = path.string() + '\n' + std::to_string(size) + '\n' +
                          std::to_string(time.time_since_epoch().count());
    }
    return result;
}

std::string NoopToolchain::identity() const {
    return "crux-noop-toolchain-2\nbuild_id=" + build_id + "\nllvm=" + llvm +
           "\ncompiler=" + compiler + "\nenvironment=" + environment + "\nlinker=" + linker;
}

std::string o1_pipeline_override() {
    return environment_value("CRUX_INTERNAL_O1_PIPELINE").value_or("");
}

bool o1_pipeline_valid(std::string_view recipe) {
    return recipe.size() <= 1024 &&
           std::all_of(recipe.begin(), recipe.end(), [](char c) { return c > ' ' && c < 0x7f; });
}

std::string opt_option(int level) {
    std::string option = "-O" + std::to_string(level);
    if (level == 1) {
        if (auto recipe = o1_pipeline_override(); !recipe.empty()) {
            // A refused recipe never builds (emit_object: malformed), so its fixed spelling
            // keys nothing a valid recipe could reuse, and no newline reaches a fingerprint.
            option += o1_pipeline_valid(recipe) ? "[" + recipe + "]" : std::string("[!malformed]");
        }
    }
    return option;
}

fs::path cache_slot(const std::string& source_path, const fs::path& destination,
                    const std::string& option, bool trace, const std::string& sanitize,
                    const std::string& lto) {
    // H1.5 (D509): a sanitizer set gets its own slot; off keeps the slot name it always had.
    // R10.3: `--lto=thin` gets its own slot and ThinLTO cache dir.
    return fs::path("cache") /
           fingerprint("crux-cache-5\n" + source_path + '\n' + destination.string() + '\n' +
                       option + "\ntrace=" + (trace ? "1" : "0") +
                       (sanitize.empty() ? std::string() : "\nsanitize=" + sanitize) +
                       (lto.empty() ? std::string() : "\nlto=" + lto));
}

// The default cache root is relative to the working directory, possibly an untrusted checkout
// that ships `.crux` (or anything below it) as a link: staging is emptied with remove_all and
// artifacts are renamed into the slot, so a link anywhere on the way would delete or write
// outside the tree, and a linked slot would be read as a cache. Refuse before anything is
// created, read or removed there. A relative root is checked from its first component; an
// absolute (user-chosen) root from its own last component. The slot's ir/ directory
// (--emit-llvm, D35) and the object store `objects/` (D40) are written through the same way.
void check_cache_links(const fs::path& cache_root, const fs::path& slot) {
    for (const auto& leaf :
         {slot / "staging", slot / "ir", slot / "thinlto-cache", slot / "dev-deps-sidecar",
          fs::path("objects"), fs::path("bundles"), fs::path("dev-deps"),
          fs::path("embedded-runtime"), fs::path("stat-index.v1")}) {
        auto root = cache_root.lexically_normal();
        if (!root.has_filename() && root.has_relative_path()) {
            root = root.parent_path(); // "dir/" -> "dir"
        }
        if (root.is_relative()) {
            require_no_links({}, root / leaf, "cache directory");
        } else if (root.has_relative_path()) {
            require_no_links(root.parent_path(), root.filename() / leaf, "cache directory");
        } else {
            require_no_links(root, leaf, "cache directory");
        }
    }
}

// Everything outside the sources that shapes the build: toolchain (compiler, LLVM, environment,
// linker), target, options, the source plan as resolved, roots.
std::vector<std::string> noop_context_fields(const NoopRequest& request, StatIndex* stat_index) {
    const auto& output = request.requested_output;
    // crux-input-3 (H1.3a): + debug level + remap pairs, so a build of one level never takes
    // the executable another level recorded. crux-input-4 (H5.3a slice 2): + `conditions=`
    // (CGU keys stopped carrying the profile / feature key; the plan identity carries it).
    // crux-input-5 (VG G3a): + link_archives + link_cpp.
    std::vector<std::string> fields{"crux-input-5",
                                    "conditions=" + request.conditions,
                                    "debug=" + request.debug,
                                    request.remap,
                                    request.toolchain.identity(),
                                    request.target->llvm_triple,
                                    target_description_json(*request.target),
                                    request.option,
                                    request.trace ? "trace" : "",
                                    "borrow-work-scale=" +
                                        std::to_string(request.borrow_work_scale),
                                    request.source_path,
                                    fs::absolute(request.module_root).lexically_normal().string(),
                                    output.string(),
                                    output.empty() ? fs::current_path().string() : std::string(),
                                    fs::absolute(request.cache_root).lexically_normal().string()};
    for (const auto* name :
         {"CRUX_INTERNAL_SOURCE_LIMIT", "CRUX_INTERNAL_METADATA_LIMIT", "CRUX_INTERNAL_EMBED_LIMIT",
          "CRUX_INTERNAL_LINK_RSP_THRESHOLD", "CRUX_INTERNAL_MANIFEST_ENTRY_LIMIT",
          // The frontend stack (stack.hpp): a smaller one may fail a build that passed.
          "CRUX_INTERNAL_STACK_SIZE", "CRUX_INTERNAL_STACK_THREAD"}) {
        fields.push_back(environment_value(name).value_or("\x01unset"));
    }
    if (!request.sanitize.empty()) {
        // H1.5 (D509): appended only when set, so sanitize-off manifests stay valid.
        fields.push_back("sanitize=" + request.sanitize);
    }
    if (!request.unsafe_checks.empty()) {
        // H2.4a (D581): appended only when not the default, so existing manifests stay valid.
        fields.push_back("unsafe-checks=" + request.unsafe_checks);
    }
    // D-C37: the test-only vendored metadata / root overrides change the link; appended only
    // when set, so manifests written without them stay valid.
    for (const char* name : {"CRUX_INTERNAL_VENDOR_LINKS", "CRUX_INTERNAL_VENDOR_ROOT"}) {
        if (const auto value = environment_value(name); value && !value->empty()) {
            fields.push_back(std::string(name) + "=" + *value);
        }
    }
    for (const auto& archive : request.link_archives) {
        std::error_code ec;
        const auto abs = fs::weakly_canonical(fs::path(archive), ec);
        std::string digest = "missing";
        if (!ec && fs::is_regular_file(abs, ec)) {
            if (stat_index) {
                digest = stat_index->raw_fingerprint_of(abs).value_or("missing");
            } else {
                digest = file_fingerprint(abs);
            }
        }
        fields.push_back(std::string("archive=").append(archive).append(":").append(digest));
    }
    if (request.link_cpp) {
        fields.push_back("cpp=1");
    }
    if (!request.lto.empty()) {
        fields.push_back("lto=" + request.lto);
    }
    if (!request.backend.empty()) {
        fields.push_back("backend=" + request.backend);
    }
    if (request.dev_shared_deps) {
        fields.push_back("dev-shared-deps=1");
    }
    if (const auto* plan = request.source_plan) {
        fields.push_back(plan->identity);
        fields.push_back(plan->entry_package);
        for (const auto& [id, package] : plan->packages) {
            fields.push_back(id);
            fields.push_back(package.root.string());
            fields.push_back(package.source_root.string());
            fields.push_back(package.entry.string());
            fields.push_back(package.label);
            for (const auto& [alias, target_id] : package.dependencies) {
                std::string dependency = alias;
                dependency += '=';
                dependency += target_id;
                fields.push_back(std::move(dependency));
            }
            fields.push_back("\x01end");
        }
    } else {
        fields.push_back("\x01no plan");
    }
    return fields;
}

fs::path noop_manifest_file(const NoopRequest& request) {
    return fs::absolute(request.cache_root /
                        cache_slot(request.source_path, request.requested_output, request.option,
                                   request.trace, request.sanitize, request.lto) /
                        "input-manifest");
}

bool debug_pdb_missing(const TargetDescription& target, const std::string& debug,
                       const fs::path& output) {
    if (debug == "none" || std::string_view(target.os) != "windows") {
        return false;
    }
    auto pdb = output;
    pdb.replace_extension(".pdb");
    std::error_code ignored;
    return !fs::is_regular_file(pdb, ignored);
}

std::string library_key(const std::string& kind, const std::string& header) {
    return "library=" + kind + (header.empty() ? "" : " header=" + header);
}

bool library_products_missing(const TargetDescription& target, const std::string& library,
                              const std::string& header, const std::string& debug,
                              const fs::path& output) {
    if (!header.empty()) {
        std::error_code ignored;
        if (!fs::is_regular_file(header, ignored)) {
            return true;
        }
    }
    if (library == "static") {
        return false;
    }
    if ((library == "shared" || library == "reloadable") &&
        std::string_view(target.os) == "windows") {
        auto implib = output;
        implib.replace_extension(".lib");
        std::error_code ignored;
        if (!fs::is_regular_file(implib, ignored)) {
            return true;
        }
    }
    if (library == "reloadable") {
        std::error_code ignored;
        return !fs::is_regular_file(fs::path(output.string() + ".reload"), ignored);
    }
    return debug_pdb_missing(target, debug, output);
}

bool sanitize_key_has_address(std::string_view sanitize) {
    // The key starts with the raw set (`address,fuzzer`), then ` `-separated parts (`target=`,
    // `test`, `libs=a,b`, ...) whose names are user text: only the set's own members count.
    // With no set the first part is one of those (`libs=x,address`), never a set: a set
    // spelling is lowercase letters and commas only.
    auto set = sanitize.substr(0, sanitize.find(' '));
    if (set.find_first_not_of("abcdefghijklmnopqrstuvwxyz,") != std::string_view::npos) {
        return false;
    }
    while (!set.empty()) {
        const auto comma = set.find(',');
        if (set.substr(0, comma) == "address") {
            return true;
        }
        set = comma == std::string_view::npos ? std::string_view() : set.substr(comma + 1);
    }
    return false;
}

bool sanitizer_runtime_missing(const TargetDescription& target, const std::string& sanitize,
                               const fs::path& output) {
    if (!sanitize_key_has_address(sanitize) || std::string_view(target.os) != "windows") {
        return false;
    }
    const fs::path configured(CRUX_ASAN_DLL);
    std::error_code error;
    const auto copy = output.parent_path() / configured.filename();
    const auto size = fs::file_size(copy, error);
    if (error || !fs::is_regular_file(copy, error)) {
        return true;
    }
    const auto expected = fs::file_size(configured, error);
    return error || size != expected;
}

const std::vector<std::string_view>& sanitizer_names() {
    static const std::vector<std::string_view> names = {"address", "fuzzer", "address,fuzzer",
                                                        "thread"};
    return names;
}

std::string sanitizer_choices(bool with_none, bool quote) {
    std::vector<std::string_view> names;
    if (with_none) {
        names.push_back("none");
    }
    names.insert(names.end(), sanitizer_names().begin(), sanitizer_names().end());
    std::string text;
    for (size_t i = 0; i < names.size(); ++i) {
        text += i == 0 ? "" : i + 1 == names.size() ? " or " : ", ";
        text += quote ? "\"" + std::string(names[i]) + "\"" : std::string(names[i]);
    }
    return text;
}

std::optional<std::string> sanitizer_set(std::string_view spelling) {
    if (spelling == "fuzzer,address") {
        return std::string("address,fuzzer");
    }
    for (const auto name : sanitizer_names()) {
        if (spelling == name) {
            return std::string(spelling);
        }
    }
    return std::nullopt;
}

std::vector<std::string> buildable_sanitizers(const TargetDescription& target) {
    static const char* const address[] = {CRUX_LINK_ASAN_ARGUMENTS nullptr};
    static const char* const fuzzer[] = {CRUX_LINK_FUZZER_ARGUMENTS nullptr};
    static const char* const both[] = {CRUX_LINK_ASAN_FUZZER_ARGUMENTS nullptr};
    static const char* const thread[] = {CRUX_LINK_TSAN_ARGUMENTS nullptr};
    const std::string_view os = target.os;
    // The link lines are the host's: a target this host cannot build natively has none.
    // Windows ASan sets also need the runtime DLL (D510); Linux links static runtimes (D512).
    std::vector<std::string> sets;
    if (!native_target_available(target) || (os != "windows" && os != "linux")) {
        return sets;
    }
    const bool dll = os != "windows" || !std::string_view(CRUX_ASAN_DLL).empty();
    if (address[0] != nullptr && dll) {
        sets.emplace_back("address");
    }
    if (fuzzer[0] != nullptr) {
        sets.emplace_back("fuzzer");
    }
    if (both[0] != nullptr && dll) {
        sets.emplace_back("address,fuzzer");
    }
    // R8.2 (D-R8.11): TSan only on Linux (static runtime archive, like ASan's D512).
    if (thread[0] != nullptr && os == "linux") {
        sets.emplace_back("thread");
    }
    return sets;
}

std::string sanitizers_json(const TargetDescription& target) {
    std::string json = "[";
    for (const auto& set : buildable_sanitizers(target)) {
        json += (json.size() > 1 ? "," : "") + json_string(set);
    }
    return json + "]";
}

std::string backend_from_environment() {
    auto value = clynx_env("BACKEND");
    return value && !value->empty() ? *value : std::string("auto");
}

bool dev_shared_deps_from_environment() {
    const auto value = clynx_env("DEV_SHARED_DEPS").value_or("");
    if (value.empty() || value == "0") {
        return false;
    }
    std::string lower;
    lower.reserve(value.size());
    for (const char c : value) {
        const auto u = static_cast<unsigned char>(c);
        lower.push_back((u >= 'A' && u <= 'Z') ? static_cast<char>(u + ('a' - 'A'))
                                               : static_cast<char>(u));
    }
    return lower == "1" || lower == "on" || lower == "true";
}

bool shared_link_configured() {
    static const char* const captured[] = {CRUX_LINK_SHARED_ARGUMENTS nullptr};
    return captured[0] != nullptr;
}

bool resolve_dev_shared_deps(std::optional<bool> cli_flag, int opt_level,
                             std::string_view library_kind, std::string_view sanitize,
                             bool no_incremental, bool verify_incremental,
                             const TargetDescription& target) {
    if (!shared_link_configured() || opt_level != 0 || !library_kind.empty() || !sanitize.empty() ||
        no_incremental || incremental_disabled_by_environment() || verify_incremental) {
        return false;
    }
    if (environment_value("CRUX_INTERNAL_VERIFY_INCREMENTAL") == std::optional<std::string>("1") ||
        environment_value("CRUX_INTERNAL_DISABLE_DEV_SHARED_DEPS") ==
            std::optional<std::string>("1")) {
        return false;
    }
    const std::string_view os(target.os);
    if (os != "windows" && os != "linux") {
        return false;
    }
    return cli_flag.value_or(dev_shared_deps_from_environment());
}

namespace {
constexpr std::string_view sidecar_header = "crux-dev-deps-sidecar-1\n";
constexpr std::size_t sidecar_max_bytes = 512;
constexpr std::uint64_t sidecar_max_runtime_bytes = std::uint64_t{256} << 20U;

Digest sidecar_mac(const Digest& secret, std::string_view body) {
    Hasher h(secret);
    h.update("crux-dev-deps-sidecar-mac-1\n");
    h.update(body);
    return h.digest();
}

std::optional<Digest> parse_sidecar_hex64(std::string_view text) {
    if (text.size() != hash_size * 2U) {
        return std::nullopt;
    }
    Digest out{};
    for (std::size_t i = 0; i < hash_size; ++i) {
        auto nib = [](char c) -> int {
            if (c >= '0' && c <= '9') {
                return c - '0';
            }
            if (c >= 'a' && c <= 'f') {
                return 10 + (c - 'a');
            }
            return -1;
        };
        const int hi = nib(text[2U * i]);
        const int lo = nib(text[2U * i + 1U]);
        if (hi < 0 || lo < 0) {
            return std::nullopt;
        }
        out[i] = static_cast<unsigned char>((hi << 4) | lo);
    }
    return out;
}

bool valid_sidecar_filename(std::string_view name) {
    if (name.empty() || name.size() > 128 || name == "." || name == "..") {
        return false;
    }
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (u <= 0x20U || u >= 0x7FU || c == '/' || c == '\\' || c == ':') {
            return false;
        }
    }
    return true;
}
} // namespace

std::string format_dev_deps_sidecar(const Digest& secret, std::string_view filename,
                                    const FileDigest& digest) {
    const std::string body = "file " + std::string(filename) + "\nsize " +
                             std::to_string(digest.size) + "\nproduct " + to_hex(digest.digest) +
                             '\n';
    return std::string(sidecar_header) + "mac " + to_hex(sidecar_mac(secret, body)) + '\n' + body;
}

std::string format_dev_deps_sidecar_none(const Digest& secret) {
    constexpr std::string_view body = "none\n";
    return std::string(sidecar_header) + "mac " + to_hex(sidecar_mac(secret, body)) + '\n' +
           std::string(body);
}

std::optional<DevDepsSidecar> parse_dev_deps_sidecar(const Digest& secret, std::string_view bytes) {
    if (bytes.size() > sidecar_max_bytes || !bytes.starts_with(sidecar_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(sidecar_header.size());
    constexpr std::string_view mac_tag = "mac ";
    constexpr std::size_t hex_len = hash_size * 2U;
    if (bytes.size() < mac_tag.size() + hex_len + 1U || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_len] != '\n') {
        return std::nullopt;
    }
    const auto recorded_mac = parse_sidecar_hex64(bytes.substr(mac_tag.size(), hex_len));
    if (!recorded_mac) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_len + 1U);
    if (!digest_equal(*recorded_mac, sidecar_mac(secret, bytes))) {
        return std::nullopt;
    }
    if (bytes == "none\n") {
        return DevDepsSidecar{false, {}, {}};
    }
    auto next_line = [&]() -> std::optional<std::string_view> {
        const auto nl = bytes.find('\n');
        if (nl == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view line = bytes.substr(0, nl);
        bytes.remove_prefix(nl + 1U);
        return line;
    };
    const auto l1 = next_line();
    const auto l2 = next_line();
    const auto l3 = next_line();
    if (!l1 || !l2 || !l3 || !bytes.empty()) {
        return std::nullopt;
    }
    if (!l1->starts_with("file ") || !l2->starts_with("size ") || !l3->starts_with("product ")) {
        return std::nullopt;
    }
    const std::string_view fname = l1->substr(5);
    const std::string_view sz_text = l2->substr(5);
    const std::string_view prod_text = l3->substr(8);
    if (!valid_sidecar_filename(fname) || sz_text.empty() || sz_text.size() > 20 ||
        (sz_text.size() > 1 && sz_text[0] == '0')) {
        return std::nullopt;
    }
    std::uint64_t size = 0;
    const auto [ptr, ec] = std::from_chars(sz_text.data(), sz_text.data() + sz_text.size(), size);
    if (ec != std::errc{} || ptr != sz_text.data() + sz_text.size() || size == 0 ||
        size > sidecar_max_runtime_bytes) {
        return std::nullopt;
    }
    const auto prod = parse_sidecar_hex64(prod_text);
    if (!prod) {
        return std::nullopt;
    }
    return DevDepsSidecar{true, std::string(fname), FileDigest{*prod, size}};
}

std::string resolve_backend_key(std::string_view backend, const std::string& option,
                                std::string_view debug, bool sanitized, std::string_view library,
                                const TargetDescription& target, bool emit_llvm) {
    if (backend == "llvm" || option != "-O0" || (debug != "none" && debug != "lines") ||
        sanitized || emit_llvm) {
        return "llvm";
    }
    if (std::string_view(target.arch) != "x86_64") {
        return "llvm";
    }
    const std::string_view os(target.os);
    if (os != "windows" && os != "linux") {
        return "llvm";
    }
    if (library == "shared" || library == "reloadable") {
        return "llvm";
    }
    return "fast";
}

bool incremental_disabled_by_environment() {
    const auto value = clynx_env("NO_INCREMENTAL").value_or("");
    return !value.empty() && value != "0";
}

bool noop_allowed(const NoopRequest& request) {
    // Fault-injected builds never use the store (D41), nor this; neither does a build that
    // will fail for a missing LLVM / linker (reported by the slow path), nor one whose compiler
    // cannot be identified. HX1.4 (L926): the instance recheck (D115) runs in partition(), which
    // a whole-build hit skips, so a recheck build never takes this path ("1" / "fault" turn
    // the recheck on, as in codegen/instances.cpp recheck_mode; any other value is off).
    const auto recheck = environment_value("CRUX_INTERNAL_RECHECK_INSTANCES").value_or("");
    return !environment_value("CRUX_INTERNAL_IR_FAULT") && recheck != "1" && recheck != "fault" &&
           !environment_value("CRUX_INTERNAL_IR_FAULT_CGU") &&
           !environment_value("CRUX_INTERNAL_CACHE_FAULT") &&
           !incremental_disabled_by_environment() && !request.toolchain.llvm_missing &&
           !request.toolchain.linker_missing && !request.toolchain.compiler.empty();
}

namespace {
uint64_t input_file_size_limit(std::string_view path) {
    if (path.ends_with(".cx") || path.ends_with(".THIRD_PARTY_NOTICES.txt")) {
        return source_size_limit();
    }
    if (path.ends_with(".a") || path.ends_with(".lib")) {
        return object_size_limit;
    }
    if (path.ends_with(".dll") || path.ends_with(".so")) {
        return std::max<uint64_t>(object_size_limit, uint64_t{256} << 20U);
    }
    return std::min<uint64_t>(object_size_limit,
                              std::max<uint64_t>(source_size_limit(), embed_size_limit()));
}

std::optional<NoopHit> check(const NoopRequest& request, Timings& timings,
                             std::optional<Digest>& secret_value,
                             std::optional<BoundedRead>& entry_read, std::string* explain) {
    auto note = [&](std::string_view message) {
        if (explain) {
            *explain += "[cache] ";
            *explain += message;
            *explain += '\n';
        }
    };
    secret_value = cache_secret();
    const auto& secret = *secret_value;
    const auto request_slot =
        cache_slot(request.source_path, request.requested_output, request.option, request.trace,
                   request.sanitize, request.lto);
    check_cache_links(request.cache_root, request_slot);
    const auto manifest_path = noop_manifest_file(request);
    const auto recorded = read_input_manifest(secret, manifest_path, input_manifest_size_bound());
    if (!recorded) {
        std::error_code ec;
        note(fs::exists(manifest_path, ec) ? "input manifest unreadable or invalid"
                                           : "no input manifest");
        return std::nullopt;
    }
    StatIndex stat_index(secret, fs::absolute(request.cache_root / "stat-index.v1"),
                         stat_index_bypassed());
    struct SaveStatIndex {
        const StatIndex& index;
        ~SaveStatIndex() {
            index.save();
        }
    } save_stat_index{stat_index};
    if (!digest_equal(recorded->context,
                      input_context(secret, noop_context_fields(request, &stat_index)))) {
        note("request context changed");
        return std::nullopt;
    }
    const fs::path recorded_output(recorded->output);
    if (request.requested_output.empty()) {
        // The default output (named after the entry module, whose bytes are checked below):
        // refuse a planted link as the slow path does.
        require_no_links({}, fs::path(".crux") / "build", "build output directory");
    } else if (recorded_output != request.requested_output) {
        note("requested output changed: " + recorded_output.string() + " -> " +
             request.requested_output.string());
        return std::nullopt;
    }
    // Inputs: every source read (keyed digest, size), then every probe replayed.
    entry_read = read_bounded(request.source_path, source_size_limit());
    const auto& first = recorded->files.front();
    if (entry_read->status != BoundedRead::Ok || first.path != request.source_path ||
        first.size != entry_read->text.size() ||
        !digest_equal(first.digest, product_digest(secret, entry_read->text))) {
        note("source/vendor file changed or exceeded limit: " + request.source_path);
        return std::nullopt;
    }
    // The other sources and the probes are independent reads: checked on the worker pool (-j),
    // stopping at the first difference (100k: ~1400 probes, ~200 files).
    const size_t other_files = recorded->files.size() - 1;
    const size_t items = other_files + recorded->probes.size();
    std::atomic<bool> unchanged{true};
    std::mutex explain_mu;
    size_t first_mismatch = items;
    std::string mismatch_reason;
    const auto escaped = run_pool(
        request.jobs ? std::min(request.jobs, items) : default_workers(items), items,
        [&](size_t item) {
            bool equal = false;
            if (item < other_files) {
                const auto& file = recorded->files[item + 1];
                const auto now =
                    stat_index.product_digest_of(file.path, input_file_size_limit(file.path));
                equal = now && now->size == file.size && digest_equal(now->digest, file.digest);
                if (!equal && explain) {
                    const std::lock_guard<std::mutex> lock(explain_mu);
                    if (item < first_mismatch) {
                        first_mismatch = item;
                        mismatch_reason =
                            "source/vendor file changed or exceeded limit: " + file.path;
                    }
                }
            } else {
                const auto& probe = recorded->probes[item - other_files];
                equal = evaluate_probe(probe) == probe.result;
                if (!equal && explain) {
                    const std::lock_guard<std::mutex> lock(explain_mu);
                    if (item < first_mismatch) {
                        first_mismatch = item;
                        mismatch_reason = "probe changed: " + probe.path;
                    }
                }
            }
            if (!equal) {
                unchanged = false;
            }
            return equal;
        });
    if (!unchanged || std::any_of(escaped.begin(), escaped.end(),
                                  [](const auto& error) { return error != nullptr; })) {
        if (explain) {
            note(mismatch_reason.empty() ? "input check failed" : mismatch_reason);
        }
        return std::nullopt;
    }
    // The destinations this build would refuse (the slow path reports them). A recorded source
    // is unchanged (checked above), so it can be the timings file only when their sizes match:
    // same_path (several file-system calls) runs for those alone, not per recorded file.
    if (!request.timings_path.empty()) {
        const auto& timings_path = request.timings_path;
        if (!request.source_plan_path.empty() &&
            same_path(timings_path, request.source_plan_path)) {
            note("timings path conflicts with build input or output: " + timings_path.string());
            return std::nullopt;
        }
        if (request.source_plan) {
            for (const auto& [id, package] : request.source_plan->packages) {
                (void)id;
                if (!package.entry.empty() && same_path(timings_path, package.entry)) {
                    note("timings path conflicts with build input or output: " +
                         timings_path.string());
                    return std::nullopt;
                }
            }
        }
        std::error_code absent;
        const auto timings_size = fs::file_size(timings_path, absent);
        if (!absent) {
            for (const auto& file : recorded->files) {
                if (file.size == timings_size && same_path(timings_path, file.path)) {
                    note("timings path conflicts with build input or output: " +
                         timings_path.string());
                    return std::nullopt;
                }
            }
        } else if (fs::exists(timings_path)) {
            // Not a regular file (a directory, a broken link): let the slow path decide.
            note("timings path is not a regular file: " + timings_path.string());
            return std::nullopt;
        }
        if (same_path(recorded_output, timings_path)) {
            note("timings path conflicts with build input or output: " + timings_path.string());
            return std::nullopt;
        }
    }
    // Products, under the output lock: the executable and the CGU manifest it was linked under
    // are the ones this manifest vouches for.
    FileLock output_lock(recorded_output.parent_path() /
                         ("." + recorded_output.filename().string() + ".crux-lock"));
    const auto executable = stat_index.product_digest_of(recorded_output, UINT64_MAX);
    if (!executable || !digest_equal(executable->digest, recorded->executable)) {
        note("output binary modified/missing: " + recorded_output.string());
        return std::nullopt;
    }
    if (library_products_missing(*request.target, request.library, request.header, request.debug,
                                 recorded_output) ||
        sanitizer_runtime_missing(*request.target, request.sanitize, recorded_output)) {
        note("output side product missing for: " + recorded_output.string());
        return std::nullopt;
    }
    const auto slot_now = cache_slot(request.source_path, recorded_output, request.option,
                                     request.trace, request.sanitize, request.lto);
    check_cache_links(request.cache_root, slot_now);
    const auto cgu_manifest =
        read_bounded(fs::absolute(request.cache_root / slot_now / "manifest"),
                     manifest_size_bound(manifest_read_entries(recorded->cgu_count)));
    if (cgu_manifest.status != BoundedRead::Ok ||
        !digest_equal(product_digest(secret, cgu_manifest.text), recorded->cgu_manifest)) {
        note("cgu manifest mismatch");
        return std::nullopt;
    }
    // A hit is never an --emit-llvm build (D59): IR an earlier one left describes another build.
    std::error_code stale_ir;
    fs::remove_all(fs::absolute(request.cache_root / slot_now / "ir"), stale_ir);
    // Deterministic work counter: a hit hashed every recorded source once (a miss stops at a
    // thread-order-dependent point and counts none of it).
    for (const auto& file : recorded->files) {
        timings.counters.bytes_hashed += file.size;
    }
    timings.counters.cgus_reused += recorded->cgu_count;
    timings.hit = true;
    note("noop manifest hit (" + std::to_string(recorded->files.size()) + " inputs verified)");
    if (explain) {
        *explain += timings.counters.explain_objects();
    }
    return NoopHit{recorded_output, recorded->cgu_count};
}
} // namespace

std::optional<NoopHit> check_noop(const NoopRequest& request, Timings& timings,
                                  std::optional<Digest>& secret,
                                  std::optional<BoundedRead>& entry_read, std::string* explain) {
    return timings.measure("input_manifest", [&]() -> std::optional<NoopHit> {
        try {
            return check(request, timings, secret, entry_read, explain);
        } catch (const std::exception& error) {
            // Anything unexpected is a miss: the slow path reports real errors.
            if (explain) {
                *explain += "[cache] noop check failed: ";
                *explain += error.what();
                *explain += '\n';
            }
            return std::nullopt;
        }
    });
}

std::pair<std::string, std::string> noop_hit_report(const NoopRequest& request, bool json,
                                                    const std::string& target,
                                                    const fs::path& output) {
    // D42: nothing ran, nothing is rewritten (metadata.json untouched, LLVM never loaded);
    // every check passed when the manifest was written and its inputs are equal.
    std::map<std::string, std::string> checks;
    for (const auto* name : {"syntax", "types", "ownership", "code_generation", "link"}) {
        checks[name] = "passed";
    }
    const Source source{request.source_path, "", {}};
    std::ostringstream out, err;
    source.report(json, checks, "build", target, out, err);
    if (!json) {
        out << "Built " << output.string() << " (cache hit)\n";
    }
    return {out.str(), err.str()};
}
} // namespace crux
