#include "lowering/builder.hpp"

#include "lowering/sink.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace crux::lowering {
const char* text(Attribute attribute) {
    switch (attribute) {
    case Attribute::NoAlias:
        return "noalias";
    case Attribute::ReadOnly:
        return "readonly";
    case Attribute::CapturesNone:
        return "captures(none)";
    case Attribute::NonNull:
        return "nonnull";
    case Attribute::NoUndef:
        return "noundef";
    case Attribute::ZeroExt:
        return "zeroext";
    case Attribute::SignExt:
        return "signext";
    case Attribute::InlineHint:
        return "inlinehint";
    case Attribute::NoInline:
        return "noinline";
    case Attribute::AlwaysInline:
        return "alwaysinline";
    case Attribute::NoReturn:
        return "noreturn";
    case Attribute::Cold:
        return "cold";
    case Attribute::NoUnwind:
        return "nounwind";
    case Attribute::SanitizeAddress:
        return "sanitize_address";
    case Attribute::SanitizeThread:
        return "sanitize_thread";
    case Attribute::InReg:
        return "inreg";
    }
    return "";
}
std::string attributes_text(const Attributes& attributes) {
    std::string out;
    for (auto kind : attributes.kinds) {
        out.append(out.empty() ? "" : " ").append(text(kind));
    }
    for (const auto& [key, value] : attributes.strings) {
        out.append(out.empty() ? "\"" : " \"")
            .append(key)
            .append("\"=\"")
            .append(value)
            .append("\"");
    }
    if (attributes.byval) {
        out.append(out.empty() ? "" : " ")
            .append("byval(")
            .append(attributes.byval.text())
            .append(") align ")
            .append(std::to_string(attributes.byval_align));
    }
    if (attributes.stack_align != 0) {
        out.append(out.empty() ? "" : " ")
            .append("alignstack(")
            .append(std::to_string(attributes.stack_align))
            .append(")");
    }
    if (attributes.align != 0) {
        out.append(out.empty() ? "" : " ")
            .append("align ")
            .append(std::to_string(attributes.align));
    }
    if (attributes.dereferenceable != 0) {
        out.append(out.empty() ? "" : " ")
            .append("dereferenceable(")
            .append(std::to_string(attributes.dereferenceable))
            .append(")");
    }
    return out;
}
std::string join(const std::vector<IrType>& types) {
    std::string out;
    for (size_t i = 0; i < types.size(); ++i) {
        out += (i ? ", " : "") + types[i].text();
    }
    return out;
}
namespace {
bool integer(IrType type) {
    return type->kind == IrTypeNode::Int;
}
bool floating(IrType type) {
    return type->kind == IrTypeNode::Float || type->kind == IrTypeNode::Double ||
           type->kind == IrTypeNode::Half || type->kind == IrTypeNode::BFloat;
}
// Half and BFloat share rank 0: no fpext / fptrunc between them (lowering goes through float).
unsigned float_rank(IrType type) {
    return type->kind == IrTypeNode::Double ? 2 : type->kind == IrTypeNode::Float ? 1 : 0;
}
// H7.3: the lane of a `<N x T>` vector, else the type itself; lane-wise ops check the lane.
IrType lane_of(IrType type) {
    return type->kind == IrTypeNode::Vector ? type->element : type;
}
bool integer_lanes(IrType type) {
    return lowering::integer(lane_of(type));
}
bool floating_lanes(IrType type) {
    return floating(lane_of(type));
}
// Same vector shape (lane count) on both sides of a lane-wise cast, or both scalars.
bool same_shape(IrType a, IrType b) {
    return (a->kind == IrTypeNode::Vector) == (b->kind == IrTypeNode::Vector) &&
           (a->kind != IrTypeNode::Vector || a->length == b->length);
}
} // namespace
std::string intrinsic_suffix(IrType type) {
    switch (type->kind) {
    case IrTypeNode::Int:
        return "i" + std::to_string(type->bits);
    case IrTypeNode::Float:
        return "f32";
    case IrTypeNode::Double:
        return "f64";
    case IrTypeNode::Half:
        return "f16";
    case IrTypeNode::BFloat:
        return "bf16";
    case IrTypeNode::Vector:
        return "v" + std::to_string(type->length) + intrinsic_suffix(type->element);
    default:
        return type.text();
    }
}
const char* text(AtomicOrder order) {
    switch (order) {
    case AtomicOrder::Monotonic:
        return "monotonic";
    case AtomicOrder::Acquire:
        return "acquire";
    case AtomicOrder::Release:
        return "release";
    case AtomicOrder::AcqRel:
        return "acq_rel";
    case AtomicOrder::SeqCst:
        return "seq_cst";
    }
    return "?";
}
const char* text(AtomicRmw op) {
    switch (op) {
    case AtomicRmw::Xchg:
        return "xchg";
    case AtomicRmw::Add:
        return "add";
    case AtomicRmw::Sub:
        return "sub";
    case AtomicRmw::And:
        return "and";
    case AtomicRmw::Nand:
        return "nand";
    case AtomicRmw::Or:
        return "or";
    case AtomicRmw::Xor:
        return "xor";
    case AtomicRmw::Max:
        return "max";
    case AtomicRmw::Min:
        return "min";
    case AtomicRmw::UMax:
        return "umax";
    case AtomicRmw::UMin:
        return "umin";
    }
    return "?";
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
    case BinOp::ExactSDiv:
        return "sdiv exact";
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
    case CastOp::PtrToInt:
        return "ptrtoint";
    case CastOp::PtrToAddr:
        return "ptrtoaddr";
    case CastOp::IntToPtr:
        return "inttoptr";
    case CastOp::Bitcast:
        return "bitcast";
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
    nodes.reserve(128);
    named_cache.reserve(64);
    void_ = intern({IrTypeNode::Void, 0, 0, {}, {}, false, false, "void"});
    i1_ = integer(1);
    i8_ = integer(8);
    i32_ = integer(32);
    i64_ = integer(64);
    ptr_ = intern({IrTypeNode::Ptr, 0, 0, {}, {}, false, false, "ptr"});
    float_ = intern({IrTypeNode::Float, 0, 0, {}, {}, false, false, "float"});
    double_ = intern({IrTypeNode::Double, 0, 0, {}, {}, false, false, "double"});
    half_ = intern({IrTypeNode::Half, 0, 0, {}, {}, false, false, "half"});
    bfloat_ = intern({IrTypeNode::BFloat, 0, 0, {}, {}, false, false, "bfloat"});
    slice_type_ = literal({ptr_, i64_}, true);
    fat_ptr_type_ = literal({ptr_, ptr_}, true);
    empty_struct_ = literal({}, false);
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
namespace {
// H3.1b2: a field-alignment marker before the last member (a trailing one moves no field).
bool field_markers(const std::vector<IrType>& fields) {
    for (size_t i = 0; i + 1 < fields.size(); ++i) {
        if (IrTypes::is_align_marker(fields[i])) {
            return true;
        }
    }
    return false;
}
} // namespace
IrType IrTypes::literal(const std::vector<IrType>& fields, bool spaced) {
    auto spelling = fields.empty() ? std::string("{}")
                    : spaced       ? "{ " + join(fields) + " }"
                                   : "{" + join(fields) + "}";
    auto found = nodes.find(spelling);
    if (found != nodes.end()) {
        return IrType(found->second.get());
    }
    return intern({IrTypeNode::Struct,
                   0,
                   0,
                   {},
                   fields,
                   false,
                   false,
                   std::move(spelling),
                   field_markers(fields)});
}
IrType IrTypes::array(uint64_t length, IrType element) {
    auto spelling = "[" + std::to_string(length) + " x " + element.text() + "]";
    auto found = nodes.find(spelling);
    if (found != nodes.end()) {
        return IrType(found->second.get());
    }
    return intern({IrTypeNode::Array, 0, length, element, {}, false, false, std::move(spelling)});
}
IrType IrTypes::vector(uint64_t lanes, IrType element) {
    auto spelling = "<" + std::to_string(lanes) + " x " + element.text() + ">";
    auto found = nodes.find(spelling);
    return found != nodes.end() ? IrType(found->second.get())
                                : intern({IrTypeNode::Vector,
                                          0,
                                          lanes,
                                          element,
                                          {},
                                          false,
                                          false,
                                          std::move(spelling)});
}
IrType IrTypes::align_marker(uint64_t alignment) {
    // `<N x i8>` up to 2^31 lanes; 2^32 (the cap) takes i16 lanes, as a lane count is 32-bit.
    const IrType lane = alignment > (uint64_t{1} << 31U) ? integer(16) : i8();
    const uint64_t lanes = alignment / alloc_size(lane);
    auto spelling = "<" + std::to_string(lanes) + " x " + lane.text() + ">";
    auto found = nodes.find(spelling);
    const IrType vector =
        found != nodes.end()
            ? IrType(found->second.get())
            : intern({IrTypeNode::Vector, 0, lanes, lane, {}, false, false, std::move(spelling)});
    return array(0, vector);
}
std::string llvm_name(char sigil, const std::string& name) {
    const auto plain = [](unsigned char c) {
        return std::isalnum(c) != 0 || c == '-' || c == '$' || c == '.' || c == '_';
    };
    if (!name.empty() && std::isdigit(static_cast<unsigned char>(name[0])) == 0 &&
        std::all_of(name.begin(), name.end(),
                    [&](char c) { return plain(static_cast<unsigned char>(c)); })) {
        return sigil + name;
    }
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string out{sigil, '"'};
    for (const char c : name) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte >= 0x7F || c == '"' || c == '\\') {
            out += '\\';
            out += digits[byte >> 4];
            out += digits[byte & 15];
        } else {
            out += c;
        }
    }
    return out + '"';
}
IrType IrTypes::named(const std::string& name) {
    if (const auto cached = named_cache.find(name); cached != named_cache.end()) {
        return cached->second;
    }
    // A generic instance (`crux_user_Opt<i32>`) needs the quoted spelling in text IR.
    auto spelling = llvm_name('%', name);
    auto found = nodes.find(spelling);
    if (found != nodes.end()) {
        const IrType existing(found->second.get());
        named_cache.emplace(name, existing);
        return existing;
    }
    const auto created =
        intern({IrTypeNode::Struct, 0, 0, {}, {}, true, false, std::move(spelling)});
    named_cache.emplace(name, created);
    if (on_named) {
        on_named(created);
    }
    return created;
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
    node.field_markers = field_markers(fields);
    node.cached_size = std::numeric_limits<uint64_t>::max();
    node.cached_align = 0;
    node.leaves_cached = false;
    node.cached_leaves.clear();
    node.cached_flat = {};
}
void IrTypes::set_union(IrType named_type, std::vector<IrType> members) {
    auto& node = *nodes.at(named_type.text());
    if (!node.named || !node.has_body) {
        throw std::logic_error("internal error: IR type mismatch: union members for " +
                               node.spelling);
    }
    node.union_members = std::move(members);
}
void IrTypes::set_packed(IrType named_type, std::vector<IrTypeNode::PackedMember> members) {
    auto& node = *nodes.at(named_type.text());
    if (!node.named || !node.has_body) {
        throw std::logic_error("internal error: IR type mismatch: packed members for " +
                               node.spelling);
    }
    node.packed_members = std::move(members);
}
void IrTypes::set_bits(IrType named_type, std::vector<IrTypeNode::BitMember> members) {
    auto& node = *nodes.at(named_type.text());
    if (!node.named || !node.has_body) {
        throw std::logic_error("internal error: IR type mismatch: bit members for " +
                               node.spelling);
    }
    node.bit_members = std::move(members);
}
const std::vector<IrType>* IrTypes::union_members(IrType type) {
    return type->union_members.empty() ? nullptr : &type->union_members;
}
const std::vector<IrType>* IrTypes::fields(IrType type) const {
    if (type->kind != IrTypeNode::Struct || (type->named && !type->has_body)) {
        return nullptr;
    }
    return &type->fields;
}
bool IrTypes::is_align_marker(IrType type) {
    return type->kind == IrTypeNode::Array && type->length == 0 &&
           type->element->kind == IrTypeNode::Vector;
}
size_t IrTypes::physical(IrType type, size_t logical) const {
    if (!type->field_markers) {
        return logical;
    }
    size_t seen = 0;
    for (size_t i = 0; i < type->fields.size(); ++i) {
        if (is_align_marker(type->fields[i])) {
            continue;
        }
        if (seen++ == logical) {
            return i;
        }
    }
    return type->fields.size(); // out of range: the caller reports the mismatch
}
uint64_t IrTypes::alignment(IrType type) const {
    if (type->cached_align != 0) {
        return type->cached_align;
    }
    uint64_t result = 0;
    switch (type->kind) {
    case IrTypeNode::Int:
        if (type->bits <= 8) {
            result = 1;
        } else if (type->bits == 16 || type->bits == 32 || type->bits == 64 || type->bits == 128) {
            result = type->bits / 8;
        }
        break;
    case IrTypeNode::Half:
    case IrTypeNode::BFloat:
        result = 2;
        break;
    case IrTypeNode::Float:
        result = 4;
        break;
    case IrTypeNode::Double:
    case IrTypeNode::Ptr:
        result = 8;
        break;
    case IrTypeNode::Array:
        result = alignment(type->element);
        break;
    case IrTypeNode::Vector:
        // H7.3 (D-H7.2, D903): `<3 x float>` = 16 / 16, as clang `vector_size` and LLVM
        // x86-64 / riscv64 datalayouts (aarch64 cap 16 waits for H7.0b).
        result = std::bit_ceil(type->length * alloc_size(type->element));
        break;
    case IrTypeNode::Struct: {
        const auto* body = fields(type);
        if (!body) {
            break;
        }
        uint64_t align = 1;
        for (auto field : *body) {
            align = std::max(align, alignment(field));
        }
        result = align;
        break;
    }
    case IrTypeNode::Void:
        break;
    }
    if (result == 0) {
        throw std::logic_error("internal error: IR type mismatch: no layout for " + type.text());
    }
    type->cached_align = result;
    return result;
}
const std::vector<IrLeaf>& IrTypes::leaves(IrType type) const {
    if (type->leaves_cached) {
        return type->cached_leaves;
    }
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
            } else if (field->kind == IrTypeNode::Array && field->length == 0) {
                // an H3.1b alignment marker: zero bytes, no leaf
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
    type->cached_leaves = std::move(out);
    type->leaves_cached = true;
    return type->cached_leaves;
}
IrType IrTypes::flat(IrType type) {
    if (type->cached_flat) {
        return type->cached_flat;
    }
    const auto& all = leaves(type);
    std::vector<IrType> scalars;
    scalars.reserve(all.size());
    bool nested = all.size() != fields(type)->size();
    for (const auto& leaf : all) {
        nested = nested || leaf.path.size() != 1;
        scalars.push_back(leaf.type);
    }
    const IrType result = nested ? literal(scalars, true) : type;
    type->cached_flat = result;
    return result;
}
uint64_t IrTypes::alloc_size(IrType type) const {
    if (type->cached_size != std::numeric_limits<uint64_t>::max()) {
        return type->cached_size;
    }
    const auto round_up = [](uint64_t size, uint64_t align) {
        return (size + align - 1) / align * align;
    };
    uint64_t result = 0;
    switch (type->kind) {
    case IrTypeNode::Array:
        result = type->length * alloc_size(type->element);
        break;
    case IrTypeNode::Struct: {
        const auto* body = fields(type);
        if (!body) {
            throw std::logic_error("internal error: IR type mismatch: no layout for " +
                                   type.text());
        }
        uint64_t size = 0;
        for (auto field : *body) {
            size = round_up(size, alignment(field)) + alloc_size(field);
        }
        result = round_up(size, alignment(type));
        break;
    }
    default:
        result = alignment(type);
        break;
    }
    type->cached_size = result;
    return result;
}

