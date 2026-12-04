#pragma once

// Where the typed builder's instructions go. FunctionBuilder / ModuleBuilder (builder.hpp) check
// every operand and compute every type, label and composite operation; a Sink only records one
// already-checked instruction or declaration and returns the Ref of its result. TextSink prints
// the textual IR; a Sink that builds LLVM objects implements the same interface (fast-builds
// P1b step 10). Refs belong to the Sink that made them.
#include "lowering/builder.hpp"
#include "target.hpp"

#include <deque>
#include <sstream>
#include <unordered_map>

namespace crux {
struct Program;
struct LoweringOptions;
struct Partition;
} // namespace crux

namespace crux::lowering {
// H1.2a: a Crux type as debug info describes it, built by lowering (debug_types.cpp) so a sink
// needs no checker types. `key` is the type's identity (a sink caches its node by it).
struct DebugType {
    enum Kind {
        Signed,
        Unsigned,
        Boolean,
        Float,
        Character,
        Struct,
        Reference,
        Typedef,
        Enumeration, // C-like enum, or the tag of an enum / optional / result (H1.2b)
        Pointer,     // `own T`
        // A use of a struct / enum still being described (recursion through `own T` / `&T`):
        // same key as `definition`, which a sink describes in full or forward-declares.
        Forward,
        Array, // H1.2c: `T[N]`, `count` elements of `target`
        // Not described (an unsized `T[]` referent): name + size only.
        Opaque
    } kind = Opaque;
    std::string key, name;
    uint64_t size_bits = 0;
    uint32_t align_bits = 0;
    struct Member {
        std::string name;
        uint64_t offset_bits = 0;
        std::shared_ptr<const DebugType> type;
        // H3.3a: a bitfield's width (0 = whole member) and the bit offset of its storage unit
        // (the aligned unit of the declared type holding it, as clang emits).
        uint64_t bit_size = 0, storage_offset_bits = 0;
    };
    std::vector<Member> members;             // Struct
    std::shared_ptr<const DebugType> target; // Reference, Typedef, Pointer, Array
    uint64_t count = 0;                      // Array
    bool mutable_reference = false;
    bool enum_signed = false;
    std::vector<std::pair<std::string, int64_t>> enumerators; // Enumeration
    const DebugType* definition = nullptr; // Forward: owned by the lowering's type cache
};
using DebugSignature = std::vector<std::shared_ptr<const DebugType>>;
class Sink {
  public:
    virtual ~Sink() = default;

    // Module.
    // `%name = type <body>`: registers the body of a named struct (the builder checked it).
    virtual void named_type(IrType named, IrType body) = 0;
    // A global of `type` with `init` (the builder checked the pair); the address of the global.
    virtual Ref global(const std::string& name, const std::string& linkage, IrType type,
                       const Init& init) = 0;
    // R6a.7 slice 4: a global the module reads / writes but C code defines (no initializer);
    // `dllimport` = Windows DLL data, addressed through `__imp_name`.
    virtual Ref external_global(const std::string& name, IrType type, bool dllimport) = 0;
    // H4.3: a `static` item, hidden and aligned to `align`: defined with `*init` (`constant`
    // unless `writable`), or with a null `init` declared for another CGU's definition.
    virtual Ref static_storage(const std::string& name, IrType type, const Init* init,
                               bool writable, uint64_t align, ThreadLocal tls) = 0;
    // An external function the module calls but does not define: an LLVM intrinsic, declared on
    // first use. The module's own functions and the runtime's are not declared here.
    virtual void declare(const Callee& callee) = 0;
    // A function another CGU defines (fast-builds-p1c D34): `declare hidden` with the full
    // signature (sret and parameter attributes), so a call to it binds within the executable.
    virtual void declare_external(const Callee& callee) = 0;
    // `define i32 @main() <attributes>` calling the checked `main`; with `hooks` it takes
    // (argc, argv) and calls the runtime hooks first.
    virtual void entry_point(const Callee& main, const Attributes& attributes,
                             const StartupHooks& hooks) = 0;
    // H1.5 slice 5d (D83): `define i32 @LLVMFuzzerTestOneInput(ptr, i64)` passing the bytes to
    // `target` (a `(ptr, i64) -> void` Slice<u8> view) and returning 0; `attributes` as for
    // entry_point.
    virtual void fuzz_entry_point(const Callee& target, const Attributes& attributes) = 0;
    // L3 (D639): `define i32 @main(i32, ptr)` passing argc / argv, the test count, a private
    // `[N x ptr]` table of the `tests` (each `() -> void`) and the NUL-terminated `list` (one
    // line per test) to the runtime's `crux_test_main`, returning its status.
    virtual void test_entry_point(const std::vector<Callee>& tests, const std::string& list,
                                  const Attributes& attributes) = 0;
    // VG (G1b): `define i32 @main(i32, ptr)` passing argc / argv, the bench count, a private
    // `[N x ptr]` table of the `benches` (each `(ptr) -> void`) and NUL-terminated `list`.
    virtual void bench_entry_point(const std::vector<Callee>& benches, const std::string& list,
                                   const Attributes& attributes) = 0;

