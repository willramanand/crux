// Static API doc site (docs/architecture/crux-doc.md "HTML site", step 6; D323-D326).

#include "doc/html.hpp"

#include "crux.hpp"
#include "doc/editor.hpp"
#include "doc/markdown.hpp"
#include "lsp_json.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux::doc {
namespace {

using lsp::Json;

// Light / dark tokens shared with the manual site (scripts/build_manual.py STYLE).
constexpr std::string_view style = R"css(
:root { color-scheme: light dark; --bg:#fbfbf9; --fg:#1d1f21; --muted:#5b6168; --line:#d9dcdf;
  --accent:#1f5fbf; --code-bg:#f1f2f0; --badge-bg:#dfe9f8; --badge-fg:#17407f; --warn-bg:#f8e7d0;
  --warn-fg:#7a4300; }
@media (prefers-color-scheme: dark) { :root { --bg:#16181b; --fg:#e2e4e6; --muted:#9aa1a8;
  --line:#33373c; --accent:#7fb0ff; --code-bg:#22252a; --badge-bg:#203350; --badge-fg:#c4d9ff;
  --warn-bg:#4a3215; --warn-fg:#ffd8a8; } }
* { box-sizing:border-box; }
body { margin:0; background:var(--bg); color:var(--fg); font:16px/1.55 system-ui, sans-serif; }
header { border-bottom:1px solid var(--line); padding:.6rem 16px; font-size:.95rem; }
main { max-width:60rem; margin:0 auto; padding:1rem 16px 3rem; }
a { color:var(--accent); }
code, pre { font-family:ui-monospace, Consolas, monospace; font-size:.92em; }
code { background:var(--code-bg); padding:.05em .3em; border-radius:3px; }
pre { background:var(--code-bg); padding:.7rem .9rem; overflow-x:auto; border-radius:4px; }
pre code { background:none; padding:0; }
table { border-collapse:collapse; width:100%; margin:.5rem 0 1.2rem; }
td, th { border-bottom:1px solid var(--line); padding:.3rem .5rem; text-align:left; vertical-align:top; }
.badge { display:inline-block; font-size:.75rem; padding:0 .45em; margin-left:.4em; border-radius:3px;
  background:var(--badge-bg); color:var(--badge-fg); vertical-align:middle; }
.badge.deprecated { background:var(--warn-bg); color:var(--warn-fg); }
.item { border-top:1px solid var(--line); margin-top:1.5rem; padding-top:.5rem; }
.sig { font-weight:600; }
.src-link { float:right; font-size:.85rem; }
.muted { color:var(--muted); }
.code .cap { font-size:.8rem; margin-bottom:-.3rem; }
.code pre { margin-top:.3rem; }
pre.source span { display:block; }
pre.source a.n { display:inline-block; width:3.5em; color:var(--muted); text-decoration:none; }
pre.source span:target { background:var(--badge-bg); }
header .all { margin-left:1rem; }
#crux-search { margin-left:1rem; padding:.15rem .4rem; font:inherit; background:var(--bg); color:var(--fg);
  border:1px solid var(--line); border-radius:3px; }
#crux-results { list-style:none; margin:.3rem 0 0; padding:0; max-width:60rem; }
#crux-results li { padding:.1rem 0; }
)css";

// Vanilla search over search-index.js (no deps): prefix matches first, then substring.
constexpr std::string_view search_script = R"js((function () {
  var me = document.currentScript, root = (me && me.getAttribute("data-root")) || "";
  var box = document.getElementById("crux-search"), list = document.getElementById("crux-results");
  var rows = window.CRUX_SEARCH;
  if (!box || !list || !rows) { return; }
  box.hidden = false;
  function show(query) {
    while (list.firstChild) { list.removeChild(list.firstChild); }
    query = query.trim().toLowerCase();
    if (!query) { return; }
    var prefix = [], inner = [];
    for (var i = 0; i < rows.length; i++) {
      var path = rows[i][0].toLowerCase(), name = path.split(/::|\./).pop();
      if (path.indexOf(query) === 0 || name.indexOf(query) === 0) { prefix.push(rows[i]); }
      else if (path.indexOf(query) >= 0) { inner.push(rows[i]); }
    }
    var hits = prefix.concat(inner).slice(0, 50);
    for (var j = 0; j < hits.length; j++) {
      var li = document.createElement("li"), a = document.createElement("a");
      var code = document.createElement("code"), kind = document.createElement("span");
      a.href = root + hits[j][3];
      code.textContent = hits[j][0];
      a.appendChild(code);
      kind.className = "muted";
      kind.textContent = " " + hits[j][1] + (hits[j][2] ? " - " + hits[j][2] : "");
      li.appendChild(a);
      li.appendChild(kind);
      list.appendChild(li);
    }
  }
  box.addEventListener("input", function () { show(box.value); });
  box.addEventListener("keydown", function (event) {
    var first = list.querySelector("a");
    if (event.key === "Enter" && first) { window.location.href = first.href; }
  });
})();
)js";

