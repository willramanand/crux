// `cruxc doc --format json` (docs/architecture/crux-doc.md "Model + JSON", schema 1.1).

#include "doc/doc_comment.hpp"
#include "doc/model.hpp"

#include <algorithm>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace crux::doc {
namespace {

// Declaration text from `start` to the first `stops` char outside brackets, `@target::...(..)`
// prefixes dropped, whitespace runs folded to one space.
std::string signature(std::string_view text, size_t start, std::string_view stops) {
    size_t at = start;
    while (at < text.size()) {
        while (at < text.size() &&
               (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' || text[at] == '\n')) {
            ++at;
        }
        if (at >= text.size() || text[at] != '@') {
            break;
        }
        size_t close = text.find(')', at);
        at = close == std::string_view::npos ? text.size() : close + 1;
    }
    std::string out;
    int depth = 0;
    bool space = false;
    for (; at < text.size(); ++at) {
        char c = text[at];
        if (depth == 0 && stops.find(c) != std::string_view::npos) {
            break;
        }
        depth += c == '(' || c == '[' || c == '{' ? 1 : c == ')' || c == ']' || c == '}' ? -1 : 0;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            space = !out.empty();
            continue;
        }
        if (space) {
            out += ' ';
            space = false;
        }
        out += c;
    }
    return out;
}

std::string targets(const std::vector<TargetPredicate>& conditions) {
    std::string out = "[";
    for (size_t i = 0; i < conditions.size(); ++i) {
        out += (i ? "," : "") +
               json_string(conditions[i].predicate + "(\"" + conditions[i].value + "\")");
    }
    return out + "]";
}

struct Entry {
    size_t start;
    std::string id, kind, summary, json;
};

struct Writer {
    const Program& program;
    size_t index;
    const Unit& unit;
    std::string module_id;
    std::vector<Entry> entries;

    std::string file() const {
        return unit.runtime_path.empty() ? unit.source->path : unit.runtime_path;
    }

    // `"doc","summary","tags","links","examples"` members of a block (empty block = empty
    // values). An example carries its own file + fence line, so a doc-test runner needs no
    // other field (crux-doc.md "`@example` doc-tests").
    std::string block(Span doc, std::string& summary) const {
        DocComment comment;
        std::vector<DocLink> links;
        std::vector<DocExample> examples;
        if (doc.end != 0) {
            comment = parse_doc_comment(unit.source->text, doc);
            links = doc_links(unit.source->text, doc);
            examples = doc_examples(unit.source->text, doc);
        }
        summary = comment.summary;
        std::ostringstream out;
        out << "\"summary\":" << json_string(comment.summary)
            << ",\"doc\":" << json_string(comment.body) << ",\"tags\":[";
        for (size_t i = 0; i < comment.tags.size(); ++i) {
            const auto& tag = comment.tags[i];
            out << (i ? "," : "") << "{\"name\":" << json_string(tag.name)
                << ",\"argument\":" << json_string(tag.argument)
                << ",\"text\":" << json_string(tag.text) << '}';
        }
        out << "],\"links\":[";
        for (size_t i = 0; i < links.size(); ++i) {
            auto target = resolve_link(program, index, links[i].path);
            out << (i ? "," : "") << "{\"path\":" << json_string(links[i].path)
                << ",\"label\":" << json_string(links[i].label)
                << ",\"target\":" << (target ? json_string(*target) : "null") << '}';
        }
        out << "],\"examples\":[";
        for (size_t i = 0; i < examples.size(); ++i) {
            const auto& example = examples[i];
            const auto line = unit.source->locate({example.fence, example.fence}).start.first;
            out << (i ? "," : "") << "{\"file\":" << json_string(file()) << ",\"line\":" << line
                << ",\"attrs\":" << json_string(example.attrs)
                << ",\"code\":" << json_string(example.code)
                << ",\"output\":" << (example.output ? json_string(*example.output) : "null")
                << '}';
        }
        out << ']';
        return out.str();
    }

    void item(const std::string& kind, const std::string& name, bool is_public, Span span, Span doc,
              std::string_view stops, const std::string& target_json = "[]") {
        Entry entry{span.start, module_id + "::" + name, kind, "", ""};
        const auto location = unit.source->locate(span);
        std::ostringstream out;
        out << "{\"id\":" << json_string(entry.id) << ",\"kind\":" << json_string(kind)
            << ",\"name\":" << json_string(name)
            << ",\"visibility\":" << (is_public ? "\"pub\"" : "\"private\"")
            << ",\"signature\":" << json_string(signature(unit.source->text, span.start, stops))
            << ",\"targets\":" << target_json << ",\"file\":" << json_string(file())
            << ",\"line\":" << location.start.first << ',' << block(doc, entry.summary) << '}';
        entry.json = out.str();
        entries.push_back(std::move(entry));
    }

