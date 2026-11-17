#include "lowering/backend.hpp"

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
} // namespace coval::lowering
