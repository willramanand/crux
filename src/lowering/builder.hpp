#pragma once

// Typed LLVM IR builder (docs/architecture/typed-ir-builder.md). Every value carries its IR type
// and every address the type of what it points to; each instruction helper checks its operands,
// then hands the instruction to a Sink (sink.hpp), which prints it (TextSink) or builds it. A
// mismatch is a compiler bug: it throws std::logic_error("internal error: IR type mismatch:
// ..."), which the driver reports as E9000, so a mistyped module never reaches clang. Checks
// stay on in every build type: types are interned, so a check is a pointer comparison.
#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace crux::lowering {
struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
    size_t operator()(const std::string& s) const noexcept {
        return std::hash<std::string_view>{}(s);
    }
    size_t operator()(const char* s) const noexcept {
        return std::hash<std::string_view>{}(s);
    }
};
// What lowering emitted, counted by the IR builder as it hands instructions to the sink: the
// `define`s (helpers and the entry point included) and the instruction lines inside them, as the
// perf gate's functions_lowered / ir_instructions counters (equal to counting TextSink lines).
struct IrCounts {
    uint64_t functions = 0;
    uint64_t instructions = 0;
    // P2 a4 (lower() only): the sorted link names of the other units' functions the CGU
    // referenced (Backend::cross_unit_callees); empty without Partition::cross_unit_inline.
    std::vector<std::string> cross_unit_callees;
};
// R6a.3 (D982 / D844): runtime/args.c hooks the entry shim calls before `main`. Set only for
// POSIX programs importing std::env (args) / std::io (sigpipe); with neither the shim stays
// `main()` (pay for what you use: hello world unchanged). R8.1 slice 4 (D-R8.10): programs
// importing std::thread record the main thread's id first (any OS; no argc / argv).
// R8.5: the TLS model of a `thread_local static` (none = an ordinary static). Programs with
// an entry point use local-exec (the cheapest; the object ends up in the executable); others
// (a library linked into foreign code) keep LLVM's general-dynamic default.
enum class ThreadLocal : uint8_t { none, local_exec, general_dynamic };
struct StartupHooks {
    bool args = false;
    bool ignore_sigpipe = false;
    bool main_thread = false;
    bool executable = false;
    bool panic_hook_external = false;
    std::string panic_hook{};
    // SO.2 (D-B4): `main` returns a signed integer; a status narrower than i32 sign-extends
    // (zero-extends when unsigned), a wider one truncates.
    bool signed_status = true;
    // Whether the shim takes `(argc, argv)`.
    bool takes_arguments() const {
        return args || ignore_sigpipe;
    }
};
struct IrTypeNode;

// An interned IR type. Two types are equal when their spellings are: `{T}` and `{ T }` differ,
// as two emission sites that spell one Crux type differently are a lowering bug.
class IrType {
  public:
    IrType() = default;
    explicit IrType(const IrTypeNode* node) : node(node) {}
    // A default (null) type is a lowering bug: both accessors throw the type-mismatch internal
    // error rather than crash.
    const IrTypeNode* operator->() const {
        if (!node) {
            null_type();
        }
        return node;
    }
    bool operator==(IrType other) const {
        return node == other.node;
    }
    bool operator!=(IrType other) const {
        return node != other.node;
    }
    // An arbitrary but stable order, so types key a std::map (scratch pools).
    bool operator<(IrType other) const {
        return std::less<const IrTypeNode*>{}(node, other.node);
    }
    const IrTypeNode* raw() const noexcept {
        return node;
    }
    explicit operator bool() const {
        return node != nullptr;
    }
    const std::string& text() const;

  private:
    [[noreturn]] static void null_type();
    const IrTypeNode* node = nullptr;
};

struct IrTypeHash {
    size_t operator()(IrType t) const noexcept {
        return std::hash<const IrTypeNode*>{}(t.raw());
    }
};

// A scalar inside a struct and the field indices that reach it.
struct IrLeaf {
    IrType type;
    std::vector<size_t> path;
};