std::string escape(std::string_view text) {
    std::string out;
    for (char c : text) {
        switch (c) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        default:
            out += c;
        }
    }
    return out;
}

std::string str(const Json& value, std::string_view key) {
    const auto* text = value.string_at(key);
    return text ? *text : std::string();
}

struct Tag {
    std::string name, argument, text;
};
struct Link {
    std::string path, label, target;
};
struct Block {
    std::string summary, doc;
    std::vector<Tag> tags;
    std::vector<Link> links;
};
struct Item {
    std::string id, kind, name, signature, file;
    bool is_public = false;
    std::vector<std::string> targets;
    int64_t line = 0;
    Block block;
};
struct ModuleDoc {
    std::string path;
    Block block;
    std::vector<Item> items;
};

Block read_block(const Json& value) {
    Block block{str(value, "summary"), str(value, "doc"), {}, {}};
    if (const auto* tags = value.get("tags"); tags && tags->is_array()) {
        for (const auto& tag : tags->items()) {
            block.tags.push_back({str(tag, "name"), str(tag, "argument"), str(tag, "text")});
        }
    }
    if (const auto* links = value.get("links"); links && links->is_array()) {
        for (const auto& link : links->items()) {
            block.links.push_back({str(link, "path"), str(link, "label"), str(link, "target")});
        }
    }
    return block;
}

// `a/b.cx` -> a safe relative page path below `src/` (no `..`, no drive or root, plain bytes).
std::string source_stem(std::string_view file) {
    std::string out, segment;
    auto flush = [&] {
        if (!segment.empty() && segment != "." && segment != "..") {
            out += (out.empty() ? "" : "/") + segment;
        }
        segment.clear();
    };
    for (char c : file) {
        if (c == '/' || c == '\\') {
            flush();
        } else {
            auto byte = static_cast<unsigned char>(c);
            segment += std::isalnum(byte) || c == '.' || c == '-' || c == '_' ? c : '_';
        }
    }
    flush();
    return out.empty() ? "source" : out;
}

std::string up(std::string_view page) {
    std::string out;
    for (char c : page) {
        if (c == '/') {
            out += "../";
        }
    }
    return out;
}

// A Windows device name (`con`, `nul.x`, `COM1` ...): reserved there whatever the extension, so
// `con.html` is not a file. Checked per path segment, case-folded, on the part before the first
// `.`. Only called on stems `claim` already reduced to ASCII letters, digits, `.`, `-`, `_` (every
// other byte, so `$` and the UTF-8 bytes of `com¹`, becomes `_`): `conin$`, `conout$`, `clock$` and
// the superscript `com¹-³` / `lpt¹-³` can never reach it, so they need no entry here.
bool windows_device(std::string_view segment) {
    std::string base(segment.substr(0, segment.find('.')));
    for (auto& c : base) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (base == "con" || base == "prn" || base == "aux" || base == "nul") {
        return true;
    }
    return base.size() == 4 && (base.starts_with("com") || base.starts_with("lpt")) &&
           base[3] >= '1' && base[3] <= '9';
}

bool is_type(std::string_view kind) {
    return kind == "struct" || kind == "enum" || kind == "interface";
}

