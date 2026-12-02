#include "lowering/sink.hpp"

#include <algorithm>
#include <cctype>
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
// H6.1: the calling convention keyword (`x86_64_sysvcc `, ..) printed before the result in a
// `define`, `declare` and `call`, or nothing for the C default.
std::string conv_text(const Callee& callee) {
    switch (callee.call_conv) {
    case 0:
        return {};
    case 78:
        return "x86_64_sysvcc ";
    case 79:
        return "win64cc ";
    case 80:
        return "x86_vectorcallcc ";
    default:
        return "cc " + std::to_string(callee.call_conv) + ' ';
    }
}
std::string result_text(const Callee& callee) {
    return conv_text(callee) +
           (callee.result_attributes.empty()
                ? callee.result.text()
                : attributes_text(callee.result_attributes) + ' ' + callee.result.text());
}
std::string sret_text(const Callee& callee) {
    std::string out = "ptr noalias sret(" + callee.sret.text() + ')';
    if (!callee.sret_attributes.empty()) {
        out += ' ' + attributes_text(callee.sret_attributes);
    }
    return out;
}
// `@name`, or `@"name"` when the name needs quoting (llvm_name).
std::string function_name(const std::string& name) {
    return llvm_name('@', name);
}
} // namespace

std::string TextSink::finish() const {
    std::string out =
        "; Crux typed value lowering; runtime checks precede optimization\n" +
        (datalayout.empty() ? std::string()
                            : std::string("target datalayout = \"") + datalayout + "\"\n") +
        std::string("target triple = \"") + triple + "\"\n" + type_defs.str() + globals.str() +
        "\ndeclare void @crux_panic(ptr, ptr, i32, i32) cold nounwind noreturn\n" +
        "declare ptr @crux_allocate(i64, i64, ptr, ptr, i32, i32)\n"
        "declare void @crux_deallocate(ptr, i64, i64, ptr)\n"
        "declare void @crux_note_drop(ptr)\n" +
        declarations.str() + "\n" + code.str();
    for (size_t i = 0; i < branch_weights.size(); ++i) {
        out += "!" + std::to_string(i) + " = !{!\"branch_weights\", i32 " +
               std::to_string(branch_weights[i].first) + ", i32 " +
               std::to_string(branch_weights[i].second) + "}\n";
    }
    return out;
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
    type_defs << named_struct.text() << " = type " << struct_body.text() << '\n';
}
Ref TextSink::global(const std::string& name, const std::string& linkage, IrType type,
                     const Init& init) {
    // ModuleBuilder::global checked the pair.
    globals << name << " = " << linkage << ' ' << type.text() << ' ' << init_spelling(init) << '\n';
    return named(name);
}
Ref TextSink::external_global(const std::string& name, IrType type, bool dllimport) {
    globals << name << (dllimport ? " = external dllimport global " : " = external global ")
            << type.text() << '\n';
    return named(name);
}
Ref TextSink::static_storage(const std::string& name, IrType type, const Init* init, bool writable,
                             uint64_t align, ThreadLocal tls) {
    const char* model = tls == ThreadLocal::local_exec        ? "thread_local(localexec) "
                        : tls == ThreadLocal::general_dynamic ? "thread_local "
                                                              : "";
    if (init) {
        globals << name << " = hidden " << model << (writable ? "global " : "constant ")
                << type.text() << ' ' << init_spelling(*init);
    } else {
        globals << name << " = external hidden " << model << "global " << type.text();
    }
    globals << ", align " << align << '\n';
    return named(name);
}
void TextSink::declare(const Callee& callee) {
    declarations << "declare " << callee.result.text() << ' ' << function_name(symbol_of(callee))
                 << '(' << join(callee.params) << ")\n";
}
void TextSink::declare_external(const Callee& callee) {
    declarations << (callee.foreign ? "declare " : "declare hidden ") << result_text(callee) << ' '
                 << function_name(symbol_of(callee)) << '(';
    const char* separator = "";
    if (callee.sret) {
        declarations << sret_text(callee);
        separator = ", ";
    }
    const size_t count = callee.variadic ? callee.fixed : callee.params.size();
    for (size_t i = 0; i < count; ++i) {
        declarations << separator << param_text(callee, i);
        separator = ", ";
    }
    declarations << (callee.variadic ? std::string(separator) + "...)\n" : ")\n");
}
namespace {
// ` <attributes>` after a header, or nothing.
std::string spaced(const Attributes& attributes) {
    return attributes.empty() ? std::string() : ' ' + attributes_text(attributes);
}
} // namespace
void TextSink::entry_point(const Callee& main, const Attributes& attributes,
                           const StartupHooks& hooks) {
    const bool returns_status = main.result == types.i32();
    code << (hooks.takes_arguments() ? "define i32 @main(i32 %argc, ptr %argv)"
                                     : "define i32 @main()")
         << spaced(attributes) << " {\nentry:\n";
    if (hooks.args) {
        declarations << "declare void @crux_rt_set_args(i32, ptr)\n";
        code << "  call void @crux_rt_set_args(i32 %argc, ptr %argv)\n";
    }
    if (hooks.ignore_sigpipe) {
        declarations << "declare void @crux_rt_ignore_sigpipe()\n";
        code << "  call void @crux_rt_ignore_sigpipe()\n";
    }
    if (hooks.main_thread) {
        declarations << "declare void @crux_rt_record_main_thread()\n";
        code << "  call void @crux_rt_record_main_thread()\n";
    }
    if (hooks.executable) {
        declarations << "declare void @crux_rt_mark_executable()\n";
        code << "  call void @crux_rt_mark_executable()\n";
    }
    if (!hooks.panic_hook.empty()) {
        const std::string hook_sym = function_name(hooks.panic_hook);
        declarations << "declare void @crux_rt_set_panic_hook(ptr)\n";
        if (hooks.panic_hook_external) {
            declarations << "declare void " << hook_sym << "(ptr)\n";
        }
        code << "  call void @crux_rt_set_panic_hook(ptr " << hook_sym << ")\n";
    }
    if (returns_status) {
        code << "  %status = call i32 " << function_name(main.name) << "()\n  ret i32 %status\n";
    } else if (main.result->kind == IrTypeNode::Int) {
        // SO.2 (D-B4): any integer status, converted to the C `int` exit code.
        const auto bits = main.result->bits;
        const char* convert = bits > 32 ? "trunc" : hooks.signed_status ? "sext" : "zext";
        code << "  %result = call " << main.result.text() << ' ' << function_name(main.name)
             << "()\n  %status = " << convert << ' ' << main.result.text()
             << " %result to i32\n  ret i32 %status\n";
    } else {
        code << "  call void " << function_name(main.name) << "()\n  ret i32 0\n";
    }
    code << "}\n";
}
void TextSink::test_entry_point(const std::vector<Callee>& tests, const std::string& list,
                                const Attributes& attributes) {
    const auto count = std::to_string(tests.size());
    globals << "@.test.table = private unnamed_addr constant [" << count << " x ptr] ";
    if (tests.empty()) {
        globals << "zeroinitializer";
    }
    for (size_t i = 0; i < tests.size(); ++i) {
        globals << (i ? ", " : "[") << "ptr " << function_name(tests[i].name);
    }
    globals << (tests.empty() ? "\n" : "]\n");
    global("@.test.list", "private unnamed_addr constant", types.array(list.size() + 1, types.i8()),
           Init::bytes(list));
    declarations << "declare i32 @crux_test_main(i32, ptr, i64, ptr, ptr)\n";
    code << "define i32 @main(i32 %argc, ptr %argv)" << spaced(attributes)
         << " {\nentry:\n  %status = call i32 @crux_test_main(i32 %argc, ptr %argv, i64 " << count
         << ", ptr @.test.table, ptr @.test.list)\n  ret i32 %status\n}\n";
}
void TextSink::bench_entry_point(const std::vector<Callee>& benches, const std::string& list,
                                 const Attributes& attributes) {
    const auto count = std::to_string(benches.size());
    globals << "@.bench.table = private unnamed_addr constant [" << count << " x ptr] ";
    if (benches.empty()) {
        globals << "zeroinitializer";
    }
    for (size_t i = 0; i < benches.size(); ++i) {
        globals << (i ? ", " : "[") << "ptr " << function_name(benches[i].name);
    }
    globals << (benches.empty() ? "\n" : "]\n");
    global("@.bench.list", "private unnamed_addr constant",
           types.array(list.size() + 1, types.i8()), Init::bytes(list));
    declarations << "declare i32 @crux_bench_main(i32, ptr, i64, ptr, ptr)\n";
    code << "define i32 @main(i32 %argc, ptr %argv)" << spaced(attributes)
         << " {\nentry:\n  %status = call i32 @crux_bench_main(i32 %argc, ptr %argv, i64 " << count
         << ", ptr @.bench.table, ptr @.bench.list)\n  ret i32 %status\n}\n";
}
void TextSink::fuzz_entry_point(const Callee& target, const Attributes& attributes) {
    const auto view = target.params[0].text();
    code << "define i32 @LLVMFuzzerTestOneInput(ptr %data, i64 %size)" << spaced(attributes)
         << " {\nentry:\n  %view.0 = "
         << "insertvalue " << view << " poison, ptr %data, 0\n  %view = insertvalue " << view
         << " %view.0, i64 %size, 1\n  call void " << function_name(target.name) << "(" << view
         << " %view)\n  ret i32 0\n}\n";
}