    // Function. `define` writes the header of a registered signature; `open` starts the body;
    // `close` ends it. Entry-block slots come before the body, in creation order. `linkage` is
    // `internal`, `private`, `hidden` (external, hidden visibility) or `linkonce_odr hidden`
    // (also placed in a comdat `any` of its own name, D34).
    virtual void define(const std::string& linkage, const Callee& callee,
                        const std::vector<Parameter>& parameters, const Attributes& attributes) = 0;
    virtual void open(const std::string& name, IrType result) = 0;
    virtual void close() = 0;
    virtual void begin(const std::string& label) = 0;
    // The incoming value of the parameter `define` named (`%ret` for the sret one).
    virtual Ref parameter(const std::string& name) = 0;
    virtual Ref frame_alloca(const std::string& slot, IrType type) = 0;
    // A store placed with the entry-block slots.
    virtual void frame_store(Ref value, IrType type, Ref dest) = 0;

    // Constants.
    virtual Ref integer(IrType type, const std::string& digits) = 0;
    // A float or double constant spelled as its bits (`0x...`).
    virtual Ref floating(IrType type, const std::string& bits) = 0;
    virtual Ref poison(IrType type) = 0;
    virtual Ref boolean(bool value) = 0;
    // The value of an `i1` constant, or nothing for any other operand.
    virtual std::optional<bool> known_bool(Ref value) const = 0;