class Renderer {
  public:
    Renderer(std::string package, std::string version, std::vector<ModuleDoc> modules,
             const SourceTexts& sources)
        : package_(std::move(package)), version_(std::move(version)), modules_(std::move(modules)),
          sources_(sources) {
        // Page paths first (D327): stems are claimed case-folded, so `Foo` / `foo` or
        // `a b.cx` / `a_b.cx` never land on one file on a case-insensitive file system.
        for (const auto& module : modules_) {
            urls_[module.path] = claim("m/", module_stem(module.path));
            for (const auto& item : module.items) {
                if (is_type(item.kind) && item.name.find('.') == std::string::npos) {
                    urls_[item.id] = claim("t/", module_stem(module.path) + "." + item.name);
                }
            }
        }
        for (const auto& [file, text] : sources_) {
            source_pages_[file] = claim("src/", source_stem(file));
        }
        // Anchors: free items claim `#name` first; a member takes `#member` unless that is taken
        // on its page (a field and a method of one type, an alias method against a free item),
        // then `#Owner.member`: no identifier-only free anchor and no Markdown heading id holds
        // a `.`, so the second form cannot clash either.
        for (const auto& module : modules_) {
            const std::string module_url = urls_[module.path];
            for (const auto& item : module.items) {
                if (item.name.find('.') != std::string::npos) {
                    continue;
                }
                if (!is_type(item.kind)) { // types have their own page, claimed above
                    anchors_[module_url].insert(item.name);
                    urls_[item.id] = module_url + "#" + item.name;
                }
                if (is_type(item.kind) || item.kind == "type") {
                    types_by_name_[item.name].push_back(item.id);
                    type_ids_.insert(item.id);
                }
            }
            for (const auto& item : module.items) {
                auto dot = item.name.find('.');
                if (dot == std::string::npos) {
                    continue;
                }
                const std::string owner = item.name.substr(0, dot);
                const Item* type = find(module, owner);
                const std::string page_url =
                    type && is_type(type->kind) ? type_page(module, owner) : module_url;
                auto& taken = anchors_[page_url];
                std::string anchor = item.name.substr(dot + 1);
                if (!taken.insert(anchor).second) {
                    anchor = item.name;
                    taken.insert(anchor);
                }
                std::string url = page_url;
                url += '#';
                url += anchor;
                urls_[item.id] = std::move(url);
            }
        }
    }

    std::vector<SitePage> run() {
        std::vector<SitePage> pages;
        pages.push_back({"index.html", index()});
        pages.push_back({"all.html", all_page()});
        pages.push_back({"search-index.js", search_index()});
        pages.push_back({"search.js", std::string(search_script)});
        for (const auto& module : modules_) {
            pages.push_back({urls_[module.path], module_page(module)});
            for (const auto& item : module.items) {
                if (is_type(item.kind)) {
                    auto page = type_page(module, item.name);
                    pages.push_back({page, type_page_html(module, item, page)});
                }
            }
        }
        for (const auto& [file, text] : sources_) {
            if (used_files_.contains(file)) {
                const auto& page = source_pages_.at(file);
                pages.push_back({page, source_page(file, text, page)});
            }
        }
        return pages;
    }

  private:
    std::string package_, version_;
    std::vector<ModuleDoc> modules_;
    const SourceTexts& sources_;
    std::map<std::string, std::string, std::less<>> urls_;
    std::map<std::string, std::vector<std::string>, std::less<>> types_by_name_;
    std::set<std::string, std::less<>> type_ids_;
    std::map<std::string, bool, std::less<>> used_files_;
    std::map<std::string, std::string, std::less<>> source_pages_; // file -> page path
    std::set<std::string, std::less<>> taken_;                     // case-folded page paths
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>> anchors_; // page -> ids
    // Page -> heading ids earlier bodies on it took (D350); reset per page render (D352).
    mutable std::map<std::string, std::set<std::string, std::less<>>, std::less<>> headings_;

    // `dir + stem + ".html"`, with `-2`, `-3`, ... when the case-folded path is taken.
    std::string claim(std::string_view dir, const std::string& stem) {
        auto fold = [](std::string text) {
            for (auto& c : text) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return text;
        };
        // Stems come from JSON names: plain bytes only, `/` only in source stems (already safe),
        // so a crafted module / type name can never leave DIR (`..`, `\`, `:`, drive letters).
        std::string safe;
        for (char c : stem) {
            auto byte = static_cast<unsigned char>(c);
            bool keep = std::isalnum(byte) || c == '.' || c == '-' || c == '_' ||
                        (c == '/' && dir == "src/");
            safe += keep ? c : '_';
        }
        if (safe.empty() || safe.front() == '.') {
            safe.insert(safe.begin(), '_');
        }
        // `con` -> `_con` (each segment of a source stem too: `src/nul/x.cx`)
        for (size_t start = 0; start <= safe.size();) {
            size_t end = safe.find('/', start);
            end = end == std::string::npos ? safe.size() : end;
            if (windows_device(std::string_view(safe).substr(start, end - start))) {
                safe.insert(start, 1, '_');
                ++end;
            }
            start = end + 1;
        }
        std::string path = std::string(dir) + safe + ".html";
        for (int n = 2; taken_.contains(fold(path)); ++n) {
            path = std::string(dir) + safe + "-" + std::to_string(n) + ".html";
        }
        taken_.insert(fold(path));
        return path;
    }

    static const Item* find(const ModuleDoc& module, std::string_view name) {
        for (const auto& item : module.items) {
            if (item.name == name) {
                return &item;
            }
        }
        return nullptr;
    }
    static bool owned_by_type(const ModuleDoc& module, const Item& member) {
        const Item* owner = find(module, member.name.substr(0, member.name.find('.')));
        return owner && is_type(owner->kind);
    }
    std::string type_page(const ModuleDoc& module, std::string_view name) const {
        return urls_.at(module.path + "::" + std::string(name));
    }