    void run() {
        const Module& module = unit.module;
        for (const auto& f : module.functions) {
            if (f.destructor_target.empty() && !f.test) {
                item(f.name.find('.') == std::string::npos ? "fn" : "method", f.name,
                     f.public_symbol, f.span, f.doc, "{;", targets(f.target_conditions));
            }
        }
        for (const auto& c : module.constants) {
            item("const", c.name, c.public_symbol, c.span, c.doc, "=;",
                 targets(c.target_conditions));
        }
        for (const auto& a : module.aliases) {
            item("type", a.name, a.public_symbol, a.span, a.doc, ";", targets(a.target_conditions));
        }
        for (const auto& g : module.globals) {
            item("global", g.name, g.public_symbol, g.span, g.doc, "=;",
                 targets(g.target_conditions));
        }
        for (const auto& s : module.structures) {
            item("struct", s.name, s.public_symbol, s.span, s.doc, "{;",
                 targets(s.target_conditions));
            for (const auto& field : s.fields) {
                item("field", s.name + "." + field.name, s.public_symbol && field.public_symbol,
                     field.span, field.doc, ",;}");
            }
        }
        for (const auto& e : module.enumerations) {
            item("enum", e.name, e.public_symbol, e.span, e.doc, "{;",
                 targets(e.target_conditions));
            for (const auto& variant : e.variants) {
                item("variant", e.name + "." + variant.name, e.public_symbol, variant.span,
                     variant.doc, ",;}");
            }
        }
        for (const auto& i : module.interfaces) {
            item("interface", i.name, i.public_symbol, i.span, i.doc, "{;",
                 targets(i.target_conditions));
            for (const auto& requirement : i.requirements) {
                item("method", i.name + "." + requirement.name, i.public_symbol, requirement.span,
                     requirement.doc, ";");
            }
            for (const auto& type : i.types) {
                // The signature starts at `[ref] type`, not the name.
                Span head = type.span;
                head.start = type.head == std::string::npos ? head.start : type.head;
                item("type", i.name + "." + type.name, i.public_symbol, head, type.doc, ";");
            }
        }
        std::sort(entries.begin(), entries.end(),
                  [](const Entry& a, const Entry& b) { return a.start < b.start; });
    }
};

} // namespace

std::string doc_json(const Program& program, const SourcePlan* plan) {
    std::ostringstream out;
    if (program.units.empty()) {
        return "{}";
    }
    const auto& package = program.units[0]->package_id;
    std::string name = package.empty() ? spell_module(program.units[0]->module.name) : package;
    std::optional<std::string> version;
    if (plan) {
        if (auto entry = plan->packages.find(plan->entry_package); entry != plan->packages.end()) {
            name = entry->second.name.empty() ? name : entry->second.name;
            if (!entry->second.version.empty()) {
                version = entry->second.version;
            }
        }
    }
    // Versioned only from a crux source plan (crux.toml), else null (D319).
    // 1.1 (additive): `examples[]` on every block.
    out << "{\"schema_version\":\"1.1\",\"package\":{\"name\":" << json_string(name)
        << ",\"version\":" << (version ? json_string(*version) : std::string("null"))
        << "},\"modules\":[";
    std::vector<std::tuple<std::string, std::string, std::string>> index;
    bool first = true;
    for (size_t i = 0; i < program.units.size(); ++i) {
        const Unit& unit = *program.units[i];
        if (unit.package_id != package) {
            continue;
        }
        Writer writer{program, i, unit, spell_module(unit.module.name), {}};
        writer.run();
        std::string summary;
        out << (first ? "" : ",") << "{\"path\":" << json_string(writer.module_id) << ','
            << writer.block(unit.module.doc, summary) << ",\"items\":[";
        first = false;
        index.emplace_back(writer.module_id, "module", summary);
        for (size_t j = 0; j < writer.entries.size(); ++j) {
            const auto& entry = writer.entries[j];
            out << (j ? "," : "") << entry.json;
            index.emplace_back(entry.id, entry.kind, entry.summary);
        }
        out << "]}";
    }
    std::sort(index.begin(), index.end());
    out << "],\"index\":[";
    for (size_t i = 0; i < index.size(); ++i) {
        const auto& [id, kind, summary] = index[i];
        out << (i ? "," : "") << "{\"path\":" << json_string(id)
            << ",\"kind\":" << json_string(kind) << ",\"summary\":" << json_string(summary) << '}';
    }
    out << "]}\n";
    return out.str();
}

} // namespace crux::doc