struct IrTypeNode {
    // Vector: only `<N x i8>` as the element of an H3.1b alignment marker `[0 x <N x i8>]`.
    // Half / BFloat: H7.2 `f16` / `bf16` (LLVM half / bfloat).
    enum Kind { Void, Int, Float, Double, Ptr, Struct, Array, Vector, Half, BFloat } kind = Void;
    unsigned bits = 0;   // Int
    uint64_t length = 0; // Array, Vector
    IrType element;      // Array, Vector
    // Struct: a literal's fields, or a named struct's body once registered.
    std::vector<IrType> fields;
    bool named = false, has_body = false;
    std::string spelling;
    // Struct: some member before the last is an alignment marker (IrTypes::physical remaps).
    bool field_markers = false;
    // Named struct of a `c union` (H3.1b3): source member i has shape union_members[i] at
    // offset 0 (FunctionBuilder::field, field_offset); empty otherwise.
    std::vector<IrType> union_members = {};
    // Named struct of a `@layout::packed[(N)]` record (H3.2a): source field i has shape
    // packed_members[i].shape (its body member may be a `[S x i8]` stand-in) and the place
    // alignment packed_members[i].align (< its natural alignment, 0 = natural).
    struct PackedMember {
        IrType shape;
        uint64_t align;
    };
    std::vector<PackedMember> packed_members = {};
    // Named struct of a bitfield `c struct` (H3.3a; body = engine bytes): source field i has
    // shape bit_members[i].shape at byte byte_offset; a bitfield (width != 0) holds bits
    // [bit_offset, bit_offset + width) from that byte (FunctionBuilder::load / store).
    struct BitMember {
        IrType shape;
        uint64_t byte_offset = 0;
        unsigned bit_offset = 0, width = 0;
        bool is_signed = false;
    };
    std::vector<BitMember> bit_members = {};
    // Phase 7B: per-CGU memoized layout, leaves, and flat type (cleared in IrTypes::set_body).
    mutable uint64_t cached_size = std::numeric_limits<uint64_t>::max();
    mutable uint64_t cached_align = 0;
    mutable bool leaves_cached = false;
    mutable std::vector<IrLeaf> cached_leaves = {};
    mutable IrType cached_flat = {};
};

// Owns every type of one module.
class IrTypes {
  public:
    IrTypes();
    IrTypes(const IrTypes&) = delete;
    IrTypes& operator=(const IrTypes&) = delete;
    IrType void_type() const {
        return void_;
    }
    IrType i1() const {
        return i1_;
    }
    IrType i8() const {
        return i8_;
    }
    IrType i32() const {
        return i32_;
    }
    IrType i64() const {
        return i64_;
    }
    IrType ptr() const {
        return ptr_;
    }
    IrType f32() const {
        return float_;
    }
    IrType f64() const {
        return double_;
    }
    IrType f16() const {
        return half_;
    }
    IrType bf16() const {
        return bfloat_;
    }
    IrType slice_type() const {
        return slice_type_;
    }
    IrType fat_ptr_type() const {
        return fat_ptr_type_;
    }
    IrType empty_struct() const {
        return empty_struct_;
    }
    IrType integer(unsigned bits);
    // `{ a, b }` when spaced, else `{a, b}` (`{}` when empty).
    IrType literal(const std::vector<IrType>& fields, bool spaced);
    IrType array(uint64_t length, IrType element);
    // H3.1b (layout-control.md "One layout engine"): `[0 x <N x i8>]`, zero bytes, alignment N
    // (a power of two <= 2^32) under every datalayout of target.cpp (no vector entries there, so
    // LLVM aligns a vector naturally = its size). A record ends with one to raise its alignment.
    IrType align_marker(uint64_t alignment);
    // R6a.6: `<N x T>` (C ABI coercions: SysV `<2 x float>`, Win64 128-bit result `<2 x i64>`).
    IrType vector(uint64_t lanes, IrType element);
    // `%name`; field access needs set_body first. The first call for a name runs `on_named`.
    IrType named(const std::string& name);
    // Set by lowering, which defines each named struct on first use (fast-builds-p1c 12a: a CGU
    // declares only the types it touches). Runs after the node exists, so it may call named()
    // again, for the same name (returns the node) or for the types of its fields.
    std::function<void(IrType)> on_named;
    // Registers the fields of a named struct; registering a different body again throws.
    void set_body(IrType named, const std::vector<IrType>& fields);
    // The fields of a literal struct or of a named struct with a body; nullptr otherwise.
    const std::vector<IrType>* fields(IrType type) const;
    // H3.1b2 (D698): the member index of source field `logical` of struct `type`, past the
    // zero-byte field-alignment markers named_body puts before over-aligned fields (identity
    // when there are none). Leaf paths (leaves()) are already member indices.
    size_t physical(IrType type, size_t logical) const;
    // H3.1b3: registers the member shapes of named `c union` struct `named` (after set_body).
    void set_union(IrType named, std::vector<IrType> members);
    void set_packed(IrType named, std::vector<IrTypeNode::PackedMember> members);
    void set_bits(IrType named, std::vector<IrTypeNode::BitMember> members);
    // The member shapes of a `c union` named struct; nullptr for every other type.
    static const std::vector<IrType>* union_members(IrType type);
    static bool is_align_marker(IrType type);
    // LLVM's alloc size and ABI alignment of `type` in bytes under every datalayout of
    // target.cpp (all share it: ptr / i64 / double 8, i128 16, natural C struct layout).
    uint64_t alloc_size(IrType type) const;
    uint64_t alignment(IrType type) const;
    // The scalar leaves of a struct in field order (empty structs add none); arrays throw.
    const std::vector<IrLeaf>& leaves(IrType type) const;
    // The IR result type of a Direct value of `type`: `type` itself when its fields are all
    // scalars, else the literal struct of its leaves, so every leaf is one index deep at the
    // call boundary (fast-builds-p1b-plan D26).
    IrType flat(IrType type);

