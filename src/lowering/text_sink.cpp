#include "lowering/sink.hpp"

#include <stdexcept>

namespace crux::lowering {
namespace {
// A parameter's type as the definition and every call print it: `T` or `T attrs`.
std::string param_text(const Callee& callee, size_t i) {
    auto out = callee.params[i].text();
    if (i < callee.param_attributes.size() && !callee.param_attributes[i].empty()) {
        out += ' ' + attributes_text(callee.param_attributes[i]);
    }
    return out;
}
std::string result_text(const Callee& callee) {
    return callee.result_attributes.empty()
               ? callee.result.text()
               : attributes_text(callee.result_attributes) + ' ' + callee.result.text();
}
} // namespace

std::string TextSink::finish() const {
    return "; Crux typed value lowering; runtime checks precede optimization\n" +
           (datalayout.empty() ? std::string()
                               : std::string("target datalayout = \"") + datalayout + "\"\n") +
           std::string("target triple = \"") + triple + "\"\n" + globals.str() +
           "\ndeclare void @crux_panic(ptr, ptr, i32, i32) noreturn\n" +
           "declare ptr @crux_allocate(i64, ptr, ptr, i32, i32)\n"
           "declare void @crux_deallocate(ptr, ptr)\n"
           "declare void @crux_note_drop(ptr)\n" +
           declarations.str() + "\n" + code.str();
}
std::string TextSink::take_code() {
    auto result = code.str();
    code.str("");
    return result;
}
const std::string& TextSink::spelling(Ref ref) const {
    if (!ref) {
        throw std::logic_error("internal error: IR type mismatch: use of a null IR value");
    }
    return *static_cast<const std::string*>(ref.p);
}
std::string TextSink::text(Ref ref) const {
    return spelling(ref);
}
Ref TextSink::make(std::string operand) {
    strings.push_back(std::move(operand));
    return Ref{&strings.back()};
}
Ref TextSink::named(const std::string& operand) {
    auto found = interned.find(operand);
    if (found == interned.end()) {
        found = interned.emplace(operand, make(operand)).first;
    }
    return found->second;
}
void TextSink::line(const std::string& instruction_text) {
    body << "  " << instruction_text << '\n';
}
void TextSink::frame_line(const std::string& instruction_text) {
    frame << "  " << instruction_text << '\n';
}
Ref TextSink::instruction(const std::string& instruction_text) {
    auto v = "%v" + std::to_string(temporary++);
    line(v + " = " + instruction_text);
    return make(std::move(v));
}

void TextSink::named_type(IrType named_struct, IrType struct_body) {
    declarations << named_struct.text() << " = type " << struct_body.text() << '\n';
}
Ref TextSink::global(const std::string& name, const std::string& linkage, IrType type,
                     const Init& init) {
    // ModuleBuilder::global checked the pair.
    globals << name << " = " << linkage << ' ' << type.text() << ' ' << init_spelling(init) << '\n';
    return named(name);
}
void TextSink::declare(const Callee& callee) {
    declarations << "declare " << callee.result.text() << " @" << callee.name << '('
                 << join(callee.params) << ")\n";
}
void TextSink::entry_point(const Callee& main) {
    const bool returns_status = main.result == types.i32();
    code << "define i32 @main() {\nentry:\n";
    if (returns_status) {
        code << "  %status = call i32 @" << main.name << "()\n  ret i32 %status\n";
    } else {
        code << "  call void @" << main.name << "()\n  ret i32 0\n";
    }
    code << "}\n";
}

void TextSink::define(const std::string& linkage, const Callee& callee,
                      const std::vector<Parameter>& parameters, const Attributes& attributes) {
    code << "define " << linkage << ' ' << result_text(callee) << " @" << callee.name << '(';
    const char* separator = "";
    if (callee.sret) {
        code << "ptr noalias sret(" << callee.sret.text() << ") %ret";
        separator = ", ";
    }
    for (size_t i = 0; i < parameters.size(); ++i) {
        code << separator << param_text(callee, i) << ' ';
        if (!parameters[i].attributes.empty()) {
            code << attributes_text(parameters[i].attributes) << ' ';
        }
        code << parameters[i].name;
        separator = ", ";
    }
    code << ')';
    if (!attributes.empty()) {
        code << ' ' << attributes_text(attributes);
    }
    code << " {\n";
}
void TextSink::open(const std::string&, IrType) {
    code << "entry:\n";
    temporary = 0;
}
void TextSink::close() {
    code << frame.str() << body.str() << "}\n\n";
    frame.str("");
    body.str("");
}
void TextSink::begin(const std::string& label) {
    body << label << ":\n";
}
Ref TextSink::parameter(const std::string& name) {
    return named(name);
}
Ref TextSink::frame_alloca(const std::string& slot, IrType type) {
    frame_line(slot + " = alloca " + type.text());
    return named(slot);
}
void TextSink::frame_store(Ref value, IrType type, Ref dest) {
    frame_line("store " + type.text() + " " + spelling(value) + ", ptr " + spelling(dest));
}

Ref TextSink::integer(IrType, const std::string& digits) {
    return named(digits);
}
Ref TextSink::floating(IrType, const std::string& bits) {
    return named(bits);
}
Ref TextSink::poison(IrType) {
    return named("poison");
}
Ref TextSink::boolean(bool value) {
    return named(value ? "true" : "false");
}
std::optional<bool> TextSink::known_bool(Ref value) const {
    const auto& operand = spelling(value);
    if (operand == "true" || operand == "1") {
        return true;
    }
    if (operand == "false" || operand == "0") {
        return false;
    }
    return std::nullopt;
}

Ref TextSink::load(IrType type, Ref from) {
    return instruction("load " + type.text() + ", ptr " + spelling(from));
}
void TextSink::store(IrType type, Ref value, Ref dest) {
    line("store " + type.text() + " " + spelling(value) + ", ptr " + spelling(dest));
}
Ref TextSink::gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices,
                  bool inbounds) {
    auto instruction_text = std::string("getelementptr ") + (inbounds ? "inbounds " : "") +
                            source.text() + ", ptr " + spelling(base);
    for (const auto& [type, index] : indices) {
        instruction_text += ", " + type.text() + " " + spelling(index);
    }
    return instruction(instruction_text);
}
Ref TextSink::icmp(Pred pred, IrType type, Ref a, Ref b) {
    return instruction(std::string("icmp ") + lowering::text(pred) + " " + type.text() + " " +
                       spelling(a) + ", " + spelling(b));
}
Ref TextSink::fcmp(FPred pred, IrType type, Ref a, Ref b) {
    return instruction(std::string("fcmp ") + lowering::text(pred) + " " + type.text() + " " +
                       spelling(a) + ", " + spelling(b));
}
Ref TextSink::binary(BinOp op, IrType type, Ref a, Ref b) {
    return instruction(std::string(lowering::text(op)) + " " + type.text() + " " + spelling(a) +
                       ", " + spelling(b));
}
Ref TextSink::fneg(IrType type, Ref a) {
    return instruction("fneg " + type.text() + " " + spelling(a));
}
Ref TextSink::cast(CastOp op, IrType from, Ref value, IrType to) {
    return instruction(std::string(lowering::text(op)) + " " + from.text() + " " + spelling(value) +
                       " to " + to.text());
}
Ref TextSink::extract(IrType aggregate, Ref value, const std::vector<size_t>& path) {
    auto instruction_text = "extractvalue " + aggregate.text() + " " + spelling(value);
    for (auto index : path) {
        instruction_text += ", " + std::to_string(index);
    }
    return instruction(instruction_text);
}
Ref TextSink::insert(IrType aggregate, Ref value, IrType element_type, Ref element, size_t index) {
    return instruction("insertvalue " + aggregate.text() + " " + spelling(value) + ", " +
                       element_type.text() + " " + spelling(element) + ", " +
                       std::to_string(index));
}
Ref TextSink::phi(IrType type, const std::vector<std::pair<Ref, std::string>>& incoming) {
    std::string instruction_text = "phi " + type.text();
    for (size_t i = 0; i < incoming.size(); ++i) {
        instruction_text += i ? ", [ " : " [ ";
        instruction_text += spelling(incoming[i].first);
        instruction_text += ", %";
        instruction_text += incoming[i].second;
        instruction_text += " ]";
    }
    return instruction(instruction_text);
}
Ref TextSink::call(const Callee& callee, const std::vector<Ref>& arguments, Ref sret) {
    std::string args;
    if (callee.sret) {
        args = "ptr noalias sret(" + callee.sret.text() + ") " + spelling(sret);
    }
    for (size_t i = 0; i < arguments.size(); ++i) {
        args.append(args.empty() ? "" : ", ")
            .append(param_text(callee, i))
            .append(" ")
            .append(spelling(arguments[i]));
    }
    auto instruction_text = "call " + result_text(callee) + " @" + callee.name + "(" + args + ")";
    if (callee.result == types.void_type()) {
        line(instruction_text);
        return {};
    }
    return instruction(instruction_text);
}

void TextSink::br(const std::string& target) {
    line("br label %" + target);
}
void TextSink::cond_br(Ref condition, const std::string& yes, const std::string& no) {
    line("br i1 " + spelling(condition) + ", label %" + yes + ", label %" + no);
}
void TextSink::switch_(IrType type, Ref value, const std::string& otherwise,
                       const std::vector<std::pair<Ref, std::string>>& cases) {
    std::string instruction_text =
        "switch " + type.text() + " " + spelling(value) + ", label %" + otherwise + " [";
    for (const auto& [match, target] : cases) {
        instruction_text += " " + type.text() + " " + spelling(match) + ", label %" + target;
    }
    line(instruction_text + " ]");
}
void TextSink::ret(IrType type, Ref value) {
    line("ret " + type.text() + " " + spelling(value));
}
void TextSink::ret_void() {
    line("ret void");
}
void TextSink::unreachable() {
    line("unreachable");
}
} // namespace crux::lowering