    // Operations: the types are the operands' (checked by the builder).
    virtual Ref load(IrType type, Ref from) = 0;
    virtual void store(IrType type, Ref value, Ref dest) = 0;
    // H2.2b raw access: an explicit `align` (0 = natural) and the volatile flag.
    virtual Ref load_access(IrType type, Ref from, unsigned align, bool is_volatile) = 0;
    // `ptr null` (H2.2a `memory::without_provenance`: a GEP from null, no inttoptr).
    virtual Ref null_pointer() = 0;
    virtual void store_access(IrType type, Ref value, Ref dest, unsigned align,
                              bool is_volatile) = 0;
    // H4.2 atomics (the builder checked the operand types; `align` is always explicit).
    virtual Ref atomic_load(IrType type, Ref from, unsigned align, AtomicOrder order) = 0;
    virtual void atomic_store(IrType type, Ref value, Ref dest, unsigned align,
                              AtomicOrder order) = 0;
    virtual Ref atomic_rmw(AtomicRmw op, IrType type, Ref dest, Ref value, unsigned align,
                           AtomicOrder order) = 0;
    virtual Ref cmpxchg(IrType type, Ref dest, Ref expected, Ref desired, unsigned align,
                        AtomicOrder success, AtomicOrder failure, bool weak) = 0;
    virtual void fence(AtomicOrder order, bool single_thread) = 0;
    // Compiler optimization barrier (`std::hint::black_box`): opaque side-effecting asm call.
    virtual void black_box_barrier(Ref pointer) = 0;
    // One `getelementptr` of `source` from `base` by the typed indices.
    virtual Ref gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices,
                    bool inbounds) = 0;
    // True when the operation that made `value` folded to a constant (no instruction line): a
    // GEP with constant indices on a global, on null or on such a fold (W1b, the IRBuilder's
    // DataLayout-free fold; the builder counts only real instructions).
    virtual bool folded(Ref value) const = 0;
    virtual Ref icmp(Pred pred, IrType type, Ref a, Ref b) = 0;
    virtual Ref fcmp(FPred pred, IrType type, Ref a, Ref b) = 0;
    // `select i1 condition, T a, T b` (R6a.7 slice 2: the C null niche of `T*?`).
    virtual Ref select(IrType type, Ref condition, Ref a, Ref b) = 0;
    virtual Ref binary(BinOp op, IrType type, Ref a, Ref b) = 0;
    virtual Ref fneg(IrType type, Ref a) = 0;
    virtual Ref cast(CastOp op, IrType from, Ref value, IrType to) = 0;
    // One index deep: D26 made every aggregate access a single field.
    virtual Ref extract(IrType aggregate, Ref value, size_t index) = 0;
    virtual Ref insert(IrType aggregate, Ref value, IrType element_type, Ref element,
                       size_t index) = 0;
    // H7.3 vectors: `extractelement` / `insertelement` with an i64 index, `shufflevector`
    // with a constant i32 mask (result = `<mask.size() x lane>`).
    virtual Ref extract_element(IrType vector, Ref value, Ref index) = 0;
    virtual Ref insert_element(IrType vector, Ref value, Ref element, Ref index) = 0;
    virtual Ref shuffle(IrType vector, Ref a, Ref b, IrType result,
                        const std::vector<uint32_t>& mask) = 0;
    virtual Ref phi(IrType type, const std::vector<std::pair<Ref, std::string>>& incoming) = 0;
    // The result of the call, or no Ref for a void one; `sret` is the sret pointer when the
    // signature has one.
    virtual Ref call(const Callee& callee, const std::vector<Ref>& arguments, Ref sret) = 0;
    // R4d d1: a call through the function pointer `target` with `signature` (its name unused).
    virtual Ref call_indirect(const Callee& signature, Ref target,
                              const std::vector<Ref>& arguments, Ref sret) = 0;
    // R4d d1: the vtable global `name = <linkage> constant [N x ptr] [ptr @slot, ..]` (`ptr
    // null` for a slot with an empty name); `comdat` = `linkonce_odr hidden` in a comdat of its
    // own name (one copy per program), else `internal`. Its address. d1b (D828): `words`
    // follow the slots as `ptr inttoptr (i64 w to ptr)` (size, align).
    virtual Ref vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
                       const std::vector<uint64_t>& words) = 0;
    // R4d d2: `ptr @name`, the address of a function (a `fn(..)` pointer value).
    virtual Ref function_address(const Callee& callee) = 0;

    // Terminators.
    virtual void br(const std::string& target) = 0;
    virtual void cond_br(Ref condition, const std::string& yes, const std::string& no) = 0;
    virtual void cond_br_weighted(Ref condition, const std::string& yes, const std::string& no,
                                  uint32_t yes_weight, uint32_t no_weight) = 0;
    virtual void switch_(IrType type, Ref value, const std::string& otherwise,
                         const std::vector<std::pair<Ref, std::string>>& cases) = 0;
    virtual void ret(IrType type, Ref value) = 0;
    virtual void ret_void() = 0;
    virtual void unreachable() = 0;

    // Debug info (H1.1, D75): called only when LoweringOptions::debug != None, so a debug-off
    // build makes no call; the default ignores them (TextSink prints no metadata).
    // The unit the functions that follow belong to: `directory` + `file` after remapping.
    virtual void debug_file(const std::string& /*directory*/, const std::string& /*file*/) {}
    // The function define() just started is `name` (`link_name` in the object) declared at
    // `line` (its subprogram). `signature` (H1.2c, debug = full only; else empty) = the
    // return type (null for `void`) then each parameter's type.
    virtual void debug_function(const std::string& /*name*/, const std::string& /*link_name*/,
                                size_t /*line*/, const DebugSignature& /*signature*/) {}
    // The function define() just started is compiler-made (a drop helper): an artificial
    // subprogram at line 0, so calls inlined from it keep a location (H1.2a).
    virtual void debug_artificial(const std::string& /*link_name*/) {}
    // H1.2a: a parameter (`argument` 1-based) or local (`argument` 0) named `name` of `type`,
    // declared at line / column in the innermost scope, living at `storage` (a frame slot or
    // an indirect parameter's pointer) for its whole scope. Called only at debug = full, at the
    // point the variable comes into scope, with the instruction position in an open block.
    virtual void debug_variable(const std::string& /*name*/, size_t /*line*/, size_t /*column*/,
                                const DebugType& /*type*/, Ref /*storage*/, unsigned /*argument*/) {
    }
    // The source position the instructions that follow come from (1-based line and column).
    virtual void location(size_t /*line*/, size_t /*column*/) {}
    // A lexical block (a `{ ... }` body) opens at line / column, or the innermost one closes.
    virtual void scope_open(size_t /*line*/, size_t /*column*/) {}
    virtual void scope_close() {}
};