  private:
    IrType intern(IrTypeNode node);
    std::unordered_map<std::string, std::unique_ptr<IrTypeNode>, TransparentStringHash,
                       std::equal_to<>>
        nodes;
    std::unordered_map<std::string, IrType, TransparentStringHash, std::equal_to<>> named_cache;
    IrType void_, i1_, i8_, i32_, i64_, ptr_, float_, double_, half_, bfloat_;
    IrType slice_type_, fat_ptr_type_, empty_struct_;
    // integer(bits) for bits <= 128, filled on first use.
    std::array<IrType, 129> small_integers{};
};

// An operand a Sink produced: an SSA value, a constant, a parameter, an alloca or a global. Opaque
// here: only the Sink that made it knows what it points at (sink.hpp). Two Refs are equal when
// they name the same operand; a default Ref names none.
struct Ref {
    const void* p = nullptr;
    explicit operator bool() const {
        return p != nullptr;
    }
    bool operator==(const Ref&) const = default;
};

// An SSA value or a constant operand.
struct Value {
    IrType type;
    Ref ref;
    // A default Value is no value (void); every value an instruction produced has a type.
    explicit operator bool() const {
        return static_cast<bool>(type);
    }
};

// A pointer with the type of what it points to, and the alloca, parameter or global it derives
// from (addressing keeps it), so slot reuse can see pointers derived from a slot.
struct Addr {
    Ref ptr;
    IrType pointee;
    Ref root;
    // H3.2a: the place's guaranteed alignment when below the pointee's natural one (a field of a
    // packed record, or inside one); loads / stores then carry `align N`. 0 = natural.
    uint64_t align = 0;
    // H3.3a: a bitfield place: `bit_width` bits from bit `bit_offset` of the byte at `ptr`
    // (0 = a whole place). load / store read / read-modify-write the covering bytes and
    // zero- / sign-extend (`bit_signed`) or truncate to the field.
    unsigned bit_offset = 0, bit_width = 0;
    bool bit_signed = false;
    // Escape hatch (counted by scripts/check_lowering_escapes.py): a pointer whose pointee the IR
    // erases by design, such as slice data, allocation results and references. Its root is
    // itself.
    static Addr assume(const Value& pointer, IrType pointee);
    Value value(const IrTypes& types) const {
        return {types.ptr(), ptr};
    }
    // False for a default Addr (no place).
    explicit operator bool() const {
        return static_cast<bool>(ptr);
    }
};

// A call argument: a value, or a pointer to a caller copy (Indirect passing).
struct Arg {
    Arg(Value value) : value(value) {}
    Arg(const Addr& address, const IrTypes& types)
        : value(address.value(types)), pointee(address.pointee), slot(address.ptr) {}
    Value value;
    IrType pointee;
    // The caller copy an Indirect argument points to (no Ref for a value).
    Ref slot;
};

// An enum attribute lowering puts on a parameter, a result or a function (fast-builds-p1b D28):
// structured, so a sink that builds LLVM objects never parses attribute text. text() is the
// TextSink spelling.
enum class Attribute {
    NoAlias,
    ReadOnly,
    CapturesNone,
    NonNull,
    NoUndef,
    ZeroExt,
    SignExt,
    InlineHint,
    NoInline,
    AlwaysInline, // H7.5: vendor intrinsic thunks (clang's always_inline)
    NoReturn,
    Cold,
    NoUnwind,
    SanitizeAddress,
    SanitizeThread,
    InReg // H6.1b: a vectorcall HFA / HVA parameter in XMM registers
};
const char* text(Attribute attribute);

// The attributes of one parameter, result or function: enum attributes in order, then string
// key / value pairs (`"probe-stack"="inline-asm"`). An sret parameter's `sret(T)` type attribute
// is Callee::sret. R6a.6b: `byval` (with `byval_align`) = a SysV `byval(T) align N` pointer.
struct Attributes {
    std::vector<Attribute> kinds = {};
    std::vector<std::pair<std::string, std::string>> strings = {};
    IrType byval = {};
    uint64_t byval_align = 0;
    uint64_t stack_align = 0; // R6a.6c: `alignstack(N)` (an AAPCS64 HFA / HVA parameter)
    uint64_t align = 0;
    uint64_t dereferenceable = 0;
    bool empty() const {
        return kinds.empty() && strings.empty() && !byval && stack_align == 0 && align == 0 &&
               dereferenceable == 0;
    }
    bool operator==(const Attributes& other) const = default;
};
// `noalias readonly captures(none)`, `inlinehint "probe-stack"="inline-asm"`: each attribute
// spelled and joined by spaces, enum attributes first ("" when empty).
std::string attributes_text(const Attributes& attributes);