    std::string anchor_of(std::string_view id) const {
        const auto& url = urls_.find(id)->second;
        return url.substr(url.find('#') + 1);
    }

    // Heading ids of a doc body that equal an item anchor on the same page become `doc-<id>`, so a
    // `## get` never shadows the item `get`. Links stay: `](#get)` names the item (the anchor the
    // page owns), `](#doc-get)` the heading.
    // D350: a heading id an earlier body on the same page already holds takes `-2`, `-3`, ...
    // D352: the page's taken ids reset when the page starts rendering (begin_page), so a page
    // renders the same however often or in whatever order pages render.
    std::string rename_headings(std::string html, std::string_view page_path) const {
        static const std::set<std::string, std::less<>> none;
        auto taken = anchors_.find(page_path);
        return dedupe_heading_ids(std::move(html), taken == anchors_.end() ? none : taken->second,
                                  headings_[std::string(page_path)]);
    }

    void begin_page(std::string_view page_path) const {
        headings_[std::string(page_path)].clear();
    }

    std::string href(std::string_view id, std::string_view page) const {
        auto found = urls_.find(id);
        return found == urls_.end() ? std::string() : up(page) + found->second;
    }

    std::string page(std::string_view title, std::string_view page_path, std::string_view module,
                     const std::string& body) const {
        std::string nav =
            "<a href=\"" + up(page_path) + "index.html\">" + escape(package_) + "</a>";
        if (!module.empty()) {
            nav += " :: <a href=\"" + href(module, page_path) + "\">" + escape(module) + "</a>";
        }
        const auto root = up(page_path);
        // Search box stays hidden unless search.js runs (the site works with JS off).
        nav += " <a class=\"all\" href=\"" + root +
               "all.html\">All items</a><input id=\"crux-search\" type=\"search\" "
               "placeholder=\"Search\" aria-label=\"Search\" hidden><ul id=\"crux-results\"></ul>";
        return "<!doctype html>\n<html lang=\"en\"><head><meta charset=\"utf-8\"><meta "
               "name=\"viewport\" content=\"width=device-width, initial-scale=1\"><title>" +
               escape(title) + " - " + escape(package_) + " docs</title><style>" +
               std::string(style) + "</style></head>\n<body><header>" + nav + "</header><main>\n" +
               body + "</main><script src=\"" + root + "search-index.js\"></script><script src=\"" +
               root + "search.js\" data-root=\"" + root + "\"></script></body></html>\n";
    }

