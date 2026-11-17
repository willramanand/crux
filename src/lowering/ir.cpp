#include "lowering/backend.hpp"

#include <algorithm>
#include <iomanip>

namespace coval::lowering {
std::string number(Wide n) {
    if (n == 0) {
        return "0";
    }
    bool negative = n < 0;
    if (negative) {
        n = -n;
    }
    std::string out;
    while (n) {
        out += static_cast<char>('0' + n % 10);
        n /= 10;
    }
    if (negative) {
        out += '-';
    }
    std::reverse(out.begin(), out.end());
    return out;
}
std::string slot(int id) {
    return "%s" + std::to_string(id);
}
std::string llvm_bytes(const std::string& bytes) {
    std::ostringstream out;
    for (char raw : bytes) {
        out << '\\' << std::hex << std::setw(2) << std::setfill('0')
            << static_cast<unsigned>(static_cast<unsigned char>(raw));
    }
    out << "\\00";
    return out.str();
}
std::string Frame::slot(const std::string& name, const std::string& type) {
    if (names.insert(name).second) {
        line(name + " = alloca " + type);
    }
    return name;
}
std::string Frame::flag(const std::string& name) {
    if (names.insert(name).second) {
        line(name + " = alloca i1");
        line("store i1 false, ptr " + name);
    }
    return name;
}
void Frame::line(const std::string& text_line) {
    text << "  " << text_line << '\n';
}
std::string Frame::take() {
    auto out = text.str();
    text.str("");
    names.clear();
    return out;
}
void Backend::open_function() {
    code << "entry:\n";
    current = "entry";
    ended = false;
}
void Backend::close_function() {
    code << frame.take() << instructions.str() << "}\n\n";
    instructions.str("");
}
std::string Backend::temp() {
    return "%v" + std::to_string(temporary++);
}
std::string Backend::label() {
    return "b" + std::to_string(label_id++);
}
void Backend::line(const std::string& text) {
    instructions << "  " << text << '\n';
}
void Backend::begin(const std::string& name) {
    instructions << name << ":\n";
    current = name;
    ended = false;
}
void Backend::jump(const std::string& target) {
    if (!ended) {
        line("br label %" + target);
        ended = true;
    }
}
std::string Backend::instruction(const std::string& text) {
    auto v = temp();
    line(v + " = " + text);
    return v;
}
void Backend::guard(const std::string& failure, const std::string& category, Span span) {
    auto fail = label(), ok = label();
    auto [ln, col] = source->position(span.start);
    std::string message = category + ": runtime safety check failed",
                name = "@.msg" + std::to_string(message_id++);
    globals << name << " = private unnamed_addr constant [" << message.size() + 1 << " x i8] c\""
            << llvm_bytes(message) << "\"\n";
    line("br i1 " + failure + ", label %" + fail + ", label %" + ok);
    begin(fail);
    line("call void @coval_panic(ptr " + name + ", ptr " + source_global + ", i32 " +
         std::to_string(ln) + ", i32 " + std::to_string(col) + ")");
    line("unreachable");
    begin(ok);
}
std::string size_of(const Type& t) {
    return "ptrtoint (ptr getelementptr (" + ty(t) + ", ptr null, i32 1) to i64)";
}
void Backend::copy(const std::string& dest, const std::string& from, const Type& type) {
    if (intrinsics.insert("llvm.memcpy.p0.p0.i64").second) {
        declarations << "declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)\n";
    }
    line("call void @llvm.memcpy.p0.p0.i64(ptr " + dest + ", ptr " + from + ", i64 " +
         size_of(type) + ", i1 false)");
}
// Copies one value of `type` between two slots, whichever representation it has.
void Backend::transfer(const std::string& dest, const std::string& from, const Type& type) {
    if (memory(type)) {
        copy(dest, from, type);
    } else {
        auto value = instruction("load " + ty(type) + ", ptr " + from);
        line("store " + ty(type) + " " + value + ", ptr " + dest);
    }
}
// Pointer to field `index` of the aggregate at `base`, then to `inner` within it if given.
std::string Backend::member(const Type& type, const std::string& base, size_t index,
                            std::optional<size_t> inner) {
    auto text =
        "getelementptr " + ty(type) + ", ptr " + base + ", i32 0, i32 " + std::to_string(index);
    if (inner) {
        text += ", i32 " + std::to_string(*inner);
    }
    return instruction(text);
}
void Backend::zero(const std::string& dest, const Type& type) {
    if (intrinsics.insert("llvm.memset.p0.i64").second) {
        declarations << "declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)\n";
    }
    line("call void @llvm.memset.p0.i64(ptr " + dest + ", i8 0, i64 " + size_of(type) +
         ", i1 false)");
}
// An entry-block slot for an rvalue that has no owned temporary: a spare slot of the same type
// when one is free, so -O0 frames do not grow with every call site.
std::string Backend::spare_slot(const std::string& type_text) {
    auto& spare = spare_scratch[type_text];
    if (spare.empty()) {
        return frame.slot("%agg" + std::to_string(scratch_id++), type_text);
    }
    auto slot = spare.back();
    spare.pop_back();
    return slot;
}
std::string Backend::scratch(const Type& type) {
    auto type_text = ty(type);
    auto slot = spare_slot(type_text);
    taken_scratch.emplace_back(std::move(type_text), slot);
    return slot;
}
void Backend::release_scratch(size_t mark) {
    for (size_t i = mark; i < taken_scratch.size(); ++i) {
        spare_scratch[taken_scratch[i].first].push_back(std::move(taken_scratch[i].second));
    }
    taken_scratch.resize(mark);
}
std::string Backend::statement_slot(const Type& type) {
    auto type_text = ty(type);
    auto slot = spare_slot(type_text);
    statement_slots.emplace_back(std::move(type_text), slot);
    return slot;
}
void Backend::release_statement_slots(size_t mark) {
    for (size_t i = mark; i < statement_slots.size(); ++i) {
        const auto& slot = statement_slots[i].second;
        // Every drop that reads the slot must already be emitted on every path out.
        auto holds = [&](const ResourceSlot& resource) { return resource.pointer == slot; };
        bool held = std::any_of(pending_temporaries.begin(), pending_temporaries.end(), holds);
        for (const auto& scope : scopes) {
            for (const auto& action : scope) {
                held = held || (!action.deferred && holds(action.resource));
            }
        }
        if (held) {
            throw std::logic_error("internal error: statement slot released with a pending drop");
        }
        spare_scratch[statement_slots[i].first].push_back(slot);
    }
    statement_slots.resize(mark);
}
std::string Backend::place(int symbol) const {
    auto found = pooled_places.find(symbol);
    return found == pooled_places.end() ? slot(symbol) : found->second;
}
} // namespace coval::lowering