// R6a.6: how one C-convention parameter or result crosses (lowering/c_abi.cpp). Scalar = the
// value itself (R6a.1); Coerce = the aggregate's bytes loaded as `coerce` (Win64 1 / 2 / 4 / 8-byte
// records -> iN; `align` = the record's alignment for that load / store); Indirect = a pointer to
// a caller copy (parameter) or a leading sret pointer (result).
// R6a.6b SysV x64: Coerce may have a second eightbyte `coerce_hi` (bytes 8..), passed as a second
// IR parameter and returned as the literal `{ coerce, coerce_hi }`; an Indirect parameter with
// `byval` is the psABI MEMORY copy on the stack (`byval(T) align max(align, 8)`).
struct CPass {
    enum class Kind : uint8_t { Scalar, Coerce, Indirect } kind = Kind::Scalar;
    IrType coerce = {};
    uint64_t align = 0;
    IrType coerce_hi = {};
    bool byval = false;
    // R6a.7 slice 2: a `T*?` / `(extern C fn ..)?` (IR `{i1, ptr}`) crossing as one C
    // pointer, None = null (Coerce with `coerce` = ptr; the helpers convert both ways).
    bool nullable = false;
    // R6a.6c AArch64: `bytes` = the record's size when the Coerce type is wider (`i64` for 1-7
    // bytes, `[2 x i64]` for 9-15): loads read only the record's bytes and zero-extend, stores
    // truncate. `stack_align` = the AAPCS64 HFA / HVA `alignstack(8 | 16)` (not Apple / Windows).
    uint64_t bytes = 0;
    uint64_t stack_align = 0;
    // H6.1b vectorcall: an HFA / HVA parameter that got free XMM registers (`inreg`, the
    // literal `{ base.. }` as Coerce).
    bool inreg = false;
    bool operator==(const CPass& other) const = default;
};

// A function signature, shared by its definition and every call to it.
struct Callee {
    std::string name;
    IrType result;
    std::vector<IrType> params;
    // Per parameter: the pointee of a pointer to a caller copy, or null.
    std::vector<IrType> pointees;
    // The pointee of a leading `ptr noalias sret(T)` argument, or null.
    IrType sret;
    // Per parameter: attributes printed after its type in the definition and at every call
    // (`zeroext` on a widened bool), or empty. The result's attribute likewise.
    std::vector<Attributes> param_attributes = {};
    Attributes result_attributes = {};
    // Extra attributes on the leading `sret` parameter (e.g. nonnull noundef align N
    // dereferenceable(S)).
    Attributes sret_attributes = {};
    // R6a.1: an `extern C fn`, defined outside Crux (maybe in a shared library): its declaration
    // keeps default visibility, never the hidden cross-CGU form.
    bool foreign = false;
    // R6a.6: set for an `extern C` / `export C` fn: one entry per source parameter, and the
    // result's (Indirect = sret). Native callees leave c_params empty.
    bool c_abi = false;
    std::vector<CPass> c_params = {};
    CPass c_result = {};
    // H6.1: the LLVM calling convention id (abi_call_conv), 0 = the target's C default.
    unsigned call_conv = 0;
    // H9.1a: a C variadic (`i32 (ptr, ...)`): the declaration's type has the first `fixed`
    // params; a call's copy (Backend::c_callee) appends one param per extra argument.
    bool variadic = false;
    size_t fixed = 0;
    // H6.1b: the emitted symbol when it differs from `name` (the registry key): a vectorcall
    // fn spells clang's `\01name@@N` (N = source parameter bytes, each rounded up to 8), since
    // LLVM would count IR parameters (a by-reference record = 8). Read through symbol_of.
    std::string symbol = {};
    bool operator==(const Callee& other) const = default;
};

// A global's initializer, one of the five forms lowering emits. Integer and Floating hold the
// constant's spelling (decimal digits, hex float bits), Bytes the raw bytes of a string (the
// builder escapes them and appends the NUL), Array its elements of type `element`.
struct Init {
    enum class Kind { Integer, Floating, Zero, Bytes, Array, Address, Struct } kind = Kind::Zero;
    std::string text;
    IrType element;
    std::vector<Init> elements;
    static Init integer(std::string digits) {
        return {Kind::Integer, std::move(digits), {}, {}};
    }
    static Init floating(std::string bits) {
        return {Kind::Floating, std::move(bits), {}, {}};
    }
    static Init zero() {
        return {};
    }
    static Init bytes(std::string raw) {
        return {Kind::Bytes, std::move(raw), {}, {}};
    }
    static Init array(IrType element, std::vector<Init> elements) {
        return {Kind::Array, {}, element, std::move(elements)};
    }
    static Init address(std::string global_name) {
        return {Kind::Address, std::move(global_name), {}, {}};
    }
    static Init record(IrType struct_type, std::vector<Init> fields) {
        return {Kind::Struct, {}, struct_type, std::move(fields)};
    }
};

