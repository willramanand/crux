#include "doc/model.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace crux::doc {
namespace {

bool blank(char c) {
    return c == ' ' || c == '\t' || c == '\r';
}

std::string_view trim(std::string_view text) {
    while (!text.empty() && blank(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && blank(text.back())) {
        text.remove_suffix(1);
    }
    return text;
}

// One word starting at `at` of `text` (stops at a blank, newline or `stop`).
size_t word_end(std::string_view text, size_t at, char stop) {
    while (at < text.size() && !blank(text[at]) && text[at] != '\n' && text[at] != stop) {
        ++at;
    }
    return at;
}

bool has_item(const Module& module, std::string_view name) {
    auto named = [&](const auto& items) {
        return std::any_of(items.begin(), items.end(),
                           [&](const auto& item) { return item.name == name; });
    };
    return named(module.functions) || named(module.structures) || named(module.enumerations) ||
           named(module.constants) || named(module.aliases) || named(module.globals);
}

bool has_member(const Module& module, const std::string& owner, std::string_view member) {
    for (const auto& structure : module.structures) {
        if (structure.name == owner &&
            std::any_of(structure.fields.begin(), structure.fields.end(),
                        [&](const Field& field) { return field.name == member; })) {
            return true;
        }
    }
    for (const auto& enumeration : module.enumerations) {
        if (enumeration.name == owner &&
            std::any_of(enumeration.variants.begin(), enumeration.variants.end(),
                        [&](const Variant& variant) { return variant.name == member; })) {
            return true;
        }
    }
    const std::string method = owner + "." + std::string(member);
    return std::any_of(module.functions.begin(), module.functions.end(),
                       [&](const Function& function) { return function.name == method; });
}

std::optional<size_t> unit_named(const Program& program, std::string_view dotted) {
    for (size_t i = 0; i < program.units.size(); ++i) {
        if (program.units[i]->module.name == dotted) {
            return i;
        }
    }
    return std::nullopt;
}

} // namespace

std::string spell_module(std::string_view dotted) {
    // User spelling (D328): a source plan's internal package identity -> `` (entry) or `label::`.
    return display_name(dotted);
}

std::vector<DocLink> doc_links(std::string_view text, Span doc) {
    std::vector<DocLink> links;
    bool fence = false;
    bool code = false; // an inline code span opened on an earlier line of the paragraph
    size_t line = doc.start;
    while (line < doc.end && line < text.size()) {
        size_t end = std::min(text.find('\n', line), std::min<size_t>(doc.end, text.size()));
        // D348: every search stops at the line end; an unbounded `find` scanned the rest of the
        // file per doc line (quadratic: +3.6 s on a 100k-line documented file, Debug).
        const std::string_view upto = text.substr(0, end);
        size_t at = upto.find("///", line);
        if (at == std::string_view::npos || at >= end) {
            line = end + 1;
            continue;
        }
        at += 3;
        std::string_view content = text.substr(at, end - at);
        std::string_view stripped = trim(content);
        if (stripped.starts_with("```")) {
            fence = !fence;
            code = false;
        } else if (stripped.empty() || stripped.starts_with('@')) {
            code = false; // a paragraph / tag ends; Markdown joins only its own lines
        }
        if (!fence && !stripped.starts_with("```")) {
            if (stripped.starts_with("@see") && stripped.size() > 4 && blank(stripped[4])) {
                size_t start = at + static_cast<size_t>(stripped.data() - content.data()) + 4;
                while (start < end && blank(text[start])) {
                    ++start;
                }
                size_t stop = word_end(text, start, '\0');
                auto target = text.substr(start, stop - start);
                if (!target.empty() && target.find("://") == std::string_view::npos) {
                    links.push_back({std::string(target), "", {start, stop}});
                }
            }
            for (size_t open = upto.find("{@link", at);
                 open != std::string_view::npos && open < end;
                 open = upto.find("{@link", open + 6)) {
                size_t start = open + 6;
                if (start < end && !blank(text[start]) && text[start] != '}') {
                    continue; // `{@linkx`
                }
                if (code != (std::count(text.data() + at, text.data() + open, '`') % 2 == 1)) {
                    continue; // inside an inline code span
                }
                while (start < end && blank(text[start])) {
                    ++start;
                }
                size_t stop = word_end(text, start, '}');
                size_t close = upto.find('}', stop);
                size_t label_end = close == std::string_view::npos || close > end ? end : close;
                links.push_back({std::string(text.substr(start, stop - start)),
                                 std::string(trim(text.substr(stop, label_end - stop))),
                                 {start, stop}});
            }
            code = code != (std::count(text.data() + at, text.data() + end, '`') % 2 == 1);
        }
        line = end + 1;
    }
    return links;
}

std::optional<std::string> resolve_link(const Program& program, size_t from,
                                        std::string_view path) {
    std::string_view head = path, member;
    if (auto dot = path.find('.'); dot != std::string_view::npos) {
        head = path.substr(0, dot);
        member = path.substr(dot + 1);
        if (member.empty() || member.find('.') != std::string_view::npos) {
            return std::nullopt;
        }
    }
    std::vector<std::string> segments;
    for (size_t at = 0;;) {
        size_t next = head.find("::", at);
        segments.emplace_back(head.substr(at, next - at));
        if (segments.back().empty()) {
            return std::nullopt;
        }
        if (next == std::string_view::npos) {
            break;
        }
        at = next + 2;
    }
    const Unit& unit = *program.units[from];
    // In package mode the loader names units `<package id>.<module>` (modules.cpp), so a
    // written `geo::shift` also looks for `<package id>.geo` of the linking unit's package.
    auto module_unit = [&](std::string_view dotted) {
        auto found = unit_named(program, dotted);
        if (!found && !unit.package_id.empty()) {
            found = unit_named(program, unit.package_id + "." + std::string(dotted));
        }
        return found;
    };
    std::optional<size_t> found;
    std::string name; // empty = the module itself
    if (segments.size() == 1) {
        const auto& only = segments[0];
        if (has_item(unit.module, only)) {
            found = from, name = only;
        } else if (auto symbol = unit.imported_symbols.find(only);
                   symbol != unit.imported_symbols.end()) {
            found = symbol->second.unit, name = symbol->second.name;
        } else if (auto alias = unit.imports.find(only); alias != unit.imports.end()) {
            found = alias->second;
        } else {
            found = module_unit(only);
        }
    } else {
        std::string full;
        auto alias = unit.imports.find(segments[0]);
        full =
            alias != unit.imports.end() ? program.units[alias->second]->module.name : segments[0];
        for (size_t i = 1; i < segments.size(); ++i) {
            full += "." + segments[i];
        }
        found = module_unit(full);
        if (!found) {
            auto dot = full.find_last_of('.');
            auto owner = module_unit(std::string_view(full).substr(0, dot));
            if (owner && has_item(program.units[*owner]->module, full.substr(dot + 1))) {
                found = owner, name = full.substr(dot + 1);
            }
        }
    }
    if (!found) {
        return std::nullopt;
    }
    const Module& module = program.units[*found]->module;
    if (!member.empty() && (name.empty() || !has_member(module, name, member))) {
        return std::nullopt;
    }
    std::string id = spell_module(module.name);
    if (!name.empty()) {
        id += "::" + name;
    }
    if (!member.empty()) {
        id += "." + std::string(member);
    }
    return id;
}

} // namespace crux::doc
