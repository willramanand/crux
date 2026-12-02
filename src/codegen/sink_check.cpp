#include "codegen/sink_check.hpp"

#include "codegen/llvm_sink.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <sstream>
#include <utility>
#include <vector>

namespace crux {
namespace {
std::string take_message(const LlvmApi& api, char* message) {
    std::string text = message ? message : "unknown LLVM error";
    if (message) {
        api.LLVMDisposeMessage(message);
    }
    return text;
}
// Runs instsimplify on `module` and prints it; "" + `error` on a pass failure.
std::string simplified_text(const LlvmApi& api, LLVMModuleRef module, std::string& error) {
    auto* options = api.LLVMCreatePassBuilderOptions();
    // A null target machine is fine for instsimplify (PassBuilderBindings.cpp).
    if (auto* failure = api.LLVMRunPasses(module, "instsimplify", nullptr, options)) {
        auto* message = api.LLVMGetErrorMessage(failure);
        error = message ? message : "instsimplify failed";
        api.LLVMDisposeErrorMessage(message);
    }
    api.LLVMDisposePassBuilderOptions(options);
    return take_message(api, api.LLVMPrintModuleToString(module));
}
// `line` with every `#N` or `!N` outside a quoted string replaced by its body.
std::string inline_groups(const std::string& line,
                          const std::map<std::string, std::string>& groups) {
    std::string out;
    bool quoted = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '"') {
            quoted = !quoted;
        }
        if (!quoted && (c == '#' || c == '!') && i + 1 < line.size() &&
            std::isdigit(static_cast<unsigned char>(line[i + 1]))) {
            size_t end = i + 1;
            while (end < line.size() && std::isdigit(static_cast<unsigned char>(line[end]))) {
                ++end;
            }
            auto found = groups.find(line.substr(i, end - i));
            if (found != groups.end()) {
                out += found->second;
                i = end - 1;
                continue;
            }
        }
        out += c;
    }
    return out;
}
// The key an entity sorts and reports under: `@name` of a function or global, `%name` of a
// type, else the line itself.
std::string entity_key(const std::string& first) {
    if (first.rfind("define ", 0) == 0 || first.rfind("declare ", 0) == 0) {
        const auto at = first.find('@');
        const auto open = first.find('(', at);
        if (at != std::string::npos && open != std::string::npos) {
            return first.substr(at, open - at);
        }
    }
    if (!first.empty() && (first[0] == '@' || first[0] == '%')) {
        const auto equals = first.find(" = ");
        if (equals != std::string::npos) {
            return first.substr(0, equals);
        }
    }
    return first;
}
// Byte size of a GEP element type spelled `name`, 0 when the fold does not know it: `iN`
// (N a multiple of 8, a power-of-two byte count: alloc size = store size), `half` / `float` /
// `double`. Other types (`ptr`, structs, arrays) stay unfolded (target-dependent sizes).
uint64_t null_gep_element_size(const std::string& name) {
    if (name == "half") {
        return 2;
    }
    if (name == "float") {
        return 4;
    }
    if (name == "double") {
        return 8;
    }
    if (name.size() < 2 || name[0] != 'i' || !std::all_of(name.begin() + 1, name.end(), [](char c) {
            return std::isdigit(static_cast<unsigned char>(c)) != 0;
        })) {
        return 0;
    }
    const auto bits = std::stoull(name.substr(1));
    const auto bytes = bits / 8;
    return bits % 8 == 0 && bytes <= 16 && (bytes & (bytes - 1)) == 0 ? bytes : 0;
}
// The built module keeps the IRBuilder's DataLayout-free fold of a GEP from null
// (`getelementptr [inbounds] (T, ptr null, i64 N)`, memory::without_provenance of a constant
// and offsets of it); the parsed text's instruction folds with the DataLayout to
// `inttoptr (i64 N*size(T) to ptr)`. Same value: spell both the second way (h2-6d; wider and
// inbounds forms h2-3b-leftovers).
void fold_null_byte_gep(std::string& line) {
    static const std::string head = "getelementptr ", inbounds = "inbounds ",
                             base = ", ptr null, i64 ";
    for (auto at = line.find(head); at != std::string::npos; at = line.find(head, at)) {
        auto open = at + head.size();
        if (line.compare(open, inbounds.size(), inbounds) == 0) {
            open += inbounds.size();
        }
        const auto comma = line.find(base, open);
        if (open >= line.size() || line[open] != '(' || comma == std::string::npos) {
            at = open;
            continue;
        }
        const auto size = null_gep_element_size(line.substr(open + 1, comma - open - 1));
        const auto digits = comma + base.size();
        const bool negative = digits < line.size() && line[digits] == '-';
        auto end = digits + (negative ? 1 : 0);
        while (end < line.size() && std::isdigit(static_cast<unsigned char>(line[end])) != 0) {
            ++end;
        }
        // An offset past i64 is left alone (no wrap arithmetic here).
        const auto first = digits + (negative ? 1 : 0);
        const auto magnitude = line.substr(first, end - first);
        if (size == 0 || magnitude.empty() || magnitude.size() > 18 || end >= line.size() ||
            line[end] != ')' || std::stoull(magnitude) > static_cast<uint64_t>(INT64_MAX) / size) {
            at = open;
            continue;
        }
        const auto offset = static_cast<int64_t>(std::stoull(magnitude) * size);
        const auto folded =
            "inttoptr (i64 " + std::to_string(negative ? -offset : offset) + " to ptr)";
        line.replace(at, end + 1 - at, folded);
        at += folded.size();
    }
}
using Entities = std::vector<std::pair<std::string, std::vector<std::string>>>;
Entities entities(const std::string& printed) {
    std::istringstream lines(printed);
    std::string line;
    std::map<std::string, std::string> groups;
    std::vector<std::vector<std::string>> raw;
    bool in_function = false;
    while (std::getline(lines, line)) {
        if (in_function) {
            raw.back().push_back(line);
            in_function = line != "}";
            continue;
        }
        // `!N = ...`: metadata definitions (branch_weights, etc.) inlined into instructions;
        // other `!` lines (named metadata like `!llvm.module.flags`) are skipped (D75).
        if (line.size() > 1 && line[0] == '!' &&
            std::isdigit(static_cast<unsigned char>(line[1]))) {
            if (const auto equals = line.find(" = "); equals != std::string::npos) {
                groups[line.substr(0, equals)] = line.substr(equals + 3);
            }
            continue;
        }
        if (line.empty() || line[0] == ';' || line[0] == '!' ||
            line.rfind("source_filename", 0) == 0) {
            continue;
        }
        if (line.rfind("attributes #", 0) == 0) {
            const auto equals = line.find(" = ");
            groups[line.substr(11, equals - 11)] = line.substr(equals + 3);
            continue;
        }
        raw.push_back({line});
        in_function = line.rfind("define ", 0) == 0 && line.back() == '{';
    }
    Entities out;
    out.reserve(raw.size());
    for (auto& entity : raw) {
        for (auto& entity_line : entity) {
            entity_line = inline_groups(entity_line, groups);
            fold_null_byte_gep(entity_line);
        }
        // Comments inside a body (a label's `; preds = ...` follows use-list order, which a
        // parsed and a built module need not share) are not IR.
        std::erase_if(entity, [](const std::string& body_line) {
            const auto first = body_line.find_first_not_of(' ');
            return first == std::string::npos || body_line[first] == ';';
        });
        for (auto& entity_line : entity) {
            const auto preds = entity_line.find("; preds = ");
            if (!entity_line.empty() && entity_line[0] != ' ' && preds != std::string::npos) {
                entity_line.erase(entity_line.find_last_not_of(' ', preds - 1) + 1);
            }
        }
        out.emplace_back(entity_key(entity.front()), std::move(entity));
    }
    std::sort(out.begin(), out.end());
    return out;
}
std::string mismatch(const std::string& key, const std::vector<std::string>* text,
                     const std::vector<std::string>* llvm) {
    size_t i = 0;
    while (text && llvm && i < text->size() && i < llvm->size() && (*text)[i] == (*llvm)[i]) {
        ++i;
    }
    const auto line = [i](const std::vector<std::string>* side) -> std::string {
        return side && i < side->size() ? (*side)[i] : std::string("<none>");
    };
    return "mismatch in " + key + ": text '" + line(text) + "' vs llvm '" + line(llvm) + "'";
}
} // namespace