// Throws the type-mismatch internal error unless `init` is a valid initializer of a global of
// `type`: Integer needs an integer type, Floating float or double, Zero any sized type, and a
// Bytes or Array its length and element type.
void check_init(const IrTypes& types, IrType type, const Init& init);

// The initializer's spelling as a value of `type`: `5`, `0x3FF0000000000000`, `zeroinitializer`,
// `c"a\00"`, `[i32 1, i32 2]`. Checks it first (check_init).
std::string init_text(const IrTypes& types, IrType type, const Init& init);
// The same spelling without the check, for an initializer check_init already accepted.
std::string init_spelling(const Init& init);

// `<sigil>name`, or `<sigil>"name"` when the name holds a character an unquoted LLVM identifier
// cannot (a drop helper or a generic instance names its type: `crux_drop$Owner<main.Node>`,
// `%"crux_user_Holder<Pair<u8, i32>>"`); `"`, `\` and control bytes are escaped as `\XX`, as LLVM
// prints them. Both sinks share it: the text sink prints it, the API sink strips it (unsigiled).
std::string llvm_name(char sigil, const std::string& name);

// The types of a signature as `a, b` (an intrinsic's declaration, a struct body).
std::string join(const std::vector<IrType>& types);
// H7.3: an LLVM intrinsic overload suffix (`i32`, `f16`, `v4f32`).
std::string intrinsic_suffix(IrType type);

// The symbol a sink emits for `callee` (Callee::symbol, else its name).
inline const std::string& symbol_of(const Callee& callee) {
    return callee.symbol.empty() ? callee.name : callee.symbol;
}
// Throws the type-mismatch internal error.
[[noreturn]] void type_mismatch(const std::string& op, const std::string& expected,
                                const std::string& got, const std::string& function);

class Sink;

// The module level of the typed builder: it checks what it is given, keeps the signatures, and
// hands each declaration to the Sink that prints (or builds) it.
class ModuleBuilder {
  public:
    ModuleBuilder(IrTypes& types, Sink& sink) : types(types), sink(sink) {}
    IrTypes& types;
    // `define i32 @main()` calling `main`, which takes nothing and returns void or i32 (a void
    // main exits with status 0).
    void entry_point(const Callee& main, const StartupHooks& hooks = {});
    // H1.5 slice 5d (D83): `LLVMFuzzerTestOneInput` calling `target`, which takes one Slice<u8>
    // view (ptr, i64) and returns void.
    void fuzz_entry_point(const Callee& target);
    // L3 (D639): the test runner's `main` over `tests` (each takes nothing, returns void).
    void test_entry_point(const std::vector<Callee>& tests, const std::string& list);
    // VG (G1b): the benchmark runner's `main` over `benches` (each takes ptr, returns void).
    void bench_entry_point(const std::vector<Callee>& benches, const std::string& list);
    // Appends `name = <linkage> T init` to the globals; the address of the new global.
    Addr global(const std::string& name, const std::string& linkage, IrType type, const Init& init);
    // R6a.7 slice 4: `name = external [dllimport] global T`, defined by C code.
    Addr external_global(const std::string& name, IrType type, bool dllimport);
    // H4.3: a static's `[size x i8]` storage (Sink::static_storage), addressed as `value`.
    Addr static_storage(const std::string& name, IrType value, uint64_t size,
                        const std::string* image, bool define, bool writable, uint64_t align,
                        ThreadLocal tls);
    // R4d d1: the constant `[N x ptr]` vtable `name` over `slots` (an empty name = a null slot):
    // linkonce_odr hidden in its own comdat when `comdat`, else internal. Its address.
    // d1b (D828): `words` (size, align) follow the slots as inttoptr constants.
    Addr vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
                const std::vector<uint64_t>& words);
    // R4d d2: the address of `callee` as a `ptr` value (a `fn(..)` pointer).
    Value function_address(const Callee& callee);
    // Registers `body` (a literal struct) as the body of `named` and declares
    // `%name = type <body>`.
    void define_type(IrType named, IrType body);
    // Records a signature; registering a different one under the same name throws. Prints
    // nothing: a function is declared by its definition, and the runtime's by the sink's own
    // preamble.
    void declare(const Callee& callee);
    // The registered signature of `name`. On a miss, `resolve` (when set) may supply the
    // signature of a function another CGU defines: it is registered and declared to the sink as
    // an external function (Sink::declare_external). Otherwise a miss throws.
    const Callee& callee(const std::string& name);
    // Registers `callee` (a function another CGU defines) and declares it to the sink as an
    // external function, once; registering a different one under the same name throws.
    const Callee& external(const Callee& callee);
    std::function<std::optional<Callee>(const std::string&)> resolve;
    // Function attributes every definition of this module carries, entry points included,
    // after its own (H1.5 D81 `sanitize_address`): one path for both sinks (h2-6d D689).
    Attributes every_function;
    // Records an LLVM intrinsic and declares it to the sink on first use.
    const Callee& intrinsic(const Callee& callee);
    // What this module emitted so far (the perf gate counters, lowering::IrCounts): FunctionBuilder
    // counts each definition and each instruction it hands the sink.
    const IrCounts& counts() const {
        return counted;
    }

  private:
    friend class FunctionBuilder;
    IrCounts counted;
    Sink& sink;
    std::unordered_map<std::string, Callee, TransparentStringHash, std::equal_to<>> callees;
    const Callee* memcpy_callee = nullptr;
    const Callee* memset_callee = nullptr;
};

