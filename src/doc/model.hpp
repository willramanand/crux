#pragma once
// Doc links + JSON model (docs/architecture/crux-doc.md "Tags", "Model + JSON"): `{@link}` /
// `@see` resolution in module scope and `cruxc doc --format json` (schema 1.1).

#include "crux.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crux::doc {

// One `{@link path}` / `{@link path label}` in a block's body or tag text, or one `@see path`.
// `span` covers `path` in the source. `@see` URLs (`scheme://...`) are not links.
struct DocLink {
    std::string path, label;
    Span span;
};
// Links of the `///` block at `doc` of `text`, in source order; none inside ``` fences.
std::vector<DocLink> doc_links(std::string_view text, Span doc);

// Resolves `path` in the scope of `program.units[from]`: a local item, an imported symbol or
// module alias, a full `a::b::Item` / module path, each optionally followed by `.member` (field,
// variant or method). Returns the canonical id (`a::b::Item`, `a::b::Type.member`, `a::b`).
std::optional<std::string> resolve_link(const Program& program, size_t from, std::string_view path);

// `a.b` (internal module name) -> `a::b`, package identities spelled for users (display_name).
std::string spell_module(std::string_view dotted);

// The entry package's docs as JSON, schema_version "1.1". Run check_docs first (it attaches the
// `///` blocks); output is deterministic (items in source order, index sorted by id).
// `plan` (crux builds): the entry package's manifest name + version (D319, D328); without one
// the name is the entry module path and the version `null`.
std::string doc_json(const Program& program, const SourcePlan* plan = nullptr);

} // namespace crux::doc
