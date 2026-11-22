// Vendored C link inputs + notices (vendored-c.md step 6 slice 1, D-C32): link.cpp
// vendor_link_inputs / write_third_party_notices over a fake installed vendor root.
// Usage: crux-vendor-link-tests <work_dir>
#include "codegen/link.hpp"

#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
int failures = 0;

void expect(const char* name, bool condition, const std::string& detail = {}) {
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", name);
    if (!condition) {
        ++failures;
        if (!detail.empty()) {
            std::printf("  %s\n", detail.c_str());
        }
    }
}

void write(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

void lib(const fs::path& root, const std::string& name, const std::vector<std::string>& archives,
         const std::vector<std::string>& deps) {
    std::string listed, depends;
    for (const auto& archive : archives) {
        listed += archive + "\n";
        write(root / name / archive, "!<arch>\n");
    }
    for (const auto& dep : deps) {
        depends += dep + "\n";
    }
    write(root / name / "ARCHIVES", listed);
    write(root / name / "DEPS", depends);
    write(root / name / "NOTICE.txt", name + " license text\n");
}

std::string joined(const std::vector<std::string>& names) {
    std::string text;
    for (const auto& name : names) {
        text += (text.empty() ? "" : " ") + name;
    }
    return text;
}

std::string archive_names(const crux::VendorLink& link) {
    std::vector<std::string> names;
    names.reserve(link.archives.size());
    for (const auto& path : link.archives) {
        names.push_back(path.filename().string());
    }
    return joined(names);
}
int run(int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    const fs::path work = fs::absolute(argv[1]);
    fs::remove_all(work);
    const fs::path root = work / "lib" / "crux" / "vendor";
    lib(root, "aws-lc", {"aws-lc-ssl-5.12.0.a", "aws-lc-5.12.0.a"}, {});
    lib(root, "nghttp2", {"nghttp2-1.66.0.a"}, {});
    lib(root, "c-ares", {"c-ares-1.34.5.a"}, {});
    lib(root, "curl", {"curl-8.14.1.a"}, {"aws-lc", "nghttp2", "c-ares"});
    lib(root, "zlib-ng", {"zlib-ng-2.2.4.a"}, {});
    lib(root, "loop-a", {"loop-a-1.0.a"}, {"loop-b"});
    lib(root, "loop-b", {"loop-b-1.0.a"}, {"loop-a"});

    // Used -> each archive once, every lib before its deps.
    auto link = crux::vendor_link_inputs({"curl"}, root);
    expect("curl closure", link.error.empty() && joined(link.libs) == "curl aws-lc nghttp2 c-ares",
           link.error + joined(link.libs));
    expect("curl archives ordered",
           archive_names(link) == "curl-8.14.1.a aws-lc-ssl-5.12.0.a aws-lc-5.12.0.a "
                                  "nghttp2-1.66.0.a c-ares-1.34.5.a",
           archive_names(link));
    link = crux::vendor_link_inputs({"nghttp2", "curl", "zlib-ng", "curl", "nghttp2"}, root);
    // Order among independent libs is any valid one (deterministic for a given input); the rule
    // is each once + users before deps.
    expect("shared dep once, after its user",
           link.error.empty() && joined(link.libs) == "zlib-ng curl aws-lc c-ares nghttp2" &&
               link.archives.size() == 6,
           link.error + joined(link.libs));
    // Unused -> nothing, and no file access at all (missing root is fine).
    link = crux::vendor_link_inputs({}, work / "no-such-root");
    expect("unused -> no archives",
           link.error.empty() && link.libs.empty() && link.archives.empty());
    link = crux::vendor_link_inputs({"zlib-ng"}, root);
    expect("unrelated lib alone",
           joined(link.libs) == "zlib-ng" && archive_names(link) == "zlib-ng-2.2.4.a");
    // Refusals.
    link = crux::vendor_link_inputs({"openssl"}, root);
    expect("unknown lib refused", !link.error.empty() && link.archives.empty(), link.error);
    link = crux::vendor_link_inputs({"../curl"}, root);
    expect("path-like name refused", link.error.find("invalid") != std::string::npos, link.error);
    link = crux::vendor_link_inputs({"loop-a"}, root);
    expect("dependency cycle refused", link.error.find("cycle") != std::string::npos, link.error);
    write(root / "broken" / "DEPS", "");
    write(root / "broken" / "ARCHIVES", "missing-1.0.a\n");
    link = crux::vendor_link_inputs({"broken"}, root);
    expect("listed archive missing refused", link.error.find("missing") != std::string::npos,
           link.error);

    // Notices beside the output only when a vendored lib links.
    const fs::path out = work / "out" / "app.exe";
    fs::create_directories(out.parent_path());
    std::string error;
    const fs::path notices_file = out.parent_path() / "app.exe.THIRD_PARTY_NOTICES.txt";
    expect("notices named after the output (D-C34)",
           crux::third_party_notices_path(out) == notices_file);
    expect("no libs -> ok", crux::write_third_party_notices(out, {}, root, error));
    expect("no libs -> no notices file", !fs::exists(notices_file));
    link = crux::vendor_link_inputs({"curl"}, root);
    expect("notices written", crux::write_third_party_notices(out, link.libs, root, error), error);
    std::ostringstream text;
    {
        // Closed before remove_all: Windows refuses to delete an open file.
        std::ifstream in(notices_file, std::ios::binary);
        text << in.rdbuf();
    }
    const auto notices = text.str();
    expect("notices name app + every lib in order",
           notices.find("linked into app.exe") != std::string::npos &&
               notices.find("==== curl ====\ncurl license text") <
                   notices.find("==== aws-lc ====") &&
               notices.find("==== aws-lc ====") < notices.find("==== c-ares ====") &&
               notices.find("zlib-ng") == std::string::npos,
           notices);
    // A rebuild without vendored code retires our notices, never a file someone else wrote.
    expect("no libs again -> ok", crux::write_third_party_notices(out, {}, root, error), error);
    expect("stale cruxc notices removed", !fs::exists(notices_file));
    write(notices_file, "my own notes\n");
    expect("foreign file -> ok", crux::write_third_party_notices(out, {}, root, error), error);
    expect("foreign file kept", fs::exists(notices_file));
    // Depth bound has its own message (not "invalid name").
    for (int i = 0; i < 70; ++i) {
        write(root / ("deep" + std::to_string(i)) / "DEPS", "deep" + std::to_string(i + 1) + "\n");
    }
    link = crux::vendor_link_inputs({"deep0"}, root);
    expect("depth limit refused", link.error.find("deeper than 64") != std::string::npos,
           link.error);
    expect("vendor root beside bin", crux::vendor_root_for(fs::path("C:/t/bin/cruxc.exe")) ==
                                         fs::path("C:/t/lib/crux/vendor"));

    if (failures) {
        std::printf("vendor_link: %d failed\n", failures);
        return 1;
    }
    fs::remove_all(work);
    std::printf("vendor_link: ok\n");
    return 0;
}
} // namespace

// Filesystem setup throws on I/O errors: report and fail, never escape main.
int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "vendor_link: %s\n", error.what());
        return 1;
    }
}