// One parameter of a definition: its attributes (between type and name, may be empty) and its
// `%name`. The type comes from the signature.
struct Parameter {
    Attributes attributes;
    std::string name;
};

enum class Pred { Eq, Ne, Slt, Sle, Sgt, Sge, Ult, Ule, Ugt, Uge };
enum class FPred { Oeq, Une, Olt, Ole, Ogt, Oge, Uno };
enum class BinOp {
    Add,
    Sub,
    Mul,
    SDiv,
    UDiv,
    SRem,
    URem,
    Shl,
    AShr,
    LShr,
    And,
    Or,
    Xor,
    FAdd,
    FSub,
    FMul,
    FDiv,
    // `sdiv exact`: the remainder is known to be zero (pointer diff, raw-memory.md).
    ExactSDiv
};
// PtrToAddr drops provenance without exposing it; PtrToInt exposes it; IntToPtr picks up an
// exposed provenance (raw-memory.md Provenance lowering, D580).
enum class CastOp {
    Sext,
    Zext,
    Trunc,
    SIToFP,
    UIToFP,
    FPToSI,
    FPToUI,
    FPTrunc,
    FPExt,
    PtrToInt,
    PtrToAddr,
    IntToPtr,
    // H7.5: same total bits, no lane-wise shape rule (vendor intrinsic bodies, <4 x i1> -> i4).
    Bitcast
};
enum class Overflow { SAdd, UAdd, SSub, USub, SMul, UMul };
// H4.2 (memory-model.md B): the C11 orderings as LLVM spells them (relaxed = monotonic) and the
// `atomicrmw` operations Atomic<T> lowers to.
enum class AtomicOrder { Monotonic, Acquire, Release, AcqRel, SeqCst };
enum class AtomicRmw { Xchg, Add, Sub, And, Nand, Or, Xor, Max, Min, UMax, UMin };

// The spelling of each operator in the textual IR (mismatch messages, TextSink).
const char* text(AtomicOrder order);
const char* text(AtomicRmw op);
const char* text(Pred pred);
const char* text(FPred pred);
const char* text(BinOp op);
const char* text(CastOp op);
const char* text(Overflow op);

// The function being emitted. One builder serves every function of a module in turn: labels are
// numbered across the module. It keeps every check, type computation and label, and composes
// the compound operations (guard, loops, leaf moves, intrinsic calls); each instruction itself
// is the Sink's.
class FunctionBuilder {
  public:
    FunctionBuilder(IrTypes& types, ModuleBuilder& module)
        : types(types), module(module), sink(module.sink) {}

    // Writes `define <linkage> R @name(<params>) <attributes> {` for the registered signature
    // `callee` (R is its result; an sret signature gets `ptr noalias sret(T) %ret` first), then
    // open()s its body. `parameters` names each signature parameter in order.
    void define(const std::string& linkage, const Callee& callee,
                const std::vector<Parameter>& parameters, const Attributes& attributes);
    // Starts the body (`entry:`) of `name`, whose header define() already wrote (unit tests open
    // a bare body); `result` is what `ret` must return. close() writes the entry-block slots, the
    // body and `}`.
    void open(const std::string& name, IrType result);
    void close();
    const std::string& function() const {
        return name;
    }

    std::string label();
    void begin(const std::string& block);
    // `br label %target`, unless the block already ended.
    void jump(const std::string& target);
    const std::string& current() const {
        return block;
    }
    bool ended() const {
        return terminated;
    }
    void set_ended(bool value) {
        terminated = value;
    }

