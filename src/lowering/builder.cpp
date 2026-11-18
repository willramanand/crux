#include "lowering/builder.hpp"

#include <algorithm>
#include <iomanip>
#include <stdexcept>

namespace crux::lowering {
namespace {
std::string join(const std::vector<IrType>& types) {
    std::string out;
    for (size_t i = 0; i < types.size(); ++i) {
        out += (i ? ", " : "") + types[i].text();
    }
    return out;
}
bool integer(IrType type) {
    return type->kind == IrTypeNode::Int;
}
// A parameter's type as the definition and every call print it: `T` or `T attrs`.
std::string param_text(const Callee& callee, size_t i) {
    auto out = callee.params[i].text();
    if (i < callee.param_attributes.size() && !callee.param_attributes[i].empty()) {
        out += ' ' + callee.param_attributes[i];
    }
    return out;
}
std::string result_text(const Callee& callee) {
    return callee.result_attribute.empty() ? callee.result.text()
                                           : callee.result_attribute + ' ' + callee.result.text();
}
bool floating(IrType type) {
    return type->kind == IrTypeNode::Float || type->kind == IrTypeNode::Double;
}
unsigned float_rank(IrType type) {
    return type->kind == IrTypeNode::Double ? 2 : 1;
}
const char* text(Pred pred) {
    switch (pred) {
    case Pred::Eq:
        return "eq";
    case Pred::Ne:
        return "ne";
    case Pred::Slt:
        return "slt";
    case Pred::Sle:
        return "sle";
    case Pred::Sgt:
        return "sgt";
    case Pred::Sge:
        return "sge";
    case Pred::Ult:
        return "ult";
    case Pred::Ule:
        return "ule";
    case Pred::Ugt:
        return "ugt";
    case Pred::Uge:
        return "uge";
    }
    return "";
}
const char* text(FPred pred) {
    switch (pred) {
    case FPred::Oeq:
        return "oeq";
    case FPred::Une:
        return "une";
    case FPred::Olt:
        return "olt";
    case FPred::Ole:
        return "ole";
    case FPred::Ogt:
        return "ogt";
    case FPred::Oge:
        return "oge";
    case FPred::Uno:
        return "uno";
    }
    return "";
}
const char* text(BinOp op) {
    switch (op) {
    case BinOp::Add:
        return "add";
    case BinOp::Sub:
        return "sub";
    case BinOp::Mul:
        return "mul";
    case BinOp::SDiv:
        return "sdiv";
    case BinOp::UDiv:
        return "udiv";
    case BinOp::SRem:
        return "srem";
    case BinOp::URem:
        return "urem";
    case BinOp::Shl:
        return "shl";
    case BinOp::AShr:
        return "ashr";
    case BinOp::LShr:
        return "lshr";
    case BinOp::And:
        return "and";
    case BinOp::Or:
        return "or";
    case BinOp::Xor:
        return "xor";
    case BinOp::FAdd:
        return "fadd";
    case BinOp::FSub:
        return "fsub";
    case BinOp::FMul:
        return "fmul";
    case BinOp::FDiv:
        return "fdiv";
    }
    return "";
}
const char* text(CastOp op) {
    switch (op) {
    case CastOp::Sext:
        return "sext";
    case CastOp::Zext:
        return "zext";
    case CastOp::Trunc:
        return "trunc";
    case CastOp::SIToFP:
        return "sitofp";
    case CastOp::UIToFP:
        return "uitofp";
    case CastOp::FPToSI:
        return "fptosi";
    case CastOp::FPToUI:
        return "fptoui";
    case CastOp::FPTrunc:
        return "fptrunc";
    case CastOp::FPExt:
        return "fpext";
    }
    return "";
}
const char* text(Overflow op) {
    switch (op) {
    case Overflow::SAdd:
        return "sadd";
    case Overflow::UAdd:
        return "uadd";
    case Overflow::SSub:
        return "ssub";
    case Overflow::USub:
        return "usub";
    case Overflow::SMul:
        return "smul";
    case Overflow::UMul:
        return "umul";
    }
    return "";
}
} // namespace

void IrType::null_type() {
    throw std::logic_error("internal error: IR type mismatch: use of a null IR type");
}
const std::string& IrType::text() const {
    if (!node) {
        null_type();
    }
    return node->spelling;
}

IrTypes::IrTypes() {
    void_ = intern({IrTypeNode::Void, 0, 0, {}, {}, false, false, "void"});
    i1_ = integer(1);
    i8_ = integer(8);
    i32_ = integer(32);
    i64_ = integer(64);
    ptr_ = intern({IrTypeNode::Ptr, 0, 0, {}, {}, false, false, "ptr"});
    float_ = intern({IrTypeNode::Float, 0, 0, {}, {}, false, false, "float"});
    double_ = intern({IrTypeNode::Double, 0, 0, {}, {}, false, false, "double"});
}
IrType IrTypes::intern(IrTypeNode node) {
    auto& slot = nodes[node.spelling];
    if (!slot) {
        slot = std::make_unique<IrTypeNode>(std::move(node));
    }
    return IrType(slot.get());
}
IrType IrTypes::integer(unsigned bits) {
    // Every scalar type query lands here: the common widths skip the spelling + hash lookup.
    const bool cached = bits < small_integers.size();
    if (cached && small_integers[bits]) {
        return small_integers[bits];
    }
    auto spelling = "i" + std::to_string(bits);
    auto found = nodes.find(spelling);
    auto type = found != nodes.end()
                    ? IrType(found->second.get())
                    : intern({IrTypeNode::Int, bits, 0, {}, {}, false, false, std::move(spelling)});
    if (cached) {
        small_integers[bits] = type;
    }
    return type;
}
IrType IrTypes::literal(const std::vector<IrType>& fields, bool spaced) {
    auto spelling = fields.empty() ? std::string("{}")
                    : spaced       ? "{ " + join(fields) + " }"
                                   : "{" + join(fields) + "}";
    auto found = nodes.find(spelling);
    if (found != nodes.end()) {
        return IrType(found->second.get());
    }
    return intern({IrTypeNode::Struct, 0, 0, {}, fields, false, false, std::move(spelling)});
}
IrType IrTypes::array(uint64_t length, IrType element) {
    auto spelling = "[" + std::to_string(length) + " x " + element.text() + "]";
    auto found = nodes.find(spelling);
    if (found != nodes.end()) {
        return IrType(found->second.get());
    }
    return intern({IrTypeNode::Array, 0, length, element, {}, false, false, std::move(spelling)});
}
IrType IrTypes::named(const std::string& name) {
    auto spelling = "%" + name;
    auto found = nodes.find(spelling);
    if (found != nodes.end()) {
        return IrType(found->second.get());
    }
    return intern({IrTypeNode::Struct, 0, 0, {}, {}, true, false, std::move(spelling)});
}
void IrTypes::set_body(IrType named_type, const std::vector<IrType>& fields) {
    auto& node = *nodes.at(named_type.text());
    if (!node.named) {
        throw std::logic_error("internal error: IR type mismatch: body for literal type " +
                               node.spelling);
    }
    if (node.has_body && node.fields != fields) {
        throw std::logic_error("internal error: IR type mismatch: second body for " +
                               node.spelling);
    }
    node.fields = fields;
    node.has_body = true;
}
const std::vector<IrType>* IrTypes::fields(IrType type) const {
    if (type->kind != IrTypeNode::Struct || (type->named && !type->has_body)) {
        return nullptr;
    }
    return &type->fields;
}
uint64_t IrTypes::alignment(IrType type) const {
    switch (type->kind) {
    case IrTypeNode::Int:
        if (type->bits <= 8) {
            return 1;
        }
        if (type->bits == 16 || type->bits == 32 || type->bits == 64 || type->bits == 128) {
            return type->bits / 8;
        }
        break;
    case IrTypeNode::Float:
        return 4;
    case IrTypeNode::Double:
    case IrTypeNode::Ptr:
        return 8;
    case IrTypeNode::Array:
        return alignment(type->element);
    case IrTypeNode::Struct: {
        const auto* body = fields(type);
        if (!body) {
            break;
        }
        uint64_t align = 1;
        for (auto field : *body) {
            align = std::max(align, alignment(field));
        }
        return align;
    }
    case IrTypeNode::Void:
        break;
    }
    throw std::logic_error("internal error: IR type mismatch: no layout for " + type.text());
}
std::vector<IrLeaf> IrTypes::leaves(IrType type) const {
    std::vector<IrLeaf> out;
    std::vector<size_t> path;
    const auto walk = [&](const auto& self, IrType node) -> void {
        const auto* body = fields(node);
        if (!body) {
            throw std::logic_error("internal error: IR type mismatch: no leaves for " +
                                   node.text());
        }
        for (size_t i = 0; i < body->size(); ++i) {
            auto field = (*body)[i];
            path.push_back(i);
            if (field->kind == IrTypeNode::Struct) {
                self(self, field);
            } else if (field->kind == IrTypeNode::Array || field->kind == IrTypeNode::Void) {
                throw std::logic_error("internal error: IR type mismatch: no leaves for " +
                                       field.text());
            } else {
                out.push_back({field, path});
            }
            path.pop_back();
        }
    };
    walk(walk, type);
    return out;
}
uint64_t IrTypes::alloc_size(IrType type) const {
    const auto round_up = [](uint64_t size, uint64_t align) {
        return (size + align - 1) / align * align;
    };
    switch (type->kind) {
    case IrTypeNode::Array:
        return type->length * alloc_size(type->element);
    case IrTypeNode::Struct: {
        const auto* body = fields(type);
        if (!body) {
            break;
        }
        uint64_t size = 0;
        for (auto field : *body) {
            size = round_up(size, alignment(field)) + alloc_size(field);
        }
        return round_up(size, alignment(type));
    }
    default:
        return alignment(type);
    }
    throw std::logic_error("internal error: IR type mismatch: no layout for " + type.text());
}

Addr Addr::assume(const Value& pointer, IrType pointee) {
    if (pointer.type->kind != IrTypeNode::Ptr) {
        throw std::logic_error("internal error: IR type mismatch: assume: expected ptr, got " +
                               pointer.type.text());
    }
    return {pointer.text, pointee, pointer.text};
}

void type_mismatch(const std::string& op, const std::string& expected, const std::string& got,
                   const std::string& function) {
    throw std::logic_error("internal error: IR type mismatch: " + op + ": expected " + expected +
                           ", got " + got + " in @" + function);
}

// Every byte as `\hh`, then the terminating NUL.
static std::string escape_bytes(const std::string& bytes) {
    std::ostringstream out;
    for (char raw : bytes) {
        out << '\\' << std::hex << std::setw(2) << std::setfill('0')
            << static_cast<unsigned>(static_cast<unsigned char>(raw));
    }
    out << "\\00";
    return out.str();
}
static void init_mismatch(const std::string& expected, IrType got) {
    throw std::logic_error("internal error: IR type mismatch: initializer: expected " + expected +
                           ", got " + got.text());
}
std::string init_text(const IrTypes& types, IrType type, const Init& init) {
    switch (init.kind) {
    case Init::Kind::Integer:
        if (!integer(type)) {
            init_mismatch("an integer type", type);
        }
        return init.text;
    case Init::Kind::Floating:
        if (!floating(type)) {
            init_mismatch("float or double", type);
        }
        return init.text;
    case Init::Kind::Zero:
        if (type->kind == IrTypeNode::Void) {
            init_mismatch("a sized type", type);
        }
        return "zeroinitializer";
    case Init::Kind::Bytes:
        if (type->kind != IrTypeNode::Array || type->element != types.i8() ||
            type->length != init.text.size() + 1) {
            init_mismatch("[" + std::to_string(init.text.size() + 1) + " x i8]", type);
        }
        return "c\"" + escape_bytes(init.text) + "\"";
    case Init::Kind::Array: {
        if (type->kind != IrTypeNode::Array || type->element != init.element ||
            type->length != init.elements.size()) {
            init_mismatch("[" + std::to_string(init.elements.size()) + " x " +
                              (init.element ? init.element.text() : std::string("nothing")) + "]",
                          type);
        }
        std::string text = "[";
        for (size_t i = 0; i < init.elements.size(); ++i) {
            text.append(i ? ", " : "")
                .append(init.element.text())
                .append(" ")
                .append(init_text(types, init.element, init.elements[i]));
        }
        return text + "]";
    }
    }
    throw std::logic_error("internal error: unknown initializer kind");
}
Addr ModuleBuilder::global(const std::string& name, const std::string& linkage, IrType type,
                           const Init& init) {
    globals << name << " = " << linkage << ' ' << type.text() << ' ' << init_text(types, type, init)
            << '\n';
    return {name, type, name};
}
std::string ModuleBuilder::take_code() {
    auto text = code.str();
    code.str("");
    return text;
}
void ModuleBuilder::entry_point(const Callee& main) {
    const bool returns_status = main.result == types.i32();
    if (!main.params.empty() || main.sret ||
        (!returns_status && main.result != types.void_type())) {
        type_mismatch("entry point @" + main.name, "() -> void or i32",
                      main.result ? main.result.text() : "nothing", "main");
    }
    code << "define i32 @main() {\nentry:\n";
    if (returns_status) {
        code << "  %status = call i32 @" << main.name << "()\n  ret i32 %status\n";
    } else {
        code << "  call void @" << main.name << "()\n  ret i32 0\n";
    }
    code << "}\n";
}
void ModuleBuilder::define_type(IrType named, IrType body) {
    const auto* fields = types.fields(body);
    if (!fields || body->named) {
        throw std::logic_error("internal error: IR type mismatch: body of " + named.text() +
                               ": expected a literal struct, got " + body.text());
    }
    types.set_body(named, *fields);
    declarations << named.text() << " = type " << body.text() << '\n';
}
void ModuleBuilder::declare(const Callee& callee) {
    auto [found, inserted] = callees.emplace(callee.name, callee);
    if (!inserted && !(found->second == callee)) {
        throw std::logic_error("internal error: IR type mismatch: two signatures for @" +
                               callee.name);
    }
}
const Callee& ModuleBuilder::callee(const std::string& name) const {
    auto found = callees.find(name);
    if (found == callees.end()) {
        throw std::logic_error("internal error: IR type mismatch: call to undeclared @" + name);
    }
    return found->second;
}
const Callee& ModuleBuilder::intrinsic(const Callee& callee) {
    auto [found, inserted] = callees.emplace(callee.name, callee);
    if (inserted) {
        declarations << "declare " << callee.result.text() << " @" << callee.name << '('
                     << join(callee.params) << ")\n";
    } else if (!(found->second == callee)) {
        throw std::logic_error("internal error: IR type mismatch: two signatures for @" +
                               callee.name);
    }
    return found->second;
}

void FunctionBuilder::mismatch(const std::string& op, IrType expected, IrType got) const {
    type_mismatch(op, expected ? expected.text() : "nothing", got ? got.text() : "nothing", name);
}
void FunctionBuilder::mismatch(const std::string& op, const std::string& expected,
                               IrType got) const {
    type_mismatch(op, expected, got ? got.text() : "nothing", name);
}
void FunctionBuilder::expect(const char* op, IrType expected, IrType got) const {
    if (expected != got) {
        mismatch(op, expected, got);
    }
}

void FunctionBuilder::define(const std::string& linkage, const Callee& callee,
                             const std::vector<Parameter>& parameters,
                             const std::vector<std::string>& attributes) {
    if (parameters.size() != callee.params.size()) {
        type_mismatch("define @" + callee.name,
                      std::to_string(callee.params.size()) + " parameters",
                      std::to_string(parameters.size()), callee.name);
    }
    if (!(module.callee(callee.name) == callee)) {
        type_mismatch("define @" + callee.name, "its registered signature", "a different one",
                      callee.name);
    }
    parameter_types.clear();
    for (size_t i = 0; i < parameters.size(); ++i) {
        parameter_types[parameters[i].name] = callee.params[i];
    }
    auto& out = module.code;
    out << "define " << linkage << ' ' << result_text(callee) << " @" << callee.name << '(';
    const char* separator = "";
    if (callee.sret) {
        out << "ptr noalias sret(" << callee.sret.text() << ") %ret";
        separator = ", ";
    }
    for (size_t i = 0; i < parameters.size(); ++i) {
        out << separator << param_text(callee, i) << ' ';
        if (!parameters[i].attributes.empty()) {
            out << parameters[i].attributes << ' ';
        }
        out << parameters[i].name;
        separator = ", ";
    }
    out << ')';
    for (const auto& attribute : attributes) {
        out << ' ' << attribute;
    }
    out << " {\n";
    open(callee.name, callee.result);
}
void FunctionBuilder::open(const std::string& function_name, IrType result_type) {
    name = function_name;
    result = result_type;
    module.code << "entry:\n";
    block = "entry";
    terminated = false;
}
void FunctionBuilder::close() {
    module.code << frame.str() << body.str() << "}\n\n";
    frame.str("");
    body.str("");
    slots.clear();
    parameter_types.clear();
    chain_successors.clear();
}
std::string FunctionBuilder::temp() {
    return "%v" + std::to_string(temporary++);
}
std::string FunctionBuilder::label() {
    return "b" + std::to_string(label_id++);
}
void FunctionBuilder::line(const std::string& text) {
    body << "  " << text << '\n';
}
std::string FunctionBuilder::instruction(const std::string& text) {
    auto v = temp();
    line(v + " = " + text);
    return v;
}
Value FunctionBuilder::emit(IrType type, const std::string& text) {
    return {type, instruction(text)};
}
void FunctionBuilder::terminate(const std::string& text) {
    line(text);
    terminated = true;
}
void FunctionBuilder::begin(const std::string& target) {
    body << target << ":\n";
    block = target;
    terminated = false;
}
void FunctionBuilder::jump(const std::string& target) {
    if (!terminated) {
        terminate("br label %" + target);
    }
}

void FunctionBuilder::frame_line(const std::string& text) {
    frame << "  " << text << '\n';
}
std::string FunctionBuilder::frame_slot(const std::string& slot, const std::string& type) {
    if (slots.insert(slot).second) {
        frame_line(slot + " = alloca " + type);
    }
    return slot;
}
std::string FunctionBuilder::frame_flag(const std::string& slot) {
    if (slots.insert(slot).second) {
        frame_line(slot + " = alloca i1");
        frame_line("store i1 false, ptr " + slot);
    }
    return slot;
}
Addr FunctionBuilder::stack_slot(const std::string& slot, IrType type) {
    frame_slot(slot, type.text());
    return {slot, type, slot};
}
Addr FunctionBuilder::flag(const std::string& slot) {
    frame_flag(slot);
    return {slot, types.i1(), slot};
}
void FunctionBuilder::frame_store(const Value& value, const Addr& dest) {
    expect("store", dest.pointee, value.type);
    frame_line("store " + value.type.text() + " " + value.text + ", ptr " + dest.ptr);
}
Addr FunctionBuilder::parameter(const std::string& parameter_name, IrType pointee) const {
    return {parameter_name, pointee, parameter_name};
}
Value FunctionBuilder::argument(const std::string& argument_name) const {
    auto found = parameter_types.find(argument_name);
    if (found == parameter_types.end()) {
        type_mismatch("argument", "a parameter of @" + name, argument_name, name);
    }
    return {found->second, argument_name};
}

Value FunctionBuilder::load(const Addr& from) {
    if (from.pointee->kind == IrTypeNode::Void) {
        mismatch("load", "a sized type", from.pointee);
    }
    return emit(from.pointee, "load " + from.pointee.text() + ", ptr " + from.ptr);
}
void FunctionBuilder::store(const Value& value, const Addr& dest) {
    expect("store", dest.pointee, value.type);
    line("store " + value.type.text() + " " + value.text + ", ptr " + dest.ptr);
}
void FunctionBuilder::memcpy(const Addr& dest, const Addr& from) {
    expect("memcpy", dest.pointee, from.pointee);
    auto ptr = types.ptr();
    module.intrinsic({"llvm.memcpy.p0.p0.i64",
                      types.void_type(),
                      {ptr, ptr, types.i64(), types.i1()},
                      {{}, {}, {}, {}},
                      {}});
    line("call void @llvm.memcpy.p0.p0.i64(ptr " + dest.ptr + ", ptr " + from.ptr + ", i64 " +
         size_of(dest.pointee).text + ", i1 false)");
}
void FunctionBuilder::memset0(const Addr& dest) {
    module.intrinsic({"llvm.memset.p0.i64",
                      types.void_type(),
                      {types.ptr(), types.i8(), types.i64(), types.i1()},
                      {{}, {}, {}, {}},
                      {}});
    line("call void @llvm.memset.p0.i64(ptr " + dest.ptr + ", i8 0, i64 " +
         size_of(dest.pointee).text + ", i1 false)");
}
namespace {
// What a field index out of range expected: "a struct with at least N fields".
std::string field_count(size_t index) {
    return "a struct with at least " + std::to_string(index + 1) + " fields";
}
} // namespace
Addr FunctionBuilder::field(const Addr& base, size_t index, std::optional<size_t> inner) {
    const auto* outer = types.fields(base.pointee);
    if (!outer) {
        mismatch("field", "a struct with a body", base.pointee);
    }
    if (index >= outer->size()) {
        mismatch("field " + std::to_string(index), field_count(index), base.pointee);
    }
    auto target = (*outer)[index];
    auto text = "getelementptr " + base.pointee.text() + ", ptr " + base.ptr + ", i32 0, i32 " +
                std::to_string(index);
    if (inner) {
        const auto* fields = types.fields(target);
        if (!fields) {
            mismatch("field", "a struct with a body", target);
        }
        if (*inner >= fields->size()) {
            mismatch("field " + std::to_string(*inner), field_count(*inner), target);
        }
        target = (*fields)[*inner];
        text += ", i32 " + std::to_string(*inner);
    }
    return {instruction(text), target, base.root};
}
Addr FunctionBuilder::at(const Addr& base, const std::vector<size_t>& path) {
    auto target = base.pointee;
    auto text = "getelementptr " + base.pointee.text() + ", ptr " + base.ptr + ", i32 0";
    for (auto index : path) {
        const auto* fields = types.fields(target);
        if (!fields || index >= fields->size()) {
            mismatch("field " + std::to_string(index), field_count(index), target);
        }
        target = (*fields)[index];
        text += ", i32 " + std::to_string(index);
    }
    return {instruction(text), target, base.root};
}
void FunctionBuilder::store_leaves(const Value& aggregate, const Addr& dest) {
    expect("store_leaves", dest.pointee, aggregate.type);
    for (const auto& leaf : types.leaves(aggregate.type)) {
        auto value = extract(aggregate, leaf.path);
        store(value, at(dest, leaf.path));
    }
}
std::vector<Value> FunctionBuilder::load_leaves(const Addr& from) {
    std::vector<Value> out;
    for (const auto& leaf : types.leaves(from.pointee)) {
        out.push_back(load(at(from, leaf.path)));
    }
    return out;
}
Addr FunctionBuilder::element(const Addr& array, const Value& index, bool inbounds) {
    if (array.pointee->kind != IrTypeNode::Array) {
        mismatch("element", "an array", array.pointee);
    }
    expect("element index", types.i64(), index.type);
    auto text = std::string("getelementptr ") + (inbounds ? "inbounds " : "") +
                array.pointee.text() + ", ptr " + array.ptr + ", i64 0, i64 " + index.text;
    return {instruction(text), array.pointee->element, array.root};
}
Addr FunctionBuilder::offset(const Addr& base, const Value& index) {
    expect("offset index", types.i64(), index.type);
    auto text = "getelementptr inbounds " + base.pointee.text() + ", ptr " + base.ptr + ", i64 " +
                index.text;
    return {instruction(text), base.pointee, base.root};
}

Value FunctionBuilder::integer(IrType type, const std::string& digits) const {
    if (!lowering::integer(type)) {
        mismatch("integer constant", "an integer type", type);
    }
    return {type, digits};
}
Value FunctionBuilder::floating_constant(IrType type, const std::string& bits) const {
    if (!lowering::floating(type)) {
        mismatch("floating constant", "float or double", type);
    }
    return {type, bits};
}
Value FunctionBuilder::boolean(bool value) const {
    return {types.i1(), value ? "true" : "false"};
}
Value FunctionBuilder::poison(IrType type) const {
    return {type, "poison"};
}
Value FunctionBuilder::size_of(IrType type) const {
    return {types.i64(), std::to_string(types.alloc_size(type))};
}
std::optional<bool> FunctionBuilder::known_bool(const Value& value) const {
    if (value.type != types.i1()) {
        return std::nullopt;
    }
    if (value.text == "true" || value.text == "1") {
        return true;
    }
    if (value.text == "false" || value.text == "0") {
        return false;
    }
    return std::nullopt;
}

Value FunctionBuilder::icmp(Pred pred, const Value& a, const Value& b) {
    if (!lowering::integer(a.type) && a.type->kind != IrTypeNode::Ptr) {
        mismatch("icmp", "an integer or ptr", a.type);
    }
    expect("icmp", a.type, b.type);
    return emit(types.i1(), std::string("icmp ") + text(pred) + " " + a.type.text() + " " + a.text +
                                ", " + b.text);
}
Value FunctionBuilder::fcmp(FPred pred, const Value& a, const Value& b) {
    if (!floating(a.type)) {
        mismatch("fcmp", "a floating type", a.type);
    }
    expect("fcmp", a.type, b.type);
    return emit(types.i1(), std::string("fcmp ") + text(pred) + " " + a.type.text() + " " + a.text +
                                ", " + b.text);
}
Value FunctionBuilder::binary(BinOp op, const Value& a, const Value& b) {
    bool fp = op == BinOp::FAdd || op == BinOp::FSub || op == BinOp::FMul || op == BinOp::FDiv;
    if (fp ? !floating(a.type) : !lowering::integer(a.type)) {
        mismatch(text(op), fp ? "a floating type" : "an integer type", a.type);
    }
    expect(text(op), a.type, b.type);
    return emit(a.type, std::string(text(op)) + " " + a.type.text() + " " + a.text + ", " + b.text);
}
Value FunctionBuilder::fneg(const Value& a) {
    if (!floating(a.type)) {
        mismatch("fneg", "a floating type", a.type);
    }
    return emit(a.type, "fneg " + a.type.text() + " " + a.text);
}
Value FunctionBuilder::cast(CastOp op, const Value& value, IrType to) {
    auto from = value.type;
    bool ok = false;
    switch (op) {
    case CastOp::Sext:
    case CastOp::Zext:
        ok = lowering::integer(from) && lowering::integer(to) && from->bits < to->bits;
        break;
    case CastOp::Trunc:
        ok = lowering::integer(from) && lowering::integer(to) && from->bits > to->bits;
        break;
    case CastOp::SIToFP:
    case CastOp::UIToFP:
        ok = lowering::integer(from) && floating(to);
        break;
    case CastOp::FPToSI:
    case CastOp::FPToUI:
        ok = floating(from) && lowering::integer(to);
        break;
    case CastOp::FPTrunc:
        ok = floating(from) && floating(to) && float_rank(from) > float_rank(to);
        break;
    case CastOp::FPExt:
        ok = floating(from) && floating(to) && float_rank(from) < float_rank(to);
        break;
    }
    if (!ok) {
        mismatch(std::string(text(op)) + " to " + to.text(), "a convertible type", from);
    }
    return emit(to,
                std::string(text(op)) + " " + from.text() + " " + value.text + " to " + to.text());
}
Value FunctionBuilder::extract(const Value& aggregate, size_t index) {
    const auto* fields = types.fields(aggregate.type);
    if (!fields || index >= fields->size()) {
        mismatch("extractvalue " + std::to_string(index), "a struct with that field",
                 aggregate.type);
    }
    return emit((*fields)[index], "extractvalue " + aggregate.type.text() + " " + aggregate.text +
                                      ", " + std::to_string(index));
}
Value FunctionBuilder::extract(const Value& aggregate, const std::vector<size_t>& path) {
    auto target = aggregate.type;
    auto text = "extractvalue " + aggregate.type.text() + " " + aggregate.text;
    const char* separator = ", ";
    for (auto index : path) {
        const auto* fields = types.fields(target);
        if (!fields || index >= fields->size()) {
            mismatch("extractvalue " + std::to_string(index), "a struct with that field", target);
        }
        target = (*fields)[index];
        text += separator + std::to_string(index);
    }
    return emit(target, text);
}
Value FunctionBuilder::insert(const Value& aggregate, const Value& value, size_t index) {
    const auto* fields = types.fields(aggregate.type);
    if (!fields || index >= fields->size()) {
        mismatch("insertvalue " + std::to_string(index), "a struct with that field",
                 aggregate.type);
    }
    expect("insertvalue", (*fields)[index], value.type);
    return emit(aggregate.type, "insertvalue " + aggregate.type.text() + " " + aggregate.text +
                                    ", " + value.type.text() + " " + value.text + ", " +
                                    std::to_string(index));
}
Value FunctionBuilder::overflow(Overflow op, const Value& a, const Value& b) {
    if (!lowering::integer(a.type)) {
        mismatch("overflow", "an integer type", a.type);
    }
    expect("overflow", a.type, b.type);
    auto pair = types.literal({a.type, types.i1()}, true);
    const auto& callee =
        module.intrinsic({std::string("llvm.") + text(op) + ".with.overflow." + a.type.text(),
                          pair,
                          {a.type, a.type},
                          {{}, {}},
                          {}});
    return *call(callee, {a, b});
}
Value FunctionBuilder::phi(IrType type,
                           const std::vector<std::pair<Value, std::string>>& incoming) {
    std::string text = "phi " + type.text();
    for (size_t i = 0; i < incoming.size(); ++i) {
        expect("phi", type, incoming[i].first.type);
        const auto chained = chain_successors.find(incoming[i].second);
        if (chained != chain_successors.end() &&
            std::find(chained->second.begin(), chained->second.end(), block) ==
                chained->second.end()) {
            throw std::logic_error("internal error: IR type mismatch: phi in %" + block +
                                   " names %" + incoming[i].second +
                                   ", whose switch was lowered as a compare chain");
        }
        text += i ? ", [ " : " [ ";
        text += incoming[i].first.text;
        text += ", %";
        text += incoming[i].second;
        text += " ]";
    }
    return emit(type, text);
}

void FunctionBuilder::br(const Value& condition, const std::string& yes, const std::string& no) {
    expect("br", types.i1(), condition.type);
    terminate("br i1 " + condition.text + ", label %" + yes + ", label %" + no);
}
void FunctionBuilder::switch_(const Value& value, const std::string& otherwise,
                              const std::vector<std::pair<Value, std::string>>& cases) {
    if (!lowering::integer(value.type)) {
        mismatch("switch", "an integer type", value.type);
    }
    // FastISel selects no `switch`: a few cases become an icmp + br chain, which it does
    // select (simplifycfg turns the chain back into a switch at O2).
    // The chain assumes no case target has a phi naming this block: only the first case (and
    // `otherwise` when there is one case) is still entered from it. phi() enforces that.
    if (cases.size() <= switch_chain_limit) {
        if (!cases.empty()) {
            auto& successors = chain_successors[block];
            successors = {cases[0].second, cases.size() == 1 ? otherwise : std::string()};
        }
        for (size_t i = 0; i < cases.size(); ++i) {
            expect("switch case", value.type, cases[i].first.type);
            const bool last = i + 1 == cases.size();
            auto next = last ? otherwise : label();
            br(icmp(Pred::Eq, value, cases[i].first), cases[i].second, next);
            if (!last) {
                begin(next);
            }
        }
        if (cases.empty()) {
            jump(otherwise);
        }
        return;
    }
    std::string text =
        "switch " + value.type.text() + " " + value.text + ", label %" + otherwise + " [";
    for (const auto& [match, target] : cases) {
        expect("switch case", value.type, match.type);
        text += " " + match.type.text() + " " + match.text + ", label %" + target;
    }
    terminate(text + " ]");
}
void FunctionBuilder::ret() {
    expect("ret", result, types.void_type());
    terminate("ret void");
}
void FunctionBuilder::ret(const Value& value) {
    expect("ret", result, value.type);
    terminate("ret " + value.type.text() + " " + value.text);
}
void FunctionBuilder::unreachable() {
    terminate("unreachable");
}
void FunctionBuilder::guard(const Value& failure, const Addr& message, const Addr& source,
                            size_t line_number, size_t column) {
    auto fail = label(), ok = label();
    br(failure, fail, ok);
    begin(fail);
    const auto& panic = module.callee("crux_panic");
    call(panic, {Arg(message, types), Arg(source, types),
                 integer(types.i32(), std::to_string(line_number)),
                 integer(types.i32(), std::to_string(column))});
    unreachable();
    begin(ok);
}
void FunctionBuilder::counter_loop(const Value& count,
                                   const std::function<void(const Value&)>& loop_body) {
    expect("counter_loop", types.i64(), count.type);
    auto counter = stack_slot("%counter" + std::to_string(counter_id++), types.i64());
    store(integer(types.i64(), "0"), counter);
    auto head = label(), step = label(), end = label();
    jump(head);
    begin(head);
    auto index = load(counter);
    auto more = icmp(Pred::Ult, index, count);
    br(more, step, end);
    begin(step);
    loop_body(index);
    auto next = binary(BinOp::Add, index, integer(types.i64(), "1"));
    store(next, counter);
    jump(head);
    begin(end);
}

std::optional<Value> FunctionBuilder::call(const Callee& callee, const std::vector<Arg>& arguments,
                                           const Addr* sret) {
    if (arguments.size() != callee.params.size()) {
        type_mismatch("call @" + callee.name, std::to_string(callee.params.size()) + " arguments",
                      std::to_string(arguments.size()), name);
    }
    std::string args;
    if (callee.sret) {
        if (!sret) {
            mismatch("call @" + callee.name + " sret", callee.sret, IrType());
        }
        if (callee.sret != sret->pointee) {
            mismatch("call @" + callee.name + " sret", callee.sret, sret->pointee);
        }
        args = "ptr noalias sret(" + callee.sret.text() + ") " + sret->ptr;
    } else if (sret) {
        mismatch("call @" + callee.name + " sret", IrType(), sret->pointee);
    }
    // The checks name the argument only when one fails: building that text per argument was a
    // measurable share of lowering.
    const auto argument_op = [&](size_t i) {
        return "call @" + callee.name + " argument " + std::to_string(i);
    };
    for (size_t i = 0; i < arguments.size(); ++i) {
        const auto& arg = arguments[i];
        if (callee.params[i] != arg.value.type) {
            mismatch(argument_op(i), callee.params[i], arg.value.type);
        }
        if (i < callee.pointees.size() && callee.pointees[i] && callee.pointees[i] != arg.pointee) {
            mismatch(argument_op(i), callee.pointees[i], arg.pointee);
        }
        args.append(args.empty() ? "" : ", ")
            .append(param_text(callee, i))
            .append(" ")
            .append(arg.value.text);
    }
    auto text = "call " + result_text(callee) + " @" + callee.name + "(" + args + ")";
    if (callee.result == types.void_type()) {
        line(text);
        return std::nullopt;
    }
    return emit(callee.result, text);
}
} // namespace crux::lowering