    // Markdown body with `{@link}` mapped to `<a>` (crux-doc.md Step 5 note): links outside fences
    // and code spans (same rule as doc_links) become placeholders, render_markdown runs, then the
    // placeholders become anchors. A body the subset rejects falls back to escaped text (D325).
    std::string body(std::string_view text, const Block& block, std::string_view page_path) const {
        std::string source;
        std::vector<std::string> anchors, urls;
        // A marker the body cannot already contain, so literal text never turns into a link.
        std::string marker = "CRUXDOCLINK";
        while (text.find(marker) != std::string_view::npos) {
            marker += 'X';
        }
        bool fence = false, code = false;
        for (size_t line = 0; line <= text.size();) {
            size_t end = std::min(text.find('\n', line), text.size());
            std::string_view row = text.substr(line, end - line);
            auto first = row.find_first_not_of(" \t\r");
            std::string_view stripped = first == std::string_view::npos ? "" : row.substr(first);
            if (stripped.starts_with("```")) {
                fence = !fence;
                code = false;
            } else if (stripped.empty()) {
                code = false;
            }
            for (size_t at = 0; at < row.size();) {
                size_t open = row.find("{@link", at);
                bool live = !fence && !stripped.starts_with("```");
                if (open == std::string_view::npos || !live) {
                    for (char c : row.substr(at)) {
                        code = code != (live && c == '`');
                    }
                    source += row.substr(at);
                    break;
                }
                for (char c : row.substr(at, open - at)) {
                    code = code != (c == '`');
                }
                source += row.substr(at, open - at);
                size_t start = open + 6;
                size_t close = row.find('}', start);
                bool spaced = start < row.size() && (row[start] == ' ' || row[start] == '\t');
                if (code || close == std::string_view::npos || !spaced) {
                    source += "{@link";
                    at = start;
                    continue;
                }
                auto inner = row.substr(start, close - start);
                auto lead = inner.find_first_not_of(" \t");
                inner = lead == std::string_view::npos ? "" : inner.substr(lead);
                auto split = inner.find_first_of(" \t");
                std::string path(inner.substr(0, split));
                std::string label;
                if (split != std::string_view::npos) {
                    auto rest = inner.substr(split);
                    auto a = rest.find_first_not_of(" \t");
                    auto b = rest.find_last_not_of(" \t\r");
                    label =
                        a == std::string_view::npos ? "" : std::string(rest.substr(a, b - a + 1));
                }
                std::string target;
                for (const auto& link : block.links) {
                    if (link.path == path) {
                        target = link.target;
                        break;
                    }
                }
                auto url = href(target, page_path);
                std::string shown =
                    label.empty() ? "<code>" + escape(path) + "</code>" : escape(label);
                anchors.push_back(
                    url.empty() ? shown : "<a href=\"" + escape(url) + "\">" + shown + "</a>");
                urls.push_back(escape(url));
                if (source.ends_with("](")) {
                    source += '#'; // Markdown link target: `#...` passes the subset's rule
                }
                source += marker + std::to_string(anchors.size() - 1) + "Z";
                at = close + 1;
            }
            source += '\n';
            line = end + 1;
        }
        auto rendered = render_markdown(source);
        if (rendered.error) {
            return "<pre class=\"raw\">" + escape(text) + "</pre>\n";
        }
        // Swap markers back by context: in text -> the anchor; inside a tag (a Markdown link
        // target such as `[text]({@link Point})`) -> the bare URL, never markup in an attribute.
        const auto& html = rendered.html;
        std::string out;
        bool in_tag = false;
        for (size_t at = 0; at < html.size();) {
            if (html.compare(at, marker.size(), marker) == 0) {
                size_t digits = at + marker.size(), end = digits;
                while (end < html.size() && std::isdigit(static_cast<unsigned char>(html[end]))) {
                    ++end;
                }
                if (end > digits && end < html.size() && html[end] == 'Z') {
                    size_t i = std::stoul(html.substr(digits, end - digits));
                    if (i < anchors.size()) {
                        if (in_tag && out.ends_with('#')) {
                            out.pop_back();
                        }
                        out += !in_tag ? anchors[i] : urls[i].empty() ? "#" : urls[i];
                        at = end + 1;
                        continue;
                    }
                }
            }
            in_tag = html[at] == '<' ? true : html[at] == '>' ? false : in_tag;
            out += html[at++];
        }
        return rename_headings(std::move(out), page_path);
    }

    // One-paragraph text (tag text, summaries) without the `<p>` wrapper.
    std::string inline_text(std::string_view text, const Block& block,
                            std::string_view page_path) const {
        auto out = body(text, block, page_path);
        while (out.ends_with('\n')) {
            out.pop_back();
        }
        if (out.starts_with("<p>") && out.ends_with("</p>") &&
            out.find("<p>", 3) == std::string::npos) {
            out = out.substr(3, out.size() - 7);
        }
        return out;
    }

    std::string tags(const Block& block, std::string_view page_path) const {
        static const std::vector<std::pair<std::string_view, std::string_view>> sections = {
            {"param", "Parameters"}, {"returns", "Returns"}, {"fails", "Fails"},
            {"panics", "Panics"},    {"see", "See also"},    {"since", "Since"}};
        std::string out;
        for (const auto& [name, title] : sections) {
            std::string rows;
            for (const auto& tag : block.tags) {
                if (tag.name != name) {
                    continue;
                }
                if (name == "see") {
                    std::string target;
                    for (const auto& link : block.links) {
                        if (link.path == tag.argument && !link.target.empty()) {
                            target = href(link.target, page_path);
                        }
                    }
                    bool url = tag.argument.find("://") != std::string::npos;
                    std::string shown = "<code>" + escape(tag.argument) + "</code>";
                    if (url && (tag.argument.starts_with("http://") ||
                                tag.argument.starts_with("https://"))) {
                        target = tag.argument;
                    }
                    rows +=
                        "<li>" +
                        (target.empty() ? shown
                                        : "<a href=\"" + escape(target) + "\">" + shown + "</a>") +
                        (tag.text.empty() ? "" : " " + inline_text(tag.text, block, page_path)) +
                        "</li>";
                } else {
                    auto text = tag.argument.empty() ? tag.text
                                : tag.text.empty()   ? tag.argument
                                                     : tag.argument + " " + tag.text;
                    std::string lead = name == "param" || (name == "fails" && !tag.argument.empty())
                                           ? "<code>" + escape(tag.argument) + "</code> "
                                           : "";
                    std::string rest = lead.empty() ? text : tag.text;
                    rows += "<li>" + lead + inline_text(rest, block, page_path) + "</li>";
                }
            }
            if (!rows.empty()) {
                out += "<h4>" + std::string(title) + "</h4><ul>" + rows + "</ul>\n";
            }
        }
        return out;
    }