    // Entry-block slots: one alloca per name, placed before the body when the function closes.
    Addr stack_slot(const std::string& slot, IrType type);
    // An i1 drop flag that starts false.
    Addr flag(const std::string& slot);
    // A store placed with the entry-block slots (parameter spills, live flags).
    void frame_store(const Value& value, const Addr& dest);
    // A pointer parameter the signature types (an Indirect parameter or `%ret`).
    Addr parameter(const std::string& name, IrType pointee);
    // The incoming value of a parameter define() named, typed by the signature (a bool is `i8`).
    Value argument(const std::string& name);

    // Memory.
    Value load(const Addr& from);
    void store(const Value& value, const Addr& dest);
    // H3.3a: load / store of a bitfield place (Addr::bit_width != 0).
    Value bit_load(const Addr& from);
    void bit_store(const Value& value, const Addr& dest);
    void memcpy(const Addr& dest, const Addr& from);
    void memset0(const Addr& dest);
    // `getelementptr inbounds T, ptr base, i32 0, i32 index[, i32 inner]`.
    Addr field(const Addr& base, size_t index, std::optional<size_t> inner = std::nullopt);
    // `getelementptr inbounds T, ptr base, i32 0, i32 path...`.
    Addr at(const Addr& base, const std::vector<size_t>& path);
    // A struct value moved leaf by leaf (IrTypes::leaves), never as one first-class aggregate
    // load or store: FastISel selects neither and hands the whole block to SelectionDAG.
    // `flat` has type IrTypes::flat(dest.pointee): leaf i is its field i.
    void store_leaves(const Value& flat, const Addr& dest);
    std::vector<Value> load_leaves(const Addr& from);
    // `getelementptr [inbounds] [N x T], ptr base, i64 0, i64 index`, to an element of T.
    Addr element(const Addr& array, const Value& index, bool inbounds);
    // `getelementptr inbounds T, ptr base, i64 index`: `index` elements of T past `base`.
    Addr offset(const Addr& base, const Value& index);
    // `getelementptr [inbounds] T, ptr base, i64 index` on a raw pointer value (H2.2a pointer
    // arithmetic): `inbounds` only for add / sub / offset, plain for the wrapping forms.
    Value pointer_offset(const Value& base, IrType element, const Value& index, bool inbounds);
    // H2.2b `p.read*()` / `p.write*(v)` through a raw pointer value: `align` 0 = natural.
    Value raw_load(IrType type, const Value& pointer, unsigned align, bool is_volatile);
    void raw_store(const Value& value, const Value& pointer, unsigned align, bool is_volatile);
    // H4.2 Atomic<T>: one atomic instruction on an integer / ptr at `pointer`, `align` = the
    // size (C `_Atomic T`). cmpxchg yields `{ T, i1 }` (old value, success).
    Value atomic_load(IrType type, const Value& pointer, unsigned align, AtomicOrder order);
    void atomic_store(const Value& value, const Value& pointer, unsigned align, AtomicOrder order);
    Value atomic_rmw(AtomicRmw op, const Value& pointer, const Value& value, unsigned align,
                     AtomicOrder order);
    Value cmpxchg(const Value& pointer, const Value& expected, const Value& desired, unsigned align,
                  AtomicOrder success, AtomicOrder failure, bool weak);
    // `fence [syncscope("singlethread")] order` (compiler_fence = single thread).
    void fence(AtomicOrder order, bool single_thread);
    // Compiler optimization barrier (`std::hint::black_box`).
    void black_box_barrier(const Value& pointer);
    // `llvm.memmove` / `llvm.memcpy` (`source` a ptr) or `llvm.memset` (`source` an i8) over
    // `bytes` (i64) bytes at raw `dest`.
    void raw_memory(const char* intrinsic, const Value& dest, const Value& source,
                    const Value& bytes);

    // Constants.
    // Not const: the sink interns (or builds) the constant.
    Value integer(IrType type, const std::string& digits);
    // A float or double constant spelled as its bits (`0x...`).
    Value floating_constant(IrType type, const std::string& bits);
    Value boolean(bool value);
    Value poison(IrType type);
    Value null_pointer();
    // The alloc size of `type` as an i64 literal (IrTypes::alloc_size).
    Value size_of(IrType type);
    // `i1` constant of a value: true / false when `value` is a constant `i1` (`true` / `false` /
    // `1` / `0`), else nothing.
    std::optional<bool> known_bool(const Value& value) const;