void TextSink::define(const std::string& linkage, const Callee& callee,
                      const std::vector<Parameter>& parameters, const Attributes& attributes) {
    const auto name = function_name(symbol_of(callee));
    const bool comdat = comdats && linkage.starts_with("linkonce_odr");
    if (comdat) {
        declarations << '$' << name.substr(1) << " = comdat any\n";
    }
    code << "define " << linkage << ' ' << result_text(callee) << ' ' << name << '(';
    const char* separator = "";
    if (callee.sret) {
        code << sret_text(callee) << " %ret";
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
    code << (comdat ? " comdat {\n" : " {\n");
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
Ref TextSink::null_pointer() {
    return named("null");
}
Ref TextSink::load_access(IrType type, Ref from, unsigned align, bool is_volatile) {
    return instruction(std::string("load ") + (is_volatile ? "volatile " : "") + type.text() +
                       ", ptr " + spelling(from) +
                       (align ? ", align " + std::to_string(align) : std::string()));
}
void TextSink::store_access(IrType type, Ref value, Ref dest, unsigned align, bool is_volatile) {
    line(std::string("store ") + (is_volatile ? "volatile " : "") + type.text() + " " +
         spelling(value) + ", ptr " + spelling(dest) +
         (align ? ", align " + std::to_string(align) : std::string()));
}
Ref TextSink::atomic_load(IrType type, Ref from, unsigned align, AtomicOrder order) {
    return instruction("load atomic " + type.text() + ", ptr " + spelling(from) + " " +
                       lowering::text(order) + ", align " + std::to_string(align));
}
void TextSink::atomic_store(IrType type, Ref value, Ref dest, unsigned align, AtomicOrder order) {
    line("store atomic " + type.text() + " " + spelling(value) + ", ptr " + spelling(dest) + " " +
         lowering::text(order) + ", align " + std::to_string(align));
}
Ref TextSink::atomic_rmw(AtomicRmw op, IrType type, Ref dest, Ref value, unsigned align,
                         AtomicOrder order) {
    return instruction(std::string("atomicrmw ") + lowering::text(op) + " ptr " + spelling(dest) +
                       ", " + type.text() + " " + spelling(value) + " " + lowering::text(order) +
                       ", align " + std::to_string(align));
}
Ref TextSink::cmpxchg(IrType type, Ref dest, Ref expected, Ref desired, unsigned align,
                      AtomicOrder success, AtomicOrder failure, bool weak) {
    return instruction(std::string("cmpxchg ") + (weak ? "weak " : "") + "ptr " + spelling(dest) +
                       ", " + type.text() + " " + spelling(expected) + ", " + type.text() + " " +
                       spelling(desired) + " " + lowering::text(success) + " " +
                       lowering::text(failure) + ", align " + std::to_string(align));
}
void TextSink::fence(AtomicOrder order, bool single_thread) {
    line(std::string("fence ") + (single_thread ? "syncscope(\"singlethread\") " : "") +
         lowering::text(order));
}
void TextSink::black_box_barrier(Ref pointer) {
    if (!pointer) {
        line("call void asm sideeffect \"\", \"~{memory}\"()");
        return;
    }
    line("call void asm sideeffect \"\", \"r,~{memory}\"(ptr " + spelling(pointer) + ")");
}
Ref TextSink::gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices,
                  bool inbounds) {
    // W1b (capi-audit): the LlvmSink's IRBuilder folds a GEP on a global, on null or on such a
    // fold with constant indices into a DataLayout-free constant expression. Spell the same
    // constant expression here, so the parser builds it through the same fold; an instruction
    // would be folded by instsimplify with the DataLayout to an `i8` offset instead. The number
    // stays used, as the IRBuilder's name counter does.
    const auto& base_text = spelling(base);
    const bool constant_base = base_text.starts_with('@') || base_text == "null" ||
                               base_text.starts_with("getelementptr ");
    const bool constant_indices =
        std::all_of(indices.begin(), indices.end(), [this](const auto& entry) {
            const auto& index = spelling(entry.second);
            const auto digits = index.starts_with('-') ? index.substr(1) : index;
            return !digits.empty() && std::all_of(digits.begin(), digits.end(), [](char c) {
                return std::isdigit(static_cast<unsigned char>(c)) != 0;
            });
        });
    auto operands = source.text() + ", ptr " + base_text;
    for (const auto& [type, index] : indices) {
        operands += ", " + type.text() + " " + spelling(index);
    }
    const std::string head = std::string("getelementptr ") + (inbounds ? "inbounds " : "");
    if (constant_base && constant_indices) {
        ++temporary;
        return make(head + "(" + operands + ")");
    }
    return instruction(head + operands);
}
bool TextSink::folded(Ref value) const {
    return spelling(value).starts_with("getelementptr ");
}
Ref TextSink::icmp(Pred pred, IrType type, Ref a, Ref b) {
    return instruction(std::string("icmp ") + lowering::text(pred) + " " + type.text() + " " +
                       spelling(a) + ", " + spelling(b));
}
Ref TextSink::fcmp(FPred pred, IrType type, Ref a, Ref b) {
    return instruction(std::string("fcmp ") + lowering::text(pred) + " " + type.text() + " " +
                       spelling(a) + ", " + spelling(b));
}
Ref TextSink::select(IrType type, Ref condition, Ref a, Ref b) {
    const std::string truth = type->kind == IrTypeNode::Vector
                                  ? "<" + std::to_string(type->length) + " x i1>"
                                  : std::string("i1");
    return instruction("select " + truth + " " + spelling(condition) + ", " + type.text() + " " +
                       spelling(a) + ", " + type.text() + " " + spelling(b));
}
Ref TextSink::extract_element(IrType vector, Ref value, Ref index) {
    return instruction("extractelement " + vector.text() + " " + spelling(value) + ", i64 " +
                       spelling(index));
}
Ref TextSink::insert_element(IrType vector, Ref value, Ref element, Ref index) {
    return instruction("insertelement " + vector.text() + " " + spelling(value) + ", " +
                       vector->element.text() + " " + spelling(element) + ", i64 " +
                       spelling(index));
}
Ref TextSink::shuffle(IrType vector, Ref a, Ref b, IrType result,
                      const std::vector<uint32_t>& mask) {
    std::string out = "shufflevector " + vector.text() + " " + spelling(a) + ", " + vector.text() +
                      " " + spelling(b) + ", <" + std::to_string(result->length) + " x i32> <";
    for (size_t i = 0; i < mask.size(); ++i) {
        out += (i ? ", i32 " : "i32 ") + std::to_string(mask[i]);
    }
    return instruction(out + ">");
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
Ref TextSink::extract(IrType aggregate, Ref value, size_t index) {
    return instruction("extractvalue " + aggregate.text() + " " + spelling(value) + ", " +
                       std::to_string(index));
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
    return call_text(callee, function_name(symbol_of(callee)), arguments, sret);
}
Ref TextSink::vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
                     const std::vector<uint64_t>& words) {
    const auto spelled = function_name(name);
    if (comdat && comdats) {
        declarations << '$' << spelled.substr(1) << " = comdat any\n";
    }
    const size_t count = slots.size() + words.size();
    globals << spelled << " = " << (comdat ? "linkonce_odr hidden" : "internal") << " constant ["
            << count << " x ptr] ";
    if (count == 0) {
        globals << "zeroinitializer";
    }
    for (size_t i = 0; i < slots.size(); ++i) {
        globals << (i ? ", " : "[") << "ptr "
                << (slots[i].name.empty() ? std::string("null") : function_name(slots[i].name));
    }
    for (size_t i = 0; i < words.size(); ++i) {
        globals << (i || !slots.empty() ? ", " : "[") << "ptr inttoptr (i64 " << words[i]
                << " to ptr)";
    }
    globals << (count == 0 ? "" : "]") << (comdat && comdats ? ", comdat\n" : "\n");
    return named(spelled);
}
Ref TextSink::function_address(const Callee& callee) {
    return named(function_name(symbol_of(callee)));
}
Ref TextSink::call_indirect(const Callee& callee, Ref target, const std::vector<Ref>& arguments,
                            Ref sret) {
    return call_text(callee, spelling(target), arguments, sret);
}
Ref TextSink::call_text(const Callee& callee, const std::string& target,
                        const std::vector<Ref>& arguments, Ref sret) {
    std::string args;
    if (callee.sret) {
        args = sret_text(callee) + " " + spelling(sret);
    }
    for (size_t i = 0; i < arguments.size(); ++i) {
        args.append(args.empty() ? "" : ", ")
            .append(param_text(callee, i))
            .append(" ")
            .append(spelling(arguments[i]));
    }
    std::string shape;
    if (callee.variadic) {
        // H9.1a: a variadic call spells the callee's function type: `call i32 (ptr, ...) @f(..)`.
        shape = " (";
        if (callee.sret) {
            shape += "ptr, ";
        }
        for (size_t i = 0; i < callee.fixed; ++i) {
            shape += callee.params[i].text() + ", ";
        }
        shape += "...)";
    }
    auto instruction_text = "call " + result_text(callee) + shape + ' ' + target + "(" + args + ")";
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
void TextSink::cond_br_weighted(Ref condition, const std::string& yes, const std::string& no,
                                uint32_t yes_weight, uint32_t no_weight) {
    const auto [it, inserted] =
        branch_weight_ids.emplace(std::make_pair(yes_weight, no_weight), branch_weights.size());
    if (inserted) {
        branch_weights.emplace_back(yes_weight, no_weight);
    }
    line("br i1 " + spelling(condition) + ", label %" + yes + ", label %" + no + ", !prof !" +
         std::to_string(it->second));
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