std::string sink_mismatch(const LlvmApi& api, const std::string& text, LLVMModuleRef built) {
    // Text side: its own context (W5), names kept (LLParser refuses a discard-names context).
    auto* context = api.LLVMContextCreate();
    auto* buffer =
        api.LLVMCreateMemoryBufferWithMemoryRangeCopy(text.data(), text.size(), "text sink");
    LLVMModuleRef parsed = nullptr;
    char* message = nullptr;
    // Takes ownership of the buffer, success or not.
    if (api.LLVMParseIRInContext(context, buffer, &parsed, &message)) {
        auto error = take_message(api, message);
        api.LLVMContextDispose(context);
        return "text sink module does not parse: " + error;
    }
    std::string error;
    const auto text_printed = simplified_text(api, parsed, error);
    api.LLVMDisposeModule(parsed);
    api.LLVMContextDispose(context);
    auto* clone = api.LLVMCloneModule(built);
    const auto llvm_printed = simplified_text(api, clone, error);
    api.LLVMDisposeModule(clone);
    if (!error.empty()) {
        return "instsimplify failed: " + error;
    }
    const auto text_entities = entities(text_printed);
    const auto llvm_entities = entities(llvm_printed);
    size_t t = 0, l = 0;
    while (t < text_entities.size() || l < llvm_entities.size()) {
        const auto* a = t < text_entities.size() ? &text_entities[t] : nullptr;
        const auto* b = l < llvm_entities.size() ? &llvm_entities[l] : nullptr;
        if (a && b && *a == *b) {
            ++t;
            ++l;
            continue;
        }
        if (a && b && a->first == b->first) {
            return mismatch(a->first, &a->second, &b->second);
        }
        if (a && (!b || a->first < b->first)) {
            return mismatch(a->first, &a->second, nullptr);
        }
        return mismatch(b->first, nullptr, &b->second);
    }
    return "";
}