    // Scalar operations.
    Value icmp(Pred pred, const Value& a, const Value& b);
    Value fcmp(FPred pred, const Value& a, const Value& b);
    Value select(const Value& condition, const Value& a, const Value& b);
    Value binary(BinOp op, const Value& a, const Value& b);
    Value fneg(const Value& a);
    Value cast(CastOp op, const Value& value, IrType to);
    Value extract(const Value& aggregate, size_t index);
    Value insert(const Value& aggregate, const Value& value, size_t index);
    // `call { T, i1 } @llvm.<op>.with.overflow.<T>(T a, T b)` (`<N x i1>` for a vector T).
    Value overflow(Overflow op, const Value& a, const Value& b);
    // H7.3 vector operations. `i1`, or `<N x i1>` for a `<N x T>` operand.
    IrType truth_type(IrType type);
    Value extract_element(const Value& vector, const Value& index);
    Value insert_element(const Value& vector, const Value& value, const Value& index);
    // `shufflevector a, b, <mask>`: each mask entry < 2N picks a lane of `a` then `b`.
    Value shuffle(const Value& a, const Value& b, const std::vector<uint32_t>& mask);
    // `<lanes x T>` with every lane `lane`.
    Value splat(const Value& lane, uint64_t lanes);
    // `call returns @<intrinsic>(arguments..)` of an LLVM intrinsic (overloads named by the caller,
    // see intrinsic_suffix).
    Value intrinsic_call(const std::string& intrinsic, IrType returns,
                         const std::vector<Value>& arguments);
    Value phi(IrType type, const std::vector<std::pair<Value, std::string>>& incoming);

    // Control flow. Terminators end the block.
    void br(const Value& condition, const std::string& yes, const std::string& no);
    void br_weighted(const Value& condition, const std::string& yes, const std::string& no,
                     uint32_t yes_weight, uint32_t no_weight);
    // Up to `switch_chain_limit` cases lower as an `icmp eq` + `br` chain, more as a `switch`.
    // FastISel selects no `switch` (its block goes to SelectionDAG); a chain stays on FastISel
    // (fast-builds step 6: lowering_mix ISel 118 -> 63 ms). 4 is chosen, not tuned: a longer
    // chain is a linear scan at O0, so larger matches keep the `switch`.
    // A chain reaches case 2.. from new blocks, not the switch block: a target that needs a phi
    // naming its predecessor must not be a chained case (phi() checks this).
    static constexpr size_t switch_chain_limit = 4;
    void switch_(const Value& value, const std::string& otherwise,
                 const std::vector<std::pair<Value, std::string>>& cases);
    void ret();
    void ret(const Value& value);
    void unreachable();
    // Branches on `failure` to a block that calls crux_panic(message, source, line, column).
    void guard(const Value& failure, const Addr& message, const Addr& source, size_t line,
               size_t column);
    // for (i = 0; i < count; ++i) body(i), with an i64 counter in an entry-block slot.
    void counter_loop(const Value& count, const std::function<void(const Value&)>& body);

    // Checks arity, every argument and the sret pointee against the signature. Returns the
    // result, or nothing for a void or sret call.
    std::optional<Value> call(const Callee& callee, const std::vector<Arg>& arguments,
                              const Addr* sret = nullptr);
    // R4d d1: the same call through the function pointer `target` (a vtable slot); `signature`
    // names no function, only the parameter and result types and attributes.
    std::optional<Value> call_indirect(const Callee& signature, const Value& target,
                                       const std::vector<Arg>& arguments,
                                       const Addr* sret = nullptr);

  private:
    std::optional<Value> call_through(const Callee& callee, const Value* target,
                                      const std::vector<Arg>& arguments, const Addr* sret);
    [[noreturn]] void mismatch(const std::string& op, IrType expected, IrType got) const;
    [[noreturn]] void mismatch(const std::string& op, const std::string& expected,
                               IrType got) const;
    // The sink, for one instruction line (counted, ModuleBuilder::counts).
    Sink& emit() {
        ++module.counted.instructions;
        return sink;
    }
    // A GEP, counted only when the sink did not fold it to a constant (W1b).
    Ref gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices,
            bool inbounds);
    // `op` is a literal, so a passing check builds no text.
    void expect(const char* op, IrType expected, IrType got) const;
    IrTypes& types;
    ModuleBuilder& module;
    Sink& sink;
    std::string name, block;
    IrType result;
    // The parameters define() named -> their signature types (argument()).
    std::unordered_map<std::string, IrType, TransparentStringHash, std::equal_to<>> parameter_types;
    // Per function (reset by define()); 64-bit: a function may be any size, so a 32-bit counter
    // would be a program-size cap (and signed overflow undefined).
    uint64_t label_id = 0, counter_id = 0;
    bool terminated = false;
    // The entry-block slots of this function by name: one alloca per name, one Ref per slot.
    std::unordered_map<std::string, Ref, TransparentStringHash, std::equal_to<>> slots;
    // Blocks that ended in a compare chain (switch_) -> the successors they really branch to.
    // phi() checks an incoming edge from such a block against it.
    std::unordered_map<std::string, std::vector<std::string>, TransparentStringHash,
                       std::equal_to<>>
        chain_successors;
    // Reusable scratch buffer for GEP index vectors (avoids heap churn in field()/at()/element()).
    std::vector<std::pair<IrType, Ref>> gep_indices_buf;
};
} // namespace crux::lowering