// The textual IR, byte for byte what lowering printed before the Sink existed. A Ref points at
// the operand's spelling (`%v3`, `@.msg0`, `42`); named operands and constants are interned, so
// one spelling is one Ref, and the strings live as long as the sink.
class TextSink final : public Sink {
  public:
    // `datalayout` and `triple` head the module finish() assembles (an empty datalayout is
    // left out).
    explicit TextSink(IrTypes& types, std::string datalayout = {}, std::string triple = {})
        : types(types), datalayout(std::move(datalayout)), triple(std::move(triple)),
          comdats(triple_has_comdats(this->triple)) {}
    // The module text: header, globals, the runtime's declarations, declarations, code.
    std::string finish() const;
    // The module text so far, by section.
    std::string globals_text() const {
        return globals.str();
    }
    std::string declarations_text() const {
        return type_defs.str() + declarations.str();
    }
    std::string code_text() const {
        return code.str();
    }
    // The function definitions so far, which are then dropped (unit tests).
    std::string take_code();
    // Test helpers: the spelling of an operand, and the operand with a spelling.
    std::string text(Ref ref) const;
    Ref named(const std::string& operand);

    void named_type(IrType named_struct, IrType struct_body) override;
    Ref global(const std::string& name, const std::string& linkage, IrType type,
               const Init& init) override;
    Ref external_global(const std::string& name, IrType type, bool dllimport) override;
    Ref static_storage(const std::string& name, IrType type, const Init* init, bool writable,
                       uint64_t align, ThreadLocal tls) override;
    void declare(const Callee& callee) override;
    void declare_external(const Callee& callee) override;
    void entry_point(const Callee& main, const Attributes& attributes,
                     const StartupHooks& hooks) override;
    void fuzz_entry_point(const Callee& target, const Attributes& attributes) override;
    void test_entry_point(const std::vector<Callee>& tests, const std::string& list,
                          const Attributes& attributes) override;
    void bench_entry_point(const std::vector<Callee>& benches, const std::string& list,
                           const Attributes& attributes) override;
    void define(const std::string& linkage, const Callee& callee,
                const std::vector<Parameter>& parameters, const Attributes& attributes) override;
    void open(const std::string& name, IrType result) override;
    void close() override;
    void begin(const std::string& label) override;
    Ref parameter(const std::string& name) override;
    Ref frame_alloca(const std::string& slot, IrType type) override;
    void frame_store(Ref value, IrType type, Ref dest) override;
    Ref integer(IrType type, const std::string& digits) override;
    Ref floating(IrType type, const std::string& bits) override;
    Ref poison(IrType type) override;
    Ref boolean(bool value) override;
    std::optional<bool> known_bool(Ref value) const override;
    Ref load(IrType type, Ref from) override;
    void store(IrType type, Ref value, Ref dest) override;
    Ref load_access(IrType type, Ref from, unsigned align, bool is_volatile) override;
    Ref null_pointer() override;
    void store_access(IrType type, Ref value, Ref dest, unsigned align, bool is_volatile) override;
    Ref atomic_load(IrType type, Ref from, unsigned align, AtomicOrder order) override;
    void atomic_store(IrType type, Ref value, Ref dest, unsigned align, AtomicOrder order) override;
    Ref atomic_rmw(AtomicRmw op, IrType type, Ref dest, Ref value, unsigned align,
                   AtomicOrder order) override;
    Ref cmpxchg(IrType type, Ref dest, Ref expected, Ref desired, unsigned align,
                AtomicOrder success, AtomicOrder failure, bool weak) override;
    void fence(AtomicOrder order, bool single_thread) override;
    void black_box_barrier(Ref pointer) override;
    Ref gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices,
            bool inbounds) override;
    bool folded(Ref value) const override;
    Ref icmp(Pred pred, IrType type, Ref a, Ref b) override;
    Ref fcmp(FPred pred, IrType type, Ref a, Ref b) override;
    Ref select(IrType type, Ref condition, Ref a, Ref b) override;
    Ref binary(BinOp op, IrType type, Ref a, Ref b) override;
    Ref fneg(IrType type, Ref a) override;
    Ref cast(CastOp op, IrType from, Ref value, IrType to) override;
    Ref extract(IrType aggregate, Ref value, size_t index) override;
    Ref insert(IrType aggregate, Ref value, IrType element_type, Ref element,
               size_t index) override;
    Ref extract_element(IrType vector, Ref value, Ref index) override;
    Ref insert_element(IrType vector, Ref value, Ref element, Ref index) override;
    Ref shuffle(IrType vector, Ref a, Ref b, IrType result,
                const std::vector<uint32_t>& mask) override;
    Ref phi(IrType type, const std::vector<std::pair<Ref, std::string>>& incoming) override;
    Ref call(const Callee& callee, const std::vector<Ref>& arguments, Ref sret) override;
    Ref call_indirect(const Callee& signature, Ref target, const std::vector<Ref>& arguments,
                      Ref sret) override;
    Ref vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
               const std::vector<uint64_t>& words) override;
    Ref function_address(const Callee& callee) override;
    void br(const std::string& target) override;
    void cond_br(Ref condition, const std::string& yes, const std::string& no) override;
    void cond_br_weighted(Ref condition, const std::string& yes, const std::string& no,
                          uint32_t yes_weight, uint32_t no_weight) override;
    void switch_(IrType type, Ref value, const std::string& otherwise,
                 const std::vector<std::pair<Ref, std::string>>& cases) override;
    void ret(IrType type, Ref value) override;
    void ret_void() override;
    void unreachable() override;

  private:
    // The spelling a Ref points at; a default Ref is a lowering bug.
    const std::string& spelling(Ref ref) const;
    Ref make(std::string operand);
    // `  %vN = <instruction_text>`; the new temporary.
    Ref instruction(const std::string& instruction_text);
    Ref call_text(const Callee& callee, const std::string& target,
                  const std::vector<Ref>& arguments, Ref sret);
    void line(const std::string& instruction_text);
    void frame_line(const std::string& instruction_text);
    IrTypes& types;
    std::string datalayout, triple;
    // Mach-O has no COMDATs: a `linkonce_odr` definition there carries none.
    bool comdats;
    std::ostringstream type_defs, globals, declarations, code, frame, body;
    // Every operand's spelling; a deque keeps the addresses Refs hold.
    std::deque<std::string> strings;
    std::unordered_map<std::string, Ref> interned;
    // Deduplicated `!{!"branch_weights", i32 tw, i32 fw}` metadata nodes, emitted at finish().
    std::map<std::pair<uint32_t, uint32_t>, size_t> branch_weight_ids;
    std::vector<std::pair<uint32_t, uint32_t>> branch_weights;
    // 64-bit: temporaries number per function, but a function may be any size.
    uint64_t temporary = 0;
};

// Lowers CGU `cgu` of `partition` (codegen/cgu.hpp) into `sink` (crux::llvm_ir passes a
// TextSink, lower_to_llvm an LlvmSink); `types` (fresh per CGU) owns every IR type the sink
// sees. Returns what was emitted (IrCounts).
IrCounts lower(const Program& program, const Partition& partition, size_t cgu,
               const LoweringOptions& options, IrTypes& types, Sink& sink);
} // namespace crux::lowering