Addr Addr::assume(const Value& pointer, IrType pointee) {
    if (pointer.type->kind != IrTypeNode::Ptr) {
        throw std::logic_error("internal error: IR type mismatch: assume: expected ptr, got " +
                               pointer.type.text());
    }
    return {pointer.ref, pointee, pointer.ref};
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
void check_init(const IrTypes& types, IrType type, const Init& init) {
    switch (init.kind) {
    case Init::Kind::Integer:
        if (!integer(type)) {
            init_mismatch("an integer type", type);
        }
        return;
    case Init::Kind::Floating:
        if (!floating(type)) {
            init_mismatch("float or double", type);
        }
        return;
    case Init::Kind::Zero:
        if (type->kind == IrTypeNode::Void) {
            init_mismatch("a sized type", type);
        }
        return;
    case Init::Kind::Bytes:
        if (type->kind != IrTypeNode::Array || type->element != types.i8() ||
            type->length != init.text.size() + 1) {
            init_mismatch("[" + std::to_string(init.text.size() + 1) + " x i8]", type);
        }
        return;
    case Init::Kind::Array:
        if (type->kind != IrTypeNode::Array || type->element != init.element ||
            type->length != init.elements.size()) {
            init_mismatch("[" + std::to_string(init.elements.size()) + " x " +
                              (init.element ? init.element.text() : std::string("nothing")) + "]",
                          type);
        }
        for (const auto& element : init.elements) {
            check_init(types, init.element, element);
        }
        return;
    case Init::Kind::Address:
        if (type != types.ptr()) {
            init_mismatch("ptr", type);
        }
        return;
    case Init::Kind::Struct:
        if (!init.element || init.element->kind != IrTypeNode::Struct || type != init.element ||
            type->fields.size() != init.elements.size()) {
            init_mismatch(init.element ? init.element.text() : std::string("struct"), type);
        }
        for (size_t i = 0; i < init.elements.size(); ++i) {
            check_init(types, type->fields[i], init.elements[i]);
        }
        return;
    }
    throw std::logic_error("internal error: unknown initializer kind");
}
std::string init_spelling(const Init& init) {
    switch (init.kind) {
    case Init::Kind::Integer:
    case Init::Kind::Floating:
        return init.text;
    case Init::Kind::Zero:
        return "zeroinitializer";
    case Init::Kind::Bytes:
        return "c\"" + escape_bytes(init.text) + "\"";
    case Init::Kind::Array: {
        std::string text = "[";
        for (size_t i = 0; i < init.elements.size(); ++i) {
            text.append(i ? ", " : "")
                .append(init.element.text())
                .append(" ")
                .append(init_spelling(init.elements[i]));
        }
        return text + "]";
    }
    case Init::Kind::Address:
        return init.text;
    case Init::Kind::Struct: {
        std::string text = "{ ";
        for (size_t i = 0; i < init.elements.size(); ++i) {
            text.append(i ? ", " : "")
                .append(init.element->fields[i].text())
                .append(" ")
                .append(init_spelling(init.elements[i]));
        }
        return text + " }";
    }
    }
    throw std::logic_error("internal error: unknown initializer kind");
}
std::string init_text(const IrTypes& types, IrType type, const Init& init) {
    check_init(types, type, init);
    return init_spelling(init);
}
Addr ModuleBuilder::global(const std::string& name, const std::string& linkage, IrType type,
                           const Init& init) {
    check_init(types, type, init);
    const auto ref = sink.global(name, linkage, type, init);
    return {ref, type, ref};
}
Addr ModuleBuilder::external_global(const std::string& name, IrType type, bool dllimport) {
    const auto ref = sink.external_global(name, type, dllimport);
    return {ref, type, ref};
}
Addr ModuleBuilder::static_storage(const std::string& name, IrType value, uint64_t size,
                                   const std::string* image, bool define, bool writable,
                                   uint64_t align, ThreadLocal tls) {
    const auto storage = types.array(size, types.i8());
    // The image byte by byte (Init::bytes would append a NUL); an empty image is all zero.
    Init init = Init::zero();
    if (image && !image->empty()) {
        std::vector<Init> bytes;
        bytes.reserve(image->size());
        for (const char byte : *image) {
            bytes.push_back(Init::integer(std::to_string(static_cast<unsigned char>(byte))));
        }
        init = Init::array(types.i8(), std::move(bytes));
    }
    if (define) {
        check_init(types, storage, init);
    }
    const auto ref =
        sink.static_storage(name, storage, define ? &init : nullptr, writable, align, tls);
    return {ref, value, ref};
}
Addr ModuleBuilder::vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
                           const std::vector<uint64_t>& words) {
    const auto type = types.array(slots.size() + words.size(), types.ptr());
    const auto ref = sink.vtable(name, comdat, slots, words);
    return {ref, type, ref};
}
Value ModuleBuilder::function_address(const Callee& callee) {
    return {types.ptr(), sink.function_address(callee)};
}
void ModuleBuilder::entry_point(const Callee& main, const StartupHooks& hooks) {
    const bool returns_status = main.result && main.result->kind == IrTypeNode::Int;
    if (!main.params.empty() || main.sret ||
        (!returns_status && main.result != types.void_type())) {
        type_mismatch("entry point @" + main.name, "() -> void or an integer",
                      main.result ? main.result.text() : "nothing", "main");
    }
    // `define i32 @main()`: the call and the `ret`, plus one call per startup hook.
    ++counted.functions;
    const bool converts = returns_status && main.result->bits != 32; // sext / zext / trunc
    counted.instructions +=
        2 + static_cast<size_t>(converts) + static_cast<size_t>(hooks.args) +
        static_cast<size_t>(hooks.ignore_sigpipe) + static_cast<size_t>(hooks.main_thread) +
        static_cast<size_t>(hooks.executable) + static_cast<size_t>(!hooks.panic_hook.empty());
    sink.entry_point(main, every_function, hooks);
}
void ModuleBuilder::test_entry_point(const std::vector<Callee>& tests, const std::string& list) {
    for (const auto& test : tests) {
        if (!test.params.empty() || test.sret || test.result != types.void_type()) {
            type_mismatch("test @" + test.name, "() -> void",
                          test.result ? test.result.text() : "nothing", "main");
        }
    }
    // `define i32 @main(i32, ptr)`: the runtime call and the `ret`; the table + list globals.
    ++counted.functions;
    counted.instructions += 2;
    sink.test_entry_point(tests, list, every_function);
}
void ModuleBuilder::bench_entry_point(const std::vector<Callee>& benches, const std::string& list) {
    for (const auto& bench : benches) {
        if (bench.params.size() != 1 || bench.params[0] != types.ptr() || bench.sret ||
            bench.result != types.void_type()) {
            type_mismatch("bench @" + bench.name, "(ptr) -> void",
                          bench.result ? bench.result.text() : "nothing", "main");
        }
    }
    ++counted.functions;
    counted.instructions += 2;
    sink.bench_entry_point(benches, list, every_function);
}
void ModuleBuilder::fuzz_entry_point(const Callee& target) {
    // A Slice<u8> view parameter is split into `(ptr, i64)`.
    if (target.params.size() != 2 || target.params[0] != types.ptr() ||
        target.params[1] != types.i64() || target.sret || target.result != types.void_type()) {
        type_mismatch("fuzz target @" + target.name, "(ptr, i64) -> void",
                      target.result ? target.result.text() : "nothing", "LLVMFuzzerTestOneInput");
    }
    // The call and the `ret`.
    ++counted.functions;
    counted.instructions += 2;
    sink.fuzz_entry_point(target, every_function);
}
void ModuleBuilder::define_type(IrType named, IrType body) {
    const auto* fields = types.fields(body);
    if (!fields || body->named) {
        throw std::logic_error("internal error: IR type mismatch: body of " + named.text() +
                               ": expected a literal struct, got " + body.text());
    }
    types.set_body(named, *fields);
    sink.named_type(named, body);
}
void ModuleBuilder::declare(const Callee& callee) {
    auto [found, inserted] = callees.emplace(callee.name, callee);
    if (!inserted && !(found->second == callee)) {
        throw std::logic_error("internal error: IR type mismatch: two signatures for @" +
                               callee.name);
    }
}
const Callee& ModuleBuilder::callee(const std::string& name) {
    auto found = callees.find(name);
    if (found == callees.end()) {
        auto external = resolve ? resolve(name) : std::nullopt;
        if (!external) {
            // RF1.i (D-C376): resolve may instead register a definition of this module itself
            // (a whole-program function lowered on first reference).
            if (const auto local = callees.find(name); local != callees.end()) {
                return local->second;
            }
            throw std::logic_error("internal error: IR type mismatch: call to undeclared @" + name);
        }
        // resolve() may register further signatures (none under this name): emplace after it.
        found = callees.emplace(name, std::move(*external)).first;
        sink.declare_external(found->second);
    }
    return found->second;
}
const Callee& ModuleBuilder::external(const Callee& callee) {
    auto [found, inserted] = callees.emplace(callee.name, callee);
    if (inserted) {
        sink.declare_external(callee);
    } else if (!(found->second == callee)) {
        throw std::logic_error("internal error: IR type mismatch: two signatures for @" +
                               callee.name);
    }
    return found->second;
}
const Callee& ModuleBuilder::intrinsic(const Callee& callee) {
    auto [found, inserted] = callees.emplace(callee.name, callee);
    if (inserted) {
        sink.declare(callee);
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
                             const Attributes& attributes) {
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
    // Labels and counters number per function: a function's text never depends on what the CGU
    // lowered before it (fast-builds-p1c 12a).
    label_id = 0;
    counter_id = 0;
    for (size_t i = 0; i < parameters.size(); ++i) {
        parameter_types[parameters[i].name] = callee.params[i];
    }
    ++module.counted.functions;
    if (module.every_function.empty()) {
        sink.define(linkage, callee, parameters, attributes);
    } else {
        auto all = attributes;
        all.kinds.insert(all.kinds.end(), module.every_function.kinds.begin(),
                         module.every_function.kinds.end());
        // H7.4: a fn's own `target-features` (a superset of the module's) wins.
        for (const auto& entry : module.every_function.strings) {
            if (std::ranges::none_of(attributes.strings,
                                     [&](const auto& own) { return own.first == entry.first; })) {
                all.strings.push_back(entry);
            }
        }
        sink.define(linkage, callee, parameters, all);
    }
    open(callee.name, callee.result);
}
void FunctionBuilder::open(const std::string& function_name, IrType result_type) {
    name = function_name;
    result = result_type;
    sink.open(function_name, result_type);
    block = "entry";
    terminated = false;
}
void FunctionBuilder::close() {
    sink.close();
    slots.clear();
    parameter_types.clear();
    chain_successors.clear();
}
std::string FunctionBuilder::label() {
    return "b" + std::to_string(label_id++);
}
void FunctionBuilder::begin(const std::string& target) {
    sink.begin(target);
    block = target;
    terminated = false;
}
void FunctionBuilder::jump(const std::string& target) {
    if (!terminated) {
        emit().br(target);
        terminated = true;
    }
}

Addr FunctionBuilder::stack_slot(const std::string& slot, IrType type) {
    auto found = slots.find(slot);
    if (found == slots.end()) {
        found = slots.emplace(slot, emit().frame_alloca(slot, type)).first;
    }
    return {found->second, type, found->second};
}
Addr FunctionBuilder::flag(const std::string& slot) {
    auto found = slots.find(slot);
    if (found == slots.end()) {
        const auto ref = emit().frame_alloca(slot, types.i1());
        emit().frame_store(sink.boolean(false), types.i1(), ref);
        found = slots.emplace(slot, ref).first;
    }
    return {found->second, types.i1(), found->second};
}
void FunctionBuilder::frame_store(const Value& value, const Addr& dest) {
    expect("store", dest.pointee, value.type);
    emit().frame_store(value.ref, value.type, dest.ptr);
}
Addr FunctionBuilder::parameter(const std::string& parameter_name, IrType pointee) {
    const auto ref = sink.parameter(parameter_name);
    return {ref, pointee, ref};
}
Value FunctionBuilder::argument(const std::string& argument_name) {
    auto found = parameter_types.find(argument_name);
    if (found == parameter_types.end()) {
        type_mismatch("argument", "a parameter of @" + name, argument_name, name);
    }
    return {found->second, sink.parameter(argument_name)};
}

namespace {
// H3.3a: the bytes covering a bitfield place, as one integer (`span` bits, align 1).
unsigned bit_span(const Addr& place) {
    return (place.bit_offset + place.bit_width + 7) / 8 * 8;
}
// `~(((1 << width) - 1) << offset)` in a `span`-bit integer, as signed decimal digits.
std::string keep_mask(unsigned span, unsigned offset, unsigned width) {
    using Bits = unsigned _BitInt(256);
    const Bits ones = ((Bits{1} << width) - 1) << offset;
    const Bits full = (Bits{1} << span) - 1;
    Bits keep = full & ~ones;
    const bool negative = ((keep >> (span - 1)) & 1) != 0;
    if (negative) {
        keep = (full - keep) + 1; // two's complement magnitude
    }
    std::string digits;
    do {
        digits += static_cast<char>('0' + static_cast<int>(keep % 10));
        keep /= 10;
    } while (keep != 0);
    if (negative) {
        digits += '-';
    }
    return {digits.rbegin(), digits.rend()};
}
} // namespace
Value FunctionBuilder::bit_load(const Addr& from) {
    const unsigned span = bit_span(from);
    const auto unit = types.integer(span);
    Value word{unit, emit().load_access(unit, from.ptr, 1, false)};
    if (from.bit_offset != 0) {
        word = binary(BinOp::LShr, word, integer(unit, std::to_string(from.bit_offset)));
    }
    const auto field = from.pointee;
    if (from.bit_width < field->bits) {
        if (span > from.bit_width) {
            word = cast(CastOp::Trunc, word, types.integer(from.bit_width));
        }
        return cast(from.bit_signed ? CastOp::Sext : CastOp::Zext, word, field);
    }
    return span > field->bits ? cast(CastOp::Trunc, word, field) : word;
}
void FunctionBuilder::bit_store(const Value& value, const Addr& dest) {
    const unsigned span = bit_span(dest);
    const auto unit = types.integer(span);
    Value bits = value;
    if (value.type->bits > dest.bit_width) {
        bits = cast(CastOp::Trunc, bits, types.integer(dest.bit_width));
    }
    if (span > dest.bit_width) {
        bits = cast(CastOp::Zext, bits, unit);
        if (dest.bit_offset != 0) {
            bits = binary(BinOp::Shl, bits, integer(unit, std::to_string(dest.bit_offset)));
        }
        // Read-modify-write: the neighbours' bits in the covering bytes stay.
        Value old{unit, emit().load_access(unit, dest.ptr, 1, false)};
        old = binary(BinOp::And, old,
                     integer(unit, keep_mask(span, dest.bit_offset, dest.bit_width)));
        bits = binary(BinOp::Or, old, bits);
    }
    emit().store_access(unit, bits.ref, dest.ptr, 1, false);
}
Value FunctionBuilder::load(const Addr& from) {
    if (from.pointee->kind == IrTypeNode::Void) {
        mismatch("load", "a sized type", from.pointee);
    }
    if (from.bit_width != 0) {
        return bit_load(from);
    }
    if (from.align != 0) {
        // H3.2a: an under-aligned packed place.
        return {from.pointee, emit().load_access(from.pointee, from.ptr,
                                                 static_cast<unsigned>(from.align), false)};
    }
    return {from.pointee, emit().load(from.pointee, from.ptr)};
}
void FunctionBuilder::store(const Value& value, const Addr& dest) {
    expect("store", dest.pointee, value.type);
    if (dest.bit_width != 0) {
        bit_store(value, dest);
        return;
    }
    if (dest.align != 0) {
        emit().store_access(value.type, value.ref, dest.ptr, static_cast<unsigned>(dest.align),
                            false);
        return;
    }
    emit().store(value.type, value.ref, dest.ptr);
}
namespace {
// H3.2a: a place inside an under-aligned one (`base_align` != 0) keeps at most that alignment.
uint64_t inner_align(const IrTypes& types, uint64_t base_align, uint64_t own, IrType target) {
    const uint64_t natural = types.alignment(target);
    uint64_t align = own != 0 ? own : natural;
    if (base_align != 0) {
        align = std::min(align, base_align);
    }
    return align < natural ? align : 0;
}
} // namespace
namespace {
const std::string& small_index_str(size_t index, std::string& fallback) {
    static const std::array<std::string, 32> kDigits = {
        "0",  "1",  "2",  "3",  "4",  "5",  "6",  "7",  "8",  "9",  "10",
        "11", "12", "13", "14", "15", "16", "17", "18", "19", "20", "21",
        "22", "23", "24", "25", "26", "27", "28", "29", "30", "31",
    };
    if (index < kDigits.size()) {
        return kDigits[index];
    }
    fallback = std::to_string(index);
    return fallback;
}
} // namespace

void FunctionBuilder::memcpy(const Addr& dest, const Addr& from) {
    expect("memcpy", dest.pointee, from.pointee);
    if (!module.memcpy_callee) {
        auto ptr = types.ptr();
        module.memcpy_callee = &module.intrinsic({"llvm.memcpy.p0.p0.i64",
                                                  types.void_type(),
                                                  {ptr, ptr, types.i64(), types.i1()},
                                                  {{}, {}, {}, {}},
                                                  {}});
    }
    call(*module.memcpy_callee,
         {dest.value(types), from.value(types), size_of(dest.pointee), boolean(false)});
}
void FunctionBuilder::memset0(const Addr& dest) {
    if (!module.memset_callee) {
        module.memset_callee =
            &module.intrinsic({"llvm.memset.p0.i64",
                               types.void_type(),
                               {types.ptr(), types.i8(), types.i64(), types.i1()},
                               {{}, {}, {}, {}},
                               {}});
    }
    static const std::string kZero = "0";
    call(*module.memset_callee,
         {dest.value(types), integer(types.i8(), kZero), size_of(dest.pointee), boolean(false)});
}
namespace {
// What a field index out of range expected: "a struct with at least N fields".
std::string field_count(size_t index) {
    return "a struct with at least " + std::to_string(index + 1) + " fields";
}
} // namespace
Addr FunctionBuilder::field(const Addr& base, size_t logical, std::optional<size_t> inner) {
    if (const auto* members = IrTypes::union_members(base.pointee)) {
        // H3.1b3: a `c union` member starts at the union's address (no GEP).
        if (logical >= members->size() || inner) {
            mismatch("union member " + std::to_string(logical), "a c union member", base.pointee);
        }
        return {base.ptr, (*members)[logical], base.root,
                inner_align(types, base.align, 0, (*members)[logical])};
    }
    if (!base.pointee->bit_members.empty()) {
        // H3.3a: a bitfield record's field sits at its engine byte (`gep i8`).
        if (logical >= base.pointee->bit_members.size() || inner) {
            mismatch("bitfield record field " + std::to_string(logical), "a field of the record",
                     base.pointee);
        }
        const auto& member = base.pointee->bit_members[logical];
        Addr place{
            gep(types.i8(), base.ptr,
                {{types.i64(), sink.integer(types.i64(), std::to_string(member.byte_offset))}},
                true),
            member.shape, base.root,
            member.width != 0 ? 0 : inner_align(types, base.align, 0, member.shape)};
        place.bit_offset = member.bit_offset;
        place.bit_width = member.width;
        place.bit_signed = member.is_signed;
        return place;
    }
    const auto* outer = types.fields(base.pointee);
    if (!outer) {
        mismatch("field", "a struct with a body", base.pointee);
    }
    const size_t index = types.physical(base.pointee, logical);
    if (index >= outer->size()) {
        mismatch("field " + std::to_string(index), field_count(index), base.pointee);
    }
    auto target = (*outer)[index];
    uint64_t own = 0;
    if (!base.pointee->packed_members.empty()) {
        // H3.2a: the body member may be a byte stand-in; the place has the field's own shape.
        const auto& member = base.pointee->packed_members.at(logical);
        target = member.shape;
        own = member.align;
    }
    static const std::string kZero = "0";
    std::string fallback1, fallback2;
    gep_indices_buf.clear();
    gep_indices_buf.emplace_back(types.i32(), sink.integer(types.i32(), kZero));
    gep_indices_buf.emplace_back(types.i32(),
                                 sink.integer(types.i32(), small_index_str(index, fallback1)));
    if (inner) {
        const auto* fields = types.fields(target);
        if (!fields) {
            mismatch("field", "a struct with a body", target);
        }
        if (*inner >= fields->size()) {
            mismatch("field " + std::to_string(*inner), field_count(*inner), target);
        }
        if (!target->packed_members.empty() || !base.pointee->packed_members.empty()) {
            mismatch("field", "a two-level field path outside packed records", target);
        }
        target = (*fields)[*inner];
        gep_indices_buf.emplace_back(types.i32(),
                                     sink.integer(types.i32(), small_index_str(*inner, fallback2)));
    }
    return {gep(base.pointee, base.ptr, gep_indices_buf, true), target, base.root,
            inner_align(types, base.align, own, target)};
}
Addr FunctionBuilder::at(const Addr& base, const std::vector<size_t>& path) {
    auto target = base.pointee;
    static const std::string kZero = "0";
    std::string fallback;
    gep_indices_buf.clear();
    gep_indices_buf.emplace_back(types.i32(), sink.integer(types.i32(), kZero));
    for (auto index : path) {
        const auto* fields = types.fields(target);
        if (!fields || index >= fields->size()) {
            mismatch("field " + std::to_string(index), field_count(index), target);
        }
        if (!target->packed_members.empty()) {
            mismatch("field path", "no packed record on a physical path", target);
        }
        target = (*fields)[index];
        gep_indices_buf.emplace_back(types.i32(),
                                     sink.integer(types.i32(), small_index_str(index, fallback)));
    }
    return {gep(base.pointee, base.ptr, gep_indices_buf, true), target, base.root,
            inner_align(types, base.align, 0, target)};
}
void FunctionBuilder::store_leaves(const Value& flat, const Addr& dest) {
    expect("store_leaves", types.flat(dest.pointee), flat.type);
    const auto& leaves = types.leaves(dest.pointee);
    for (size_t i = 0; i < leaves.size(); ++i) {
        auto value = extract(flat, i);
        store(value, at(dest, leaves[i].path));
    }
}
std::vector<Value> FunctionBuilder::load_leaves(const Addr& from) {
    const auto& all = types.leaves(from.pointee);
    std::vector<Value> out;
    out.reserve(all.size());
    for (const auto& leaf : all) {
        out.push_back(load(at(from, leaf.path)));
    }
    return out;
}
Ref FunctionBuilder::gep(IrType source, Ref base,
                         const std::vector<std::pair<IrType, Ref>>& indices, bool inbounds) {
    auto built = sink.gep(source, base, indices, inbounds);
    if (!sink.folded(built)) {
        ++module.counted.instructions;
    }
    return built;
}
Addr FunctionBuilder::element(const Addr& array, const Value& index, bool inbounds) {
    if (array.pointee->kind == IrTypeNode::Vector) {
        // H7.3: lane i of an in-memory `<N x T>` sits at byte i * size(T) (simd.md Lane
        // semantics), so a lane place is a `T` offset from the vector's start.
        expect("lane index", types.i64(), index.type);
        const std::vector<std::pair<IrType, Ref>> indices{{types.i64(), index.ref}};
        const auto lane = array.pointee->element;
        return {gep(lane, array.ptr, indices, inbounds), lane, array.root,
                inner_align(types, array.align, 0, lane)};
    }
    if (array.pointee->kind != IrTypeNode::Array) {
        mismatch("element", "an array", array.pointee);
    }
    expect("element index", types.i64(), index.type);
    const std::vector<std::pair<IrType, Ref>> indices{{types.i64(), sink.integer(types.i64(), "0")},
                                                      {types.i64(), index.ref}};
    return {gep(array.pointee, array.ptr, indices, inbounds), array.pointee->element, array.root,
            inner_align(types, array.align, 0, array.pointee->element)};
}
Addr FunctionBuilder::offset(const Addr& base, const Value& index) {
    expect("offset index", types.i64(), index.type);
    const std::vector<std::pair<IrType, Ref>> indices{{types.i64(), index.ref}};
    return {gep(base.pointee, base.ptr, indices, true), base.pointee, base.root};
}

Value FunctionBuilder::pointer_offset(const Value& base, IrType element, const Value& index,
                                      bool inbounds) {
    expect("pointer offset base", types.ptr(), base.type);
    expect("pointer offset index", types.i64(), index.type);
    const std::vector<std::pair<IrType, Ref>> indices{{types.i64(), index.ref}};
    return {types.ptr(), gep(element, base.ref, indices, inbounds)};
}
Value FunctionBuilder::raw_load(IrType type, const Value& pointer, unsigned align,
                                bool is_volatile) {
    expect("raw load pointer", types.ptr(), pointer.type);
    if (type->kind == IrTypeNode::Void) {
        mismatch("raw load", "a sized type", type);
    }
    return {type, emit().load_access(type, pointer.ref, align, is_volatile)};
}
void FunctionBuilder::raw_store(const Value& value, const Value& pointer, unsigned align,
                                bool is_volatile) {
    expect("raw store pointer", types.ptr(), pointer.type);
    emit().store_access(value.type, value.ref, pointer.ref, align, is_volatile);
}
namespace {
bool atomic_operand(IrType type) {
    return lowering::integer(type) || type->kind == IrTypeNode::Ptr;
}
} // namespace
Value FunctionBuilder::atomic_load(IrType type, const Value& pointer, unsigned align,
                                   AtomicOrder order) {
    expect("atomic load pointer", types.ptr(), pointer.type);
    if (!atomic_operand(type)) {
        mismatch("atomic load", "an integer or ptr", type);
    }
    return {type, emit().atomic_load(type, pointer.ref, align, order)};
}
void FunctionBuilder::atomic_store(const Value& value, const Value& pointer, unsigned align,
                                   AtomicOrder order) {
    expect("atomic store pointer", types.ptr(), pointer.type);
    if (!atomic_operand(value.type)) {
        mismatch("atomic store", "an integer or ptr", value.type);
    }
    emit().atomic_store(value.type, value.ref, pointer.ref, align, order);
}
Value FunctionBuilder::atomic_rmw(AtomicRmw op, const Value& pointer, const Value& value,
                                  unsigned align, AtomicOrder order) {
    expect("atomicrmw pointer", types.ptr(), pointer.type);
    if (!lowering::integer(value.type) &&
        !(op == AtomicRmw::Xchg && value.type->kind == IrTypeNode::Ptr)) {
        mismatch("atomicrmw", "an integer (or ptr for xchg)", value.type);
    }
    return {value.type, emit().atomic_rmw(op, value.type, pointer.ref, value.ref, align, order)};
}
Value FunctionBuilder::cmpxchg(const Value& pointer, const Value& expected, const Value& desired,
                               unsigned align, AtomicOrder success, AtomicOrder failure,
                               bool weak) {
    expect("cmpxchg pointer", types.ptr(), pointer.type);
    if (!atomic_operand(expected.type)) {
        mismatch("cmpxchg", "an integer or ptr", expected.type);
    }
    expect("cmpxchg desired", expected.type, desired.type);
    const auto pair = types.literal({expected.type, types.i1()}, true);
    return {pair, emit().cmpxchg(expected.type, pointer.ref, expected.ref, desired.ref, align,
                                 success, failure, weak)};
}
void FunctionBuilder::fence(AtomicOrder order, bool single_thread) {
    emit().fence(order, single_thread);
}
void FunctionBuilder::black_box_barrier(const Value& pointer) {
    emit().black_box_barrier(pointer.ref);
}
void FunctionBuilder::raw_memory(const char* intrinsic, const Value& dest, const Value& source,
                                 const Value& bytes) {
    expect("raw memory dest", types.ptr(), dest.type);
    expect("raw memory size", types.i64(), bytes.type);
    const auto& callee = module.intrinsic({intrinsic,
                                           types.void_type(),
                                           {types.ptr(), source.type, types.i64(), types.i1()},
                                           {{}, {}, {}, {}},
                                           {}});
    call(callee, {dest, source, bytes, boolean(false)});
}

Value FunctionBuilder::integer(IrType type, const std::string& digits) {
    if (!lowering::integer(type)) {
        mismatch("integer constant", "an integer type", type);
    }
    return {type, sink.integer(type, digits)};
}
Value FunctionBuilder::floating_constant(IrType type, const std::string& bits) {
    if (!lowering::floating(type)) {
        mismatch("floating constant", "float or double", type);
    }
    return {type, sink.floating(type, bits)};
}
Value FunctionBuilder::boolean(bool value) {
    return {types.i1(), sink.boolean(value)};
}
Value FunctionBuilder::poison(IrType type) {
    return {type, sink.poison(type)};
}
Value FunctionBuilder::null_pointer() {
    return {types.ptr(), sink.null_pointer()};
}
Value FunctionBuilder::size_of(IrType type) {
    return {types.i64(), sink.integer(types.i64(), std::to_string(types.alloc_size(type)))};
}
std::optional<bool> FunctionBuilder::known_bool(const Value& value) const {
    if (value.type != types.i1()) {
        return std::nullopt;
    }
    return sink.known_bool(value.ref);
}

IrType FunctionBuilder::truth_type(IrType type) {
    return type->kind == IrTypeNode::Vector ? types.vector(type->length, types.i1()) : types.i1();
}
Value FunctionBuilder::icmp(Pred pred, const Value& a, const Value& b) {
    if (!integer_lanes(a.type) && a.type->kind != IrTypeNode::Ptr) {
        mismatch("icmp", "an integer or ptr", a.type);
    }
    expect("icmp", a.type, b.type);
    return {truth_type(a.type), emit().icmp(pred, a.type, a.ref, b.ref)};
}
Value FunctionBuilder::fcmp(FPred pred, const Value& a, const Value& b) {
    if (!floating_lanes(a.type)) {
        mismatch("fcmp", "a floating type", a.type);
    }
    expect("fcmp", a.type, b.type);
    return {truth_type(a.type), emit().fcmp(pred, a.type, a.ref, b.ref)};
}
Value FunctionBuilder::select(const Value& condition, const Value& a, const Value& b) {
    // A vector select takes one i1 per lane (sinks spell `<N x i1>` from the value type).
    expect("select", truth_type(a.type), condition.type);
    expect("select", a.type, b.type);
    return {a.type, emit().select(a.type, condition.ref, a.ref, b.ref)};
}
Value FunctionBuilder::binary(BinOp op, const Value& a, const Value& b) {
    bool fp = op == BinOp::FAdd || op == BinOp::FSub || op == BinOp::FMul || op == BinOp::FDiv;
    if (fp ? !floating_lanes(a.type) : !integer_lanes(a.type)) {
        mismatch(text(op), fp ? "a floating type" : "an integer type", a.type);
    }
    expect(text(op), a.type, b.type);
    return {a.type, emit().binary(op, a.type, a.ref, b.ref)};
}
Value FunctionBuilder::fneg(const Value& a) {
    if (!floating_lanes(a.type)) {
        mismatch("fneg", "a floating type", a.type);
    }
    return {a.type, emit().fneg(a.type, a.ref)};
}
Value FunctionBuilder::cast(CastOp op, const Value& value, IrType to) {
    // H7.3: a lane-wise cast checks the lanes of two vectors of one length.
    const bool shaped = same_shape(value.type, to);
    auto from = lane_of(value.type);
    const auto whole = to;
    to = lane_of(to);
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
    case CastOp::PtrToInt:
        ok = from->kind == IrTypeNode::Ptr && lowering::integer(to);
        break;
    case CastOp::PtrToAddr:
        // The address type of addrspace 0 is i64 (the only data layout Crux targets).
        ok = from->kind == IrTypeNode::Ptr && to == types.i64();
        break;
    case CastOp::IntToPtr:
        ok = lowering::integer(from) && to->kind == IrTypeNode::Ptr;
        break;
    case CastOp::Bitcast: {
        const auto bits = [](IrType t) -> uint64_t {
            const auto lane = lane_of(t);
            const uint64_t width = lowering::integer(lane)            ? lane->bits
                                   : lane->kind == IrTypeNode::Double ? 64
                                   : lane->kind == IrTypeNode::Float  ? 32
                                   : floating(lane)                   ? 16
                                                                      : 0;
            return width * (t->kind == IrTypeNode::Vector ? t->length : 1);
        };
        ok = bits(value.type) != 0 && bits(value.type) == bits(whole);
        return ok ? Value{whole, emit().cast(op, value.type, value.ref, whole)}
                  : (mismatch("bitcast to " + whole.text(), "an equal-sized type", value.type),
                     Value{});
    }
    }
    if (!ok || !shaped) {
        mismatch(std::string(text(op)) + " to " + whole.text(), "a convertible type", value.type);
    }
    return {whole, emit().cast(op, value.type, value.ref, whole)};
}
Value FunctionBuilder::extract(const Value& aggregate, size_t index) {
    if (aggregate.type->kind == IrTypeNode::Array && index < aggregate.type->length) {
        // R6a.6c: an AArch64 `[2 x i64]` C coercion.
        return {aggregate.type->element, emit().extract(aggregate.type, aggregate.ref, index)};
    }
    const auto* fields = types.fields(aggregate.type);
    if (!fields || index >= fields->size()) {
        mismatch("extractvalue " + std::to_string(index), "a struct with that field",
                 aggregate.type);
    }
    return {(*fields)[index], emit().extract(aggregate.type, aggregate.ref, index)};
}
Value FunctionBuilder::insert(const Value& aggregate, const Value& value, size_t index) {
    if (aggregate.type->kind == IrTypeNode::Array && index < aggregate.type->length) {
        expect("insertvalue", aggregate.type->element, value.type);
        return {aggregate.type,
                emit().insert(aggregate.type, aggregate.ref, value.type, value.ref, index)};
    }
    const auto* fields = types.fields(aggregate.type);
    if (!fields || index >= fields->size()) {
        mismatch("insertvalue " + std::to_string(index), "a struct with that field",
                 aggregate.type);
    }
    expect("insertvalue", (*fields)[index], value.type);
    return {aggregate.type,
            emit().insert(aggregate.type, aggregate.ref, value.type, value.ref, index)};
}
Value FunctionBuilder::overflow(Overflow op, const Value& a, const Value& b) {
    if (!integer_lanes(a.type)) {
        mismatch("overflow", "an integer type", a.type);
    }
    expect("overflow", a.type, b.type);
    auto pair = types.literal({a.type, truth_type(a.type)}, true);
    const auto& callee = module.intrinsic(
        {std::string("llvm.") + text(op) + ".with.overflow." + intrinsic_suffix(a.type),
         pair,
         {a.type, a.type},
         {{}, {}},
         {}});
    return *call(callee, {a, b});
}
Value FunctionBuilder::extract_element(const Value& vector, const Value& index) {
    if (vector.type->kind != IrTypeNode::Vector) {
        mismatch("extractelement", "a vector", vector.type);
    }
    expect("extractelement index", types.i64(), index.type);
    return {vector.type->element, emit().extract_element(vector.type, vector.ref, index.ref)};
}
Value FunctionBuilder::insert_element(const Value& vector, const Value& value, const Value& index) {
    if (vector.type->kind != IrTypeNode::Vector) {
        mismatch("insertelement", "a vector", vector.type);
    }
    expect("insertelement", vector.type->element, value.type);
    expect("insertelement index", types.i64(), index.type);
    return {vector.type, emit().insert_element(vector.type, vector.ref, value.ref, index.ref)};
}
Value FunctionBuilder::shuffle(const Value& a, const Value& b, const std::vector<uint32_t>& mask) {
    if (a.type->kind != IrTypeNode::Vector || mask.empty()) {
        mismatch("shufflevector", "a vector and a mask", a.type);
    }
    expect("shufflevector", a.type, b.type);
    for (const auto index : mask) {
        if (index >= 2 * a.type->length) {
            mismatch("shufflevector index " + std::to_string(index), "a lane of the inputs",
                     a.type);
        }
    }
    const auto shuffled = types.vector(mask.size(), a.type->element);
    return {shuffled, emit().shuffle(a.type, a.ref, b.ref, shuffled, mask)};
}
Value FunctionBuilder::splat(const Value& lane, uint64_t lanes) {
    const auto vector = types.vector(lanes, lane.type);
    const auto one = insert_element(poison(vector), lane, integer(types.i64(), "0"));
    return shuffle(one, poison(vector), std::vector<uint32_t>(lanes, 0));
}
Value FunctionBuilder::intrinsic_call(const std::string& intrinsic, IrType returns,
                                      const std::vector<Value>& arguments) {
    std::vector<IrType> parameters;
    std::vector<Arg> args;
    parameters.reserve(arguments.size());
    for (const auto& argument : arguments) {
        parameters.push_back(argument.type);
        args.emplace_back(argument);
    }
    const auto& callee = module.intrinsic(
        {intrinsic, returns, parameters, std::vector<IrType>(arguments.size()), {}});
    return *call(callee, args);
}
Value FunctionBuilder::phi(IrType type,
                           const std::vector<std::pair<Value, std::string>>& incoming) {
    std::vector<std::pair<Ref, std::string>> edges;
    edges.reserve(incoming.size());
    for (const auto& [value, from] : incoming) {
        expect("phi", type, value.type);
        const auto chained = chain_successors.find(from);
        if (chained != chain_successors.end() &&
            std::find(chained->second.begin(), chained->second.end(), block) ==
                chained->second.end()) {
            throw std::logic_error("internal error: IR type mismatch: phi in %" + block +
                                   " names %" + from +
                                   ", whose switch was lowered as a compare chain");
        }
        edges.emplace_back(value.ref, from);
    }
    return {type, emit().phi(type, edges)};
}