    static std::string badges(const Item& item) {
        std::string out = item.is_public ? "" : "<span class=\"badge\">private</span>";
        for (const auto& target : item.targets) {
            auto open = target.find("(\"");
            auto shown = open != std::string::npos && target.ends_with("\")")
                             ? target.substr(open + 2, target.size() - open - 4)
                             : target;
            out += "<span class=\"badge\">" + escape(shown) + "</span>";
        }
        for (const auto& tag : item.block.tags) {
            if (tag.name == "deprecated") {
                out += "<span class=\"badge deprecated\">deprecated</span>";
                break;
            }
        }
        return out;
    }

    // Signature with each known type name linked (same module first, else a unique name).
    std::string signature(const Item& item, std::string_view module,
                          std::string_view page_path) const {
        const auto& text = item.signature;
        std::string out;
        auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
        for (size_t at = 0; at < text.size();) {
            if (!word(text[at]) || std::isdigit(static_cast<unsigned char>(text[at]))) {
                out += escape(text.substr(at, 1));
                ++at;
                continue;
            }
            size_t end = at;
            while (end < text.size() &&
                   (word(text[end]) || (text.compare(end, 2, "::") == 0 && end + 2 < text.size() &&
                                        word(text[end + 2])))) {
                end += text.compare(end, 2, "::") == 0 ? 2 : 1;
            }
            auto token = text.substr(at, end - at);
            std::string id, local = std::string(module) + "::" + std::string(token);
            if (type_ids_.contains(local)) {
                id = local;
            } else if (type_ids_.contains(token)) {
                id = token;
            } else if (auto found = types_by_name_.find(token);
                       found != types_by_name_.end() && found->second.size() == 1) {
                id = found->second[0];
            }
            if (!id.empty() && id != item.id) {
                out += "<a href=\"" + escape(href(id, page_path)) + "\">" + escape(token) + "</a>";
            } else {
                out += escape(token);
            }
            at = end;
        }
        return out;
    }

    std::string source_link(const Item& item, std::string_view page_path) {
        if (!sources_.contains(item.file)) {
            return "";
        }
        auto source = source_pages_.find(item.file);
        if (source == source_pages_.end()) {
            return "";
        }
        used_files_[item.file] = true;
        return "<a class=\"src-link\" href=\"" + up(page_path) + escape(source->second) + "#L" +
               std::to_string(item.line) + "\">source</a>";
    }

    std::string detail(const Item& item, std::string_view anchor, std::string_view module,
                       std::string_view page_path) {
        return "<section class=\"item\" id=\"" + escape(anchor) + "\">" +
               source_link(item, page_path) + "<pre class=\"sig\"><code>" +
               signature(item, module, page_path) + "</code></pre>" + badges(item) +
               body(item.block.doc, item.block, page_path) + tags(item.block, page_path) +
               "</section>\n";
    }

    std::string table(const std::vector<const Item*>& items, std::string_view title,
                      std::string_view page_path) const {
        if (items.empty()) {
            return "";
        }
        std::string out = "<h2>" + std::string(title) + "</h2><table>";
        for (const auto* item : items) {
            auto name = item->name.substr(item->name.find('.') + 1);
            out += "<tr><td><a href=\"" + escape(href(item->id, page_path)) + "\"><code>" +
                   escape(name) + "</code></a>" + badges(*item) + "</td><td>" +
                   inline_text(item->block.summary, item->block, page_path) + "</td></tr>";
        }
        return out + "</table>\n";
    }

    struct Entry {
        std::string path, kind, summary;
    };
    // Every module + item, sorted by path (the JSON `index[]` order); summary = plain text
    // (plain_text: `{@link X}` -> X, code spans -> their text, emphasis marks dropped).
    std::vector<Entry> entries() const {
        std::vector<Entry> out;
        for (const auto& module : modules_) {
            out.push_back({module.path, "module", plain_text(module.block.summary)});
            for (const auto& item : module.items) {
                out.push_back({item.id, item.kind, plain_text(item.block.summary)});
            }
        }
        std::stable_sort(out.begin(), out.end(),
                         [](const Entry& a, const Entry& b) { return a.path < b.path; });
        return out;
    }

    std::string all_page() const {
        begin_page("all.html");
        std::string out = "<h1>All items</h1><table>";
        for (const auto& entry : entries()) {
            out += "<tr><td><a href=\"" + escape(href(entry.path, "all.html")) + "\"><code>" +
                   escape(entry.path) + "</code></a></td><td class=\"muted\">" +
                   escape(entry.kind) + "</td><td>" + escape(entry.summary) + "</td></tr>";
        }
        return page("All items", "all.html", "", out + "</table>\n");
    }

