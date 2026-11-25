#include "bind_c/overlay.hpp"

#include "crux.hpp"
#include "toml_include.hpp"

#include <array>
#include <cstdint>
#include <tuple>

namespace crux::bind_c {
namespace {
bool identifier(std::string_view name) {
    if (name.empty() || name.size() > overlay_max_string || (name[0] >= '0' && name[0] <= '9')) {
        return false;
    }
    for (char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_')) {
            return false;
        }
    }
    return true;
}

bool decimal(std::string_view text) {
    if (text.empty() || text.size() > 19) {
        return false;
    }
    for (char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

// A `len`: a parameter name, a member path `a->b` (each part an identifier) or a constant.
bool length_expression(std::string_view text) {
    if (decimal(text)) {
        return true;
    }
    size_t start = 0;
    while (true) {
        const size_t arrow = text.find("->", start);
        if (!identifier(text.substr(start, arrow - start))) {
            return false;
        }
        if (arrow == std::string_view::npos) {
            return true;
        }
        start = arrow + 2;
    }
}

// Printable ASCII (no terminal escapes reach a generated comment or a report line).
bool printable(std::string_view text) {
    for (char c : text) {
        if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7e) {
            return false;
        }
    }
    return true;
}

struct Reader {
    std::string& error;

    bool fail(std::string_view where, std::string_view what) {
        error = std::string(where) + ": " + std::string(what);
        return false;
    }

    // Only `allowed` keys (an unknown key is refused, not ignored: a typo must not drop a
    // contract silently).
    bool keys(const toml::table& table, std::string_view where,
              std::initializer_list<std::string_view> allowed) {
        for (const auto& [key, value] : table) {
            bool known = false;
            for (std::string_view name : allowed) {
                known = known || key.str() == name;
            }
            if (!known) {
                return fail(where, "unknown key (see native-interop.md Binding overlays)");
            }
        }
        return true;
    }

    std::optional<std::string> name(const toml::table& table, std::string_view key,
                                    std::string_view where) {
        auto value = table[key].value_exact<std::string>();
        if (!value || !identifier(*value)) {
            fail(where, std::string(key) + " must be an ASCII C identifier");
            return std::nullopt;
        }
        return value;
    }

    // An optional citation / text field: printable, at most overlay_max_string bytes.
    std::optional<std::string> text(const toml::table& table, std::string_view key,
                                    std::string_view where, bool& ok) {
        const toml::node* node = table.get(key);
        if (!node) {
            return std::string();
        }
        auto value = node->value_exact<std::string>();
        if (!value || value->empty() || value->size() > overlay_max_string || !printable(*value)) {
            ok = fail(where, std::string(key) + " must be a non-empty printable string of at " +
                                 "most 1024 bytes");
            return std::nullopt;
        }
        return value;
    }

    const toml::array* tables(const toml::table& doc, std::string_view key) {
        const toml::node* node = doc.get(key);
        if (!node) {
            return nullptr;
        }
        const toml::array* array = node->as_array();
        if (!array || !array->is_array_of_tables()) {
            fail(key, "must be an array of tables");
            return nullptr;
        }
        if (array->size() > overlay_max_entries) {
            fail(key, "too many entries (at most 262144)");
            return nullptr;
        }
        return array;
    }
};
} // namespace

bool contract_kind(std::string_view kind) {
    static constexpr std::array<std::string_view, 10> kinds = {
        "nonnull",      "optional", "reads",      "reads_bytes",    "writes",
        "writes_bytes", "cstring",  "com_outptr", "com_outptr_opt", "unknown"};
    for (std::string_view known : kinds) {
        if (kind == known) {
            return true;
        }
    }
    return false;
}

std::optional<Overlay> parse_overlay(std::string_view text, std::string& error) {
    if (text.size() > overlay_max_bytes) {
        error = "overlay exceeds 8 MiB";
        return std::nullopt;
    }
    toml::table doc;
    try {
        doc = toml::parse(text);
    } catch (const toml::parse_error& failure) {
        error = "invalid TOML at line " + std::to_string(failure.source().begin.line);
        return std::nullopt;
    }
    Reader read{error};
    if (!read.keys(doc, "overlay",
                   {"schema", "param", "result", "interface", "status", "unsafe", "single",
                    "address", "addref"})) {
        return std::nullopt;
    }
    if (doc["schema"].value_exact<int64_t>() != int64_t{1}) {
        error = "overlay: schema must be 1";
        return std::nullopt;
    }
    Overlay overlay;
    for (std::string_view array_key :
         {"param", "result", "interface", "status", "unsafe", "single", "address", "addref"}) {
        if (doc.get(array_key) && !read.tables(doc, array_key)) {
            return std::nullopt;
        }
    }
    if (const toml::array* params = read.tables(doc, "param")) {
        for (const toml::node& node : *params) {
            const toml::table& entry = *node.as_table();
            if (!read.keys(entry, "[[param]]", {"function", "param", "contract", "len"})) {
                return std::nullopt;
            }
            const auto function = read.name(entry, "function", "[[param]]");
            const auto param = function ? read.name(entry, "param", "[[param]]") : std::nullopt;
            if (!param) {
                return std::nullopt;
            }
            Contract contract;
            contract.kind = entry["contract"].value_exact<std::string>().value_or("");
            if (!contract_kind(contract.kind)) {
                error = "[[param]]: contract must be nonnull, optional, reads, reads_bytes, "
                        "writes, writes_bytes, cstring, com_outptr, com_outptr_opt or unknown";
                return std::nullopt;
            }
            contract.len = entry["len"].value_exact<std::string>().value_or("");
            const bool sized =
                contract.kind.starts_with("reads") || contract.kind.starts_with("writes");
            if (sized != !contract.len.empty() || (sized && !length_expression(contract.len))) {
                error = "[[param]]: len (a parameter, a->b path or a constant) is required for "
                        "reads / writes and refused otherwise";
                return std::nullopt;
            }
            if (!overlay.params[*function].emplace(*param, contract).second) {
                error = "[[param]]: " + *function + "." + *param + " is listed twice";
                return std::nullopt;
            }
        }
    }
    if (const toml::array* results = read.tables(doc, "result")) {
        for (const toml::node& node : *results) {
            const toml::table& entry = *node.as_table();
            if (!read.keys(entry, "[[result]]", {"function", "contract"})) {
                return std::nullopt;
            }
            const auto function = read.name(entry, "function", "[[result]]");
            if (!function) {
                return std::nullopt;
            }
            const std::string contract = entry["contract"].value_exact<std::string>().value_or("");
            if (contract != "nullable" && contract != "nonnull") {
                error = "[[result]]: contract must be nullable or nonnull";
                return std::nullopt;
            }
            if (!overlay.results.emplace(*function, contract).second) {
                error = "[[result]]: " + *function + " is listed twice";
                return std::nullopt;
            }
        }
    }
    if (const toml::array* interfaces = read.tables(doc, "interface")) {
        for (const toml::node& node : *interfaces) {
            const toml::table& entry = *node.as_table();
            if (!read.keys(entry, "[[interface]]", {"name", "share", "transfer"})) {
                return std::nullopt;
            }
            const auto name = read.name(entry, "name", "[[interface]]");
            bool ok = name.has_value();
            const auto share = ok ? read.text(entry, "share", "[[interface]]", ok) : std::nullopt;
            const auto transfer =
                ok ? read.text(entry, "transfer", "[[interface]]", ok) : std::nullopt;
            if (!ok || !share || !transfer) {
                return std::nullopt;
            }
            if (!overlay.interfaces.emplace(*name, ComInterfaceConfig{*share, *transfer}).second) {
                error = "[[interface]]: " + *name + " is listed twice";
                return std::nullopt;
            }
        }
    }
    // `[[status]]` (D-C72) and `[[unsafe]]` (D-C355): one COM method each.
    for (const auto& [key, label, into] :
         {std::tuple{"status", "[[status]]", &overlay.status},
          std::tuple{"unsafe", "[[unsafe]]", &overlay.unsafe_methods}}) {
        const toml::array* methods = read.tables(doc, key);
        if (!methods) {
            continue;
        }
        for (const toml::node& node : *methods) {
            const toml::table& entry = *node.as_table();
            if (!read.keys(entry, label, {"interface", "method"})) {
                return std::nullopt;
            }
            const auto interface = read.name(entry, "interface", label);
            const auto method = interface ? read.name(entry, "method", label) : std::nullopt;
            if (!method) {
                return std::nullopt;
            }
            into->insert(*interface + "." + *method);
        }
    }
    // `[[single]]` (D-C359): one COM method parameter proved one element despite a count-like
    // integer beside it.
    if (const toml::array* singles = read.tables(doc, "single")) {
        for (const toml::node& node : *singles) {
            const toml::table& entry = *node.as_table();
            if (!read.keys(entry, "[[single]]", {"interface", "method", "param"})) {
                return std::nullopt;
            }
            const auto interface = read.name(entry, "interface", "[[single]]");
            const auto method = interface ? read.name(entry, "method", "[[single]]") : std::nullopt;
            const auto param = method ? read.name(entry, "param", "[[single]]") : std::nullopt;
            if (!param) {
                return std::nullopt;
            }
            overlay.single_params.insert(*interface + "." + *method + "." + *param);
        }
    }
    // `[[address]]` (D-C360): a C type (typedef or record tag) whose integer holds an address.
    if (const toml::array* addresses = read.tables(doc, "address")) {
        for (const toml::node& node : *addresses) {
            const toml::table& entry = *node.as_table();
            if (!read.keys(entry, "[[address]]", {"type"})) {
                return std::nullopt;
            }
            const auto type = read.name(entry, "type", "[[address]]");
            if (!type) {
                return std::nullopt;
            }
            overlay.address_types.insert(*type);
        }
    }
    // `[[addref]]` (D-C363): the callee AddRefs every interface argument it keeps. `method` is
    // one method or `*` (every method of the interface); `reason` (the SDK citation) is required.
    if (const toml::array* vouched = read.tables(doc, "addref")) {
        for (const toml::node& node : *vouched) {
            const toml::table& entry = *node.as_table();
            if (!read.keys(entry, "[[addref]]", {"interface", "method", "reason"})) {
                return std::nullopt;
            }
            const auto interface = read.name(entry, "interface", "[[addref]]");
            if (!interface) {
                return std::nullopt;
            }
            const bool every = entry["method"].value_exact<std::string>() == std::string("*");
            const auto method =
                every ? std::optional<std::string>("*") : read.name(entry, "method", "[[addref]]");
            if (!method) {
                error = "[[addref]]: method must be an ASCII C identifier or *";
                return std::nullopt;
            }
            bool ok = true;
            const auto reason = read.text(entry, "reason", "[[addref]]", ok);
            if (!ok || !reason) {
                return std::nullopt;
            }
            if (reason->empty()) {
                error = "[[addref]]: reason (the SDK citation) is required";
                return std::nullopt;
            }
            const std::string key = *interface + "." + *method;
            if (!overlay.addref.emplace(key, *reason).second) {
                error = "[[addref]]: " + key + " is listed twice";
                return std::nullopt;
            }
        }
    }
    return overlay;
}

std::optional<Overlay> read_overlay(const std::filesystem::path& path, std::string& error) {
    const BoundedRead input = read_bounded(path, overlay_max_bytes);
    if (input.status == BoundedRead::TooLarge) {
        error = "overlay exceeds 8 MiB";
        return std::nullopt;
    }
    if (input.status != BoundedRead::Ok) {
        error = "cannot read overlay " + path.string();
        return std::nullopt;
    }
    return parse_overlay(input.text, error);
}
} // namespace crux::bind_c