void FunctionBuilder::br(const Value& condition, const std::string& yes, const std::string& no) {
    expect("br", types.i1(), condition.type);
    emit().cond_br(condition.ref, yes, no);
    terminated = true;
}
void FunctionBuilder::br_weighted(const Value& condition, const std::string& yes,
                                  const std::string& no, uint32_t yes_weight, uint32_t no_weight) {
    expect("br", types.i1(), condition.type);
    emit().cond_br_weighted(condition.ref, yes, no, yes_weight, no_weight);
    terminated = true;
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
    std::vector<std::pair<Ref, std::string>> targets;
    targets.reserve(cases.size());
    for (const auto& [match, target] : cases) {
        expect("switch case", value.type, match.type);
        targets.emplace_back(match.ref, target);
    }
    emit().switch_(value.type, value.ref, otherwise, targets);
    terminated = true;
}
void FunctionBuilder::ret() {
    expect("ret", result, types.void_type());
    emit().ret_void();
    terminated = true;
}
void FunctionBuilder::ret(const Value& value) {
    expect("ret", result, value.type);
    emit().ret(value.type, value.ref);
    terminated = true;
}
void FunctionBuilder::unreachable() {
    emit().unreachable();
    terminated = true;
}
void FunctionBuilder::guard(const Value& failure, const Addr& message, const Addr& source,
                            size_t line_number, size_t column) {
    auto fail = label(), ok = label();
    br_weighted(failure, fail, ok, 1, 2000);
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
    return call_through(callee, nullptr, arguments, sret);
}
std::optional<Value> FunctionBuilder::call_indirect(const Callee& signature, const Value& target,
                                                    const std::vector<Arg>& arguments,
                                                    const Addr* sret) {
    if (target.type != types.ptr()) {
        mismatch("call_indirect target", types.ptr(), target.type);
    }
    return call_through(signature, &target, arguments, sret);
}
std::optional<Value> FunctionBuilder::call_through(const Callee& callee, const Value* target,
                                                   const std::vector<Arg>& arguments,
                                                   const Addr* sret) {
    if (arguments.size() != callee.params.size()) {
        type_mismatch("call @" + callee.name, std::to_string(callee.params.size()) + " arguments",
                      std::to_string(arguments.size()), name);
    }
    Ref sret_pointer;
    if (callee.sret) {
        if (!sret) {
            mismatch("call @" + callee.name + " sret", callee.sret, IrType());
        }
        if (callee.sret != sret->pointee) {
            mismatch("call @" + callee.name + " sret", callee.sret, sret->pointee);
        }
        sret_pointer = sret->ptr;
    } else if (sret) {
        mismatch("call @" + callee.name + " sret", IrType(), sret->pointee);
    }
    // The checks name the argument only when one fails: building that text per argument was a
    // measurable share of lowering.
    const auto argument_op = [&](size_t i) {
        return "call @" + callee.name + " argument " + std::to_string(i);
    };
    std::vector<Ref> operands;
    operands.reserve(arguments.size());
    for (size_t i = 0; i < arguments.size(); ++i) {
        const auto& arg = arguments[i];
        if (callee.params[i] != arg.value.type) {
            mismatch(argument_op(i), callee.params[i], arg.value.type);
        }
        if (i < callee.pointees.size() && callee.pointees[i] && callee.pointees[i] != arg.pointee) {
            mismatch(argument_op(i), callee.pointees[i], arg.pointee);
        }
        operands.push_back(arg.value.ref);
    }
    const auto ref = target ? emit().call_indirect(callee, target->ref, operands, sret_pointer)
                            : emit().call(callee, operands, sret_pointer);
    if (callee.result == types.void_type()) {
        return std::nullopt;
    }
    return Value{callee.result, ref};
}
} // namespace crux::lowering