    // `[path, kind, summary, url]` rows (crux-doc.md "HTML site"); url relative to the root.
    // A path without a page is left out (an empty url would link to the site root).
    std::string search_index() const {
        std::string out = "window.CRUX_SEARCH = [\n";
        for (const auto& entry : entries()) {
            auto url = urls_.find(entry.path);
            if (url == urls_.end() || url->second.empty()) {
                continue;
            }
            out += "[" + json_string(entry.path) + "," + json_string(entry.kind) + "," +
                   json_string(entry.summary) + "," + json_string(url->second) + "],\n";
        }
        return out + "];\n";
    }

    std::string index() const {
        begin_page("index.html");
        std::string body_html =
            "<h1>" + escape(package_) +
            (version_.empty() ? "" : " <span class=\"muted\">" + escape(version_) + "</span>") +
            "</h1>\n";
        if (!modules_.empty()) {
            body_html += body(modules_[0].block.doc, modules_[0].block, "index.html");
        }
        body_html += "<h2>Modules</h2><table>";
        for (const auto& module : modules_) {
            body_html += "<tr><td><a href=\"" + escape(urls_.at(module.path)) + "\"><code>" +
                         escape(module.path) + "</code></a></td><td>" +
                         inline_text(module.block.summary, module.block, "index.html") +
                         "</td></tr>";
        }
        body_html += "</table>\n";
        return page(package_, "index.html", "", body_html);
    }

    std::string module_page(const ModuleDoc& module) {
        const auto& path = urls_.at(module.path);
        begin_page(path);
        std::string out = "<h1>module <code>" + escape(module.path) + "</code></h1>\n" +
                          body(module.block.doc, module.block, path) + tags(module.block, path);
        static const std::vector<std::pair<std::string_view, std::string_view>> kinds = {
            {"struct", "Structs"}, {"enum", "Enums"},      {"interface", "Interfaces"},
            {"fn", "Functions"},   {"const", "Constants"}, {"type", "Type aliases"},
            {"global", "Globals"}};
        for (const auto& [kind, title] : kinds) {
            std::vector<const Item*> rows;
            for (const auto& item : module.items) {
                if (item.kind == kind) {
                    rows.push_back(&item);
                }
            }
            out += table(rows, title, path);
        }
        for (const auto& item : module.items) {
            auto dot = item.name.find('.');
            if (dot == std::string::npos ? !is_type(item.kind)
                                         : !owned_by_type(module, item)) { // e.g. alias methods
                out += detail(item, anchor_of(item.id), module.path, path);
            }
        }
        return page("module " + module.path, path, "", out);
    }

    std::string type_page_html(const ModuleDoc& module, const Item& type, const std::string& path) {
        begin_page(path);
        std::string out = "<h1>" + escape(type.kind) + " <code>" + escape(type.id) + "</code>" +
                          badges(type) + "</h1>\n" + source_link(type, path) +
                          "<pre class=\"sig\"><code>" + signature(type, module.path, path) +
                          "</code></pre>" + body(type.block.doc, type.block, path) +
                          tags(type.block, path);
        std::vector<const Item*> fields, variants, methods;
        std::string prefix = type.name + ".";
        for (const auto& item : module.items) {
            if (item.name.starts_with(prefix)) {
                (item.kind == "field"     ? fields
                 : item.kind == "variant" ? variants
                                          : methods)
                    .push_back(&item);
            }
        }
        out += table(fields, "Fields", path) + table(variants, "Variants", path) +
               table(methods, "Methods", path);
        for (const auto* list : {&fields, &variants, &methods}) {
            for (const auto* item : *list) {
                out += detail(*item, anchor_of(item->id), module.path, path);
            }
        }
        return page(type.kind + " " + type.id, path, module.path, out);
    }

    std::string source_page(const std::string& file, std::string_view text,
                            const std::string& path) const {
        std::string out = "<h1><code>" + escape(file) + "</code></h1>\n<pre class=\"source\">";
        size_t number = 1;
        for (size_t line = 0; line <= text.size(); ++number) {
            size_t end = std::min(text.find('\n', line), text.size());
            if (line == text.size() && line != 0) {
                break;
            }
            auto row = text.substr(line, end - line);
            if (row.ends_with('\r')) {
                row.remove_suffix(1);
            }
            auto n = std::to_string(number);
            out += "<span id=\"L";
            out += n;
            out += "\"><a class=\"n\" href=\"#L";
            out += n;
            out += "\">";
            out += n;
            out += "</a>";
            out += escape(row);
            out += "</span>";
            line = end + 1;
        }
        return page(file, path, "", out + "</pre>\n");
    }
};

} // namespace