std::string check_sinks(const Program& program, const Partition& partition, size_t cgu,
                        const LoweringOptions& options, const std::string& text) {
    const auto& api = llvm_api();
    // Module before context, on every path (a throw from lowering included: the LlvmSink inside
    // lower_to_llvm disposes its own module first).
    class Owned {
      public:
        explicit Owned(const LlvmApi& llvm) : api(&llvm), context(llvm.LLVMContextCreate()) {}
        ~Owned() {
            if (module) {
                api->LLVMDisposeModule(module);
            }
            api->LLVMContextDispose(context);
        }
        Owned(const Owned&) = delete;
        Owned& operator=(const Owned&) = delete;
        const LlvmApi* api;
        LLVMContextRef context;
        LLVMModuleRef module = nullptr;
    };
    Owned owned(api);
    owned.module = lower_to_llvm(program, partition, cgu, options, owned.context, true);
    if (options.debug != LoweringOptions::Debug::None) {
        // D75: TextSink prints no metadata; compare the instructions without it.
        api.LLVMStripModuleDebugInfo(owned.module);
    }
    return sink_mismatch(api, text, owned.module);
}

std::string known_sink_difference(const std::string& mismatch) {
    const std::string split = "' vs llvm '", folded = "(i8, ptr @";
    const auto at = mismatch.find(split);
    if (at == std::string::npos) {
        return "";
    }
    const auto text = mismatch.substr(0, at), llvm = mismatch.substr(at + split.size());
    const auto base = text.find(folded);
    if (text.find("getelementptr") == std::string::npos || base == std::string::npos ||
        llvm.find("getelementptr") == std::string::npos) {
        return "";
    }
    const auto name_start = base + folded.size() - 1;
    const auto name_end = text.find(',', name_start);
    if (name_end == std::string::npos) {
        return "";
    }
    // The same global on the built side, as a whole name (`@g` is not `@g2`).
    const auto global = text.substr(name_start, name_end - name_start);
    for (auto use = llvm.find(global); use != std::string::npos; use = llvm.find(global, use + 1)) {
        const auto after = use + global.size();
        if (after == llvm.size() ||
            (std::isalnum(static_cast<unsigned char>(llvm[after])) == 0 && llvm[after] != '_' &&
             llvm[after] != '.' && llvm[after] != '$')) {
            return "W1b (constant GEP on a global)";
        }
    }
    return "";
}
} // namespace crux
