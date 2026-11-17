#include "coval.hpp"

#include <cstdio>
#include <fstream>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {
void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

std::string make_path(const fs::path& path) {
    std::string result;
    for (char c : path.string()) {
        if (c == ' ' || c == '\t' || c == '#' ||
            (c == '\\' && fs::path::preferred_separator == '/')) {
            result += '\\';
        }
        if (c == '$') {
            result += '$';
        }
        result += c;
    }
    return result;
}
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "expected an isolated test directory");
        const auto directory = fs::absolute(argv[1]);
        fs::create_directories(directory);
        const auto input = directory / "binary input.dat";
        for (size_t length :
             {size_t{0}, size_t{1}, size_t{8191}, size_t{8192}, size_t{8193}, size_t{32785}}) {
            std::string bytes(length, '\0');
            for (size_t i = 0; i < length; ++i) {
                bytes[i] = static_cast<char>(i % 256);
            }
            coval::write_file(input, bytes);
            require(coval::read_file(input) == bytes,
                    "buffered reads must preserve all bytes across block boundaries");
            require(coval::file_fingerprint(input) == coval::fingerprint(bytes),
                    "streamed fingerprints must equal fingerprints of the bytes");
        }
        // Artifacts are fingerprinted by streaming: an executable over read_file's default limit
        // (which the cache used to read whole) must still fingerprint. Sparse, so it is cheap.
        {
            const auto large = directory / "large artifact.bin";
            coval::write_file(large, "");
            fs::resize_file(large, (uintmax_t{257} << 20));
            bool read_refused = false;
            try {
                (void)coval::read_file(large);
            } catch (const std::runtime_error&) {
                read_refused = true;
            }
            require(read_refused, "read_file must refuse files over its default limit");
            require(coval::file_fingerprint(large).size() == 32,
                    "large artifacts must fingerprint without a read limit");
            fs::remove(large);
        }
        bool missing_refused = false;
        try {
            (void)coval::file_fingerprint(directory / "missing");
        } catch (const std::runtime_error&) {
            missing_refused = true;
        }
        require(missing_refused, "fingerprinting a missing artifact must throw");
        // Bounded reads: exact limit accepted, limit + 1 refused, only regular files are read.
        coval::write_file(input, std::string(1000, 'a'));
        auto bounded = coval::read_bounded(input, 1000);
        require(bounded.status == coval::BoundedRead::Ok && bounded.text.size() == 1000,
                "a file of exactly the limit must be read");
        require(coval::read_bounded(input, 999).status == coval::BoundedRead::TooLarge,
                "a file over the limit must be refused before reading");
        require(coval::read_bounded(input, 0).status == coval::BoundedRead::TooLarge,
                "a zero limit admits only empty files");
#ifdef __linux__
        // /proc files report st_size 0 whatever they hold: the cap must come from the bytes
        // read (limit + 1), not from the stat size.
        require(coval::read_bounded("/proc/self/maps", 10).status == coval::BoundedRead::TooLarge,
                "a file whose stat size understates its content must still be capped");
#endif
        require(coval::read_bounded(directory, 1 << 20).status == coval::BoundedRead::NotRegular,
                "directories must be refused");
        require(coval::read_bounded(directory / "missing", 1 << 20).status ==
                    coval::BoundedRead::Unreadable,
                "missing files must be reported as unreadable");
        // Cleanup removal reports failure instead of hiding it.
        {
#ifdef _WIN32
            const auto tree = directory / "scratch tree";
#else
            // Not under the test directory: WSL drvfs mounts do not enforce directory modes.
            const auto tree =
                fs::temp_directory_path() / ("coval-scratch-tree-" + std::to_string(::getpid()));
#endif
            const auto held = tree / "held" / "file";
            coval::write_file(held, "x");
            require(coval::remove_tree_or_warn(tree) && !fs::exists(tree),
                    "a removable tree must be removed");
            coval::write_file(held, "x");
#ifdef _WIN32
            {
                // The CRT opens without delete sharing, so the file cannot be deleted while open.
                std::ifstream open(held);
                require(!coval::remove_tree_or_warn(tree), "a failed cleanup must be reported");
            }
#else
            // An unwritable parent directory blocks unlinking its entries (root ignores modes).
            if (::geteuid() != 0) {
                fs::permissions(held.parent_path(), fs::perms::owner_read | fs::perms::owner_exec);
                const bool removed = coval::remove_tree_or_warn(tree);
                fs::permissions(held.parent_path(), fs::perms::owner_all);
                require(!removed, "a failed cleanup must be reported");
            }
#endif
            require(coval::remove_tree_or_warn(tree), "the tree must be removable once released");
        }
        bool refused = false;
        try {
            (void)coval::read_file(input, 10);
        } catch (const std::runtime_error&) {
            refused = true;
        }
        require(refused, "read_file must throw when the limit is exceeded");
        // Fingerprints are fixed width, so concatenated fingerprints cannot alias.
        // "k0" has a leading zero nibble that the legacy spelling dropped (31 digits).
        for (const char* text : {"", "a", "k0", "fingerprint"}) {
            require(coval::fingerprint(text).size() == 32, "fingerprints must be 32 hex digits");
        }
        require(coval::lock_fingerprint("k0") == "8be0e07b562230e9e1ef7d8db262d99",
                "lock fingerprints keep the coval.lock format_version 1 spelling");
        const auto header = directory / "header # with $ spaces.h";
        const auto object = directory / "runtime.o";
        const auto dependencies = directory / "runtime.d";
        coval::write_file(header, "#define VALUE 1\n");
        coval::write_file(object, "object bytes");
        coval::write_file(dependencies, make_path(object) + ": \\\n  " + make_path(header) + "\n");
        auto first = coval::runtime_record(dependencies, object, "toolchain/target/options");
        require(first.has_value(), "escaped dependency names must validate on both hosts");
        require(first == coval::runtime_record(dependencies, object, "toolchain/target/options"),
                "unchanged content must retain runtime cache identity");
        coval::write_file(header, "#define VALUE 2\n");
        require(first != coval::runtime_record(dependencies, object, "toolchain/target/options"),
                "an SDK/header content edit must invalidate the cached runtime");
        coval::write_file(header, "#define VALUE 1\n");
        require(first == coval::runtime_record(dependencies, object, "toolchain/target/options"),
                "content identity must not depend on modification time");
        coval::write_file(object, "changed object");
        require(first != coval::runtime_record(dependencies, object, "toolchain/target/options"),
                "object content changes must invalidate the runtime");
        coval::write_file(object, "object bytes");
        require(first == coval::runtime_record(dependencies, object, "toolchain/target/options"),
                "restoring object content must restore its cache identity");
        require(first != coval::runtime_record(dependencies, object, "different context"),
                "compiler and option changes must invalidate the runtime");
        coval::write_file(dependencies, "malformed dependencies");
        require(!coval::runtime_record(dependencies, object, "context"),
                "malformed dependency records must be rebuilt");
        coval::write_file(dependencies, "runtime.o: missing-sdk-header.h\n");
        require(!coval::runtime_record(dependencies, object, "context"),
                "missing dependencies must be rebuilt");
        std::puts("Runtime cache content and dependency tests passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
