#include "bind_c/manifest.hpp"

#include "crux.hpp"
#include "hash.hpp"
#include "toml_include.hpp"

#include <cstdint>

namespace crux::bind_c {
namespace fs = std::filesystem;
namespace {
bool printable(std::string_view text) {
    for (char c : text) {
        if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7e) {
            return false;
        }
    }
    return true;
}

// A bounded, non-empty, printable string field (no terminal escapes reach a replayed report).
std::optional<std::string> string_field(const toml::table& table, std::string_view key,
                                        std::string& error, std::string_view where) {
    auto value = table[key].value_exact<std::string>();
    if (!value || value->empty() || value->size() > manifest_max_string || !printable(*value)) {
        error = std::string(where);
        error += ": ";
        error += key;
        error += " must be a non-empty printable string of at most 4096 bytes";
        return std::nullopt;
    }
    return value;
}

const toml::array* table_array(const toml::table& doc, std::string_view key, bool required,
                               std::string& error) {
    const toml::node* node = doc.get(key);
    if (!node) {
        if (required) {
            error = "missing [[";
            error += key;
            error += "]]";
        }
        return nullptr;
    }
    const toml::array* array = node->as_array();
    if (!array || !array->is_array_of_tables()) {
        error = std::string(key);
        error += " must be an array of tables";
        return nullptr;
    }
    if (array->size() > manifest_max_entries) {
        error = "too many [[";
        error += key;
        error += "]] entries";
        return nullptr;
    }
    return array;
}
} // namespace

fs::path manifest_path(const fs::path& out) {
    fs::path result = out;
    result.replace_extension(".bind-c.toml");
    return result;
}

std::string toml_quote(std::string_view text) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string result = "\"";
    for (char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            result += '\\';
            result += c;
        } else if (byte < 0x20 || byte == 0x7f) {
            result += "\\u00";
            result += digits[byte >> 4];
            result += digits[byte & 0xf];
        } else {
            result += c;
        }
    }
    result += '"';
    return result;
}

std::string text_digest(std::string_view bytes) {
    if (bytes.find("\r\n") == std::string_view::npos) {
        return hash_hex(bytes);
    }
    std::string folded;
    folded.reserve(bytes.size());
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (bytes[i] == '\r' && i + 1 < bytes.size() && bytes[i + 1] == '\n') {
            continue;
        }
        folded += bytes[i];
    }
    return hash_hex(folded);
}

bool hex_digest(std::string_view text) {
    if (text.size() != 64) {
        return false;
    }
    for (char c : text) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

bool safe_relative_path(std::string_view path) {
    if (path.empty() || path.size() > manifest_max_string || !printable(path) ||
        path.front() == '/' || path.find('\\') != std::string_view::npos ||
        path.find(':') != std::string_view::npos) {
        return false;
    }
    size_t start = 0;
    while (true) {
        const size_t end = path.find('/', start);
        const std::string_view part = path.substr(
            start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (part.empty() || part == "." || part == "..") {
            return false;
        }
        if (end == std::string_view::npos) {
            return true;
        }
        start = end + 1;
    }
}

std::optional<Manifest> parse_manifest(std::string_view text, std::string& error) {
    if (text.size() > manifest_max_bytes) {
        error = "manifest exceeds 16 MiB";
        return std::nullopt;
    }
    toml::table doc;
    try {
        doc = toml::parse(text);
    } catch (const toml::parse_error& failure) {
        error = "invalid TOML at line ";
        error += std::to_string(failure.source().begin.line);
        return std::nullopt;
    }
    const auto version = doc["schema_version"].value_exact<int64_t>();
    if (!version) {
        error = "schema_version missing or not an integer";
        return std::nullopt;
    }
    if (*version != manifest_schema_version) {
        error = "unsupported schema_version ";
        error += std::to_string(*version);
        error += " (this crux reads 1)";
        return std::nullopt;
    }
    Manifest manifest;
    // Informational for the reader, but a cache check refuses a manifest from another generator
    // (absent = 0, never current): the same input may now generate different text.
    if (doc.contains("generator")) {
        const auto generator = doc["generator"].value_exact<int64_t>();
        if (!generator) {
            error = "generator is not an integer";
            return std::nullopt;
        }
        manifest.generator = *generator;
    }
    for (auto [key, slot] :
         {std::pair{"target", &manifest.target}, std::pair{"module", &manifest.module},
          std::pair{"key", &manifest.key}, std::pair{"output", &manifest.output}}) {
        auto value = string_field(doc, key, error, "manifest");
        if (!value) {
            return std::nullopt;
        }
        *slot = std::move(*value);
    }
    if (!hex_digest(manifest.key) || !hex_digest(manifest.output)) {
        error = "key and output must be 64 lower-case hex digits";
        return std::nullopt;
    }
    if (doc.contains("options")) {
        auto options = string_field(doc, "options", error, "manifest");
        if (!options) {
            return std::nullopt;
        }
        if (!hex_digest(*options)) {
            error = "options must be 64 lower-case hex digits";
            return std::nullopt;
        }
        manifest.options = std::move(*options);
    }
    const toml::array* inputs = table_array(doc, "input", true, error);
    if (!inputs) {
        return std::nullopt;
    }
    for (const toml::node& node : *inputs) {
        const toml::table& table = *node.as_table();
        const auto root = table["root"].value_exact<int64_t>();
        if (!root || *root < 0 || *root > manifest_max_root) {
            error = "input: root must be an integer in 0..65535";
            return std::nullopt;
        }
        auto path = string_field(table, "path", error, "input");
        auto digest = path ? string_field(table, "digest", error, "input") : std::nullopt;
        if (!path || !digest) {
            return std::nullopt;
        }
        if (!safe_relative_path(*path)) {
            error = "input: path must be relative inside its root (no .., no absolute path)";
            return std::nullopt;
        }
        if (!hex_digest(*digest)) {
            error = "input: digest must be 64 lower-case hex digits";
            return std::nullopt;
        }
        manifest.inputs.push_back(
            {static_cast<size_t>(*root), std::move(*path), std::move(*digest)});
    }
    const toml::array* skipped = table_array(doc, "skipped", false, error);
    if (!error.empty()) {
        return std::nullopt;
    }
    if (skipped) {
        for (const toml::node& node : *skipped) {
            const toml::table& table = *node.as_table();
            ManifestSkip skip;
            for (auto [key, slot] : {std::pair{"kind", &skip.kind}, std::pair{"name", &skip.name},
                                     std::pair{"reason", &skip.reason}}) {
                auto value = string_field(table, key, error, "skipped");
                if (!value) {
                    return std::nullopt;
                }
                *slot = std::move(*value);
            }
            manifest.skipped.push_back(std::move(skip));
        }
    }
    return manifest;
}

std::optional<Manifest> read_manifest(const fs::path& path, std::string& error) {
    const BoundedRead input = read_bounded(path, manifest_max_bytes);
    if (input.status == BoundedRead::TooLarge) {
        error = "manifest exceeds 16 MiB";
        return std::nullopt;
    }
    if (input.status != BoundedRead::Ok) {
        error = "cannot read manifest";
        return std::nullopt;
    }
    return parse_manifest(input.text, error);
}
} // namespace crux::bind_c