std::string dedupe_heading_ids(std::string html, const std::set<std::string, std::less<>>& items,
                               std::set<std::string, std::less<>>& used) {
    std::set<std::string, std::less<>> ids;
    for (size_t at = 0; (at = html.find("<h", at)) != std::string::npos; ++at) {
        if (at + 8 < html.size() && html.compare(at + 3, 5, " id=\"") == 0) {
            ids.insert(html.substr(at + 8, html.find('"', at + 8) - at - 8));
        }
    }
    std::set<std::string, std::less<>> finals;
    for (const auto& id : std::set<std::string, std::less<>>(ids)) {
        const bool item = items.contains(id);
        if (!item && !used.contains(id)) {
            finals.insert(id);
            continue;
        }
        const std::string base = item ? "doc-" + id : id;
        std::string fresh = base;
        for (int n = 2; ids.contains(fresh) || items.contains(fresh) || used.contains(fresh) ||
                        finals.contains(fresh);
             ++n) {
            fresh = base + "-" + std::to_string(n);
        }
        finals.insert(fresh);
        ids.insert(fresh);
        const std::string from = "id=\"" + id + "\"", to = "id=\"" + fresh + "\"";
        for (size_t at = 0; (at = html.find(from, at)) != std::string::npos; at += to.size()) {
            html.replace(at, from.size(), to);
        }
    }
    used.insert(finals.begin(), finals.end());
    return html;
}

std::string module_stem(std::string_view module_id) {
    std::string out;
    for (size_t at = 0; at < module_id.size(); ++at) {
        if (module_id.compare(at, 2, "::") == 0) {
            out += '.';
            ++at;
        } else {
            out += module_id[at];
        }
    }
    return out;
}

Site render_site(std::string_view doc_json, const SourceTexts& sources) {
    Site site;
    try {
        lsp::JsonLimits limits;
        limits.max_array = limits.max_nodes = size_t{1} << 26;
        limits.max_string = size_t{1} << 28;
        auto root = lsp::parse_json(doc_json, limits);
        std::string package = "docs", version;
        if (const auto* info = root.get("package"); info && info->string_at("name")) {
            package = *info->string_at("name");
        }
        if (const auto* info = root.get("package"); info && info->string_at("version")) {
            version = *info->string_at("version");
        }
        std::vector<ModuleDoc> modules;
        std::set<std::string, std::less<>> ids;
        if (const auto* list = root.get("modules"); list && list->is_array()) {
            for (const auto& entry : list->items()) {
                ModuleDoc module{str(entry, "path"), read_block(entry), {}};
                if (const auto* items = entry.get("items"); items && items->is_array()) {
                    for (const auto& value : items->items()) {
                        Item item{str(value, "id"),
                                  str(value, "kind"),
                                  str(value, "name"),
                                  str(value, "signature"),
                                  str(value, "file"),
                                  str(value, "visibility") == "pub",
                                  {},
                                  value.integer_at("line").value_or(0),
                                  read_block(value)};
                        if (const auto* targets = value.get("targets");
                            targets && targets->is_array()) {
                            for (const auto& target : targets->items()) {
                                if (target.is_string()) {
                                    item.targets.push_back(target.text());
                                }
                            }
                        }
                        // Type pages are keyed `module::Type`: any other id would leave the
                        // page unnamed, so the JSON is refused, never rendered half-way.
                        if (is_type(item.kind) && (item.name.find('.') != std::string::npos ||
                                                   item.id != module.path + "::" + item.name)) {
                            site.error = "malformed doc JSON: type id `" + item.id + "` is not `" +
                                         module.path + "::" + item.name + "`";
                            return site;
                        }
                        // Members are `module::Type.member`; ids are unique (a link target and a
                        // page url per id: the last of a duplicate would silently win).
                        if (item.name.find('.') != std::string::npos &&
                            item.id != module.path + "::" + item.name) {
                            site.error = "malformed doc JSON: member id `" + item.id +
                                         "` is not `" + module.path + "::" + item.name + "`";
                            return site;
                        }
                        if (!ids.insert(item.id).second) {
                            site.error = "malformed doc JSON: duplicate id `" + item.id + "`";
                            return site;
                        }
                        module.items.push_back(std::move(item));
                    }
                }
                modules.push_back(std::move(module));
            }
        }
        site.pages =
            Renderer(std::move(package), std::move(version), std::move(modules), sources).run();
    } catch (const lsp::JsonError& error) {
        site.error = std::string("malformed doc JSON: ") + error.what();
    }
    return site;
}

} // namespace crux::doc
