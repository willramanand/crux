#pragma once

// Internal to src/lowering: the typed LLVM IR emitter behind crux::llvm_ir().
#include "arch_intrinsics.hpp"
#include "codegen/cgu.hpp"
#include "lowering/builder.hpp"
#include "lowering/ir.hpp"
#include "lowering/sink.hpp"

#include <optional>
#include <set>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace crux::lowering {
// The IR type of a Crux type, interned in `types`.
IrType ir_type(IrTypes& types, const Program& program, const Type& t);

// Lowers one CGU (codegen/cgu.hpp): its functions, the drop helpers they need, the named types,
// constants and external declarations they touch, and the entry point when the CGU holds unit 0.
class Backend {
    Source* source = nullptr;
    const Program& program;
    const Partition& partition;
    const Cgu& cgu;
    Type current_result;
    LoweringOptions options;
    // The current unit's path, for panics.
    Addr source_global;
    // The module's types, the sink the instructions go to (textual IR or LLVM objects), the
    // module level of the builder, and the function being emitted (block, labels, entry-block
    // slots).
    IrTypes& types;
    Sink& sink;
    ModuleBuilder module{types, sink};
    FunctionBuilder fn{types, module};
    // One panic message global per category per module (`@.panic.Pxxxx`).
    std::unordered_map<std::string, Addr, TransparentStringHash, std::equal_to<>> panic_messages;
    // D931: target features asked by float_rounding / float_fma, cached per CGU.
    std::unordered_map<std::string, bool, TransparentStringHash, std::equal_to<>> native_features;
    // L3 (D638): `@.assert.<n>` message globals, one per assert site in the CGU.
    size_t assert_messages = 0;
    struct LoopTarget {
        std::string exit, next;
        bool* exit_used = nullptr;
        bool* next_used = nullptr;
    };
    std::vector<LoopTarget> loops;
    // Addr is trivially copyable now, so the implicit copy assignment is noexcept, while
    // Type's by-value `operator=` copies (and may throw bad_alloc) at the call.
    // NOLINTNEXTLINE(bugprone-exception-escape)
    // D110: drop flags of the fields move local.f.. can take out of a local, by field path;
    // a set flag means moved out (they start clear, as fn.flag() slots do).
    using MovedFlags = std::vector<std::pair<std::vector<size_t>, Addr>>;
    struct ResourceSlot {
        Addr pointer, flag;
        Type type;
        MovedFlags moved = {};
    };
    struct CleanupAction {
        ResourceSlot resource;
        const Stmt* deferred = nullptr;
        CleanupAction(ResourceSlot resource) : resource(std::move(resource)) {}
        explicit CleanupAction(const Stmt* deferred) : deferred(deferred) {}
    };
    struct DeferredSlot {
        Addr flag;
        std::vector<Addr> arguments;
        // Where an Indirect result without cleanup lands, shared by every exit's emission.
        Addr result;
    };
    // A local symbol's slot (its own `%sN`, a pooled statement slot, or an Indirect parameter)
    // and, when it needs cleanup, its drop flag.
    struct Local {
        Addr slot, live;
        MovedFlags moved = {};
    };
    // The function being lowered's partial-move paths (Function::partial_moves).
    const std::vector<std::pair<int, std::vector<size_t>>>* partial_moves = nullptr;
    std::unordered_map<int, Local> locals;
    std::vector<std::vector<CleanupAction>> scopes;
    std::unordered_map<const Stmt*, DeferredSlot> deferred_calls;
    struct MatchSlot {
        Addr pointer, flag;
        std::vector<std::vector<Addr>> fields;
    };
    std::unordered_map<const Expr*, MatchSlot> matches;
    std::vector<size_t> loop_scopes;
    std::unordered_map<const Expr*, ResourceSlot> owned_temporaries;
    std::vector<ResourceSlot> pending_temporaries;
    std::unordered_map<std::string, std::string, TransparentStringHash, std::equal_to<>> drop_names;
    // RF2.d.6 F-044 (D1092): per unit index, the path global the drop glue's linear-field check
    // names (drop glue lowers outside any function's unit).
    std::unordered_map<size_t, Addr> drop_sources;
    size_t linear_checks = 0;
    void linear_field_check(const Structure& structure, const Addr& object);
    // Resource type name -> its label global (`@.resource_type.N`).
    std::unordered_map<std::string, Addr, TransparentStringHash, std::equal_to<>> type_labels;
    // Names of the program's structs and enums: the Named types memory() keeps in memory.
    // Shared read-only from Partition::memory_names (built once per program in partition()).
    const std::unordered_set<std::string_view>& memory_names;
    // Phase 7B: per-CGU memo for Named types (keyed by canonical TypeName string, transparent
    // lookup).
    std::unordered_map<std::string, IrType, TransparentStringHash, std::equal_to<>> ir_named_cache;
    mutable std::unordered_map<std::string, uint8_t, TransparentStringHash, std::equal_to<>>
        passing_named_cache;
    std::vector<Type> drop_types;
    // d3 slice 6 (D754): `fn(A): R` -> `&Fn` thunk names, each emitted once per module (queue).
    std::set<std::string> fn_thunks;
    std::vector<std::pair<std::string, Callee>> fn_thunk_queue;
    // H7.5: vendor intrinsic thunks (lowering/arch.cpp), each emitted once per module (queue).
    std::set<std::string> vendor_thunks;
    std::vector<std::pair<const ArchIntrinsic*, long long>> vendor_queue; // row, immediate
    // d4 slice 4 (D756): `own FnOnce` slot-0 thunks: name -> (closure fn, env type).
    struct OnceThunk {
        std::string name, closure;
        Type env;
    };
    std::set<std::string> once_thunks;
    std::vector<OnceThunk> once_thunk_queue;
    // RF1.i (D-C376): the whole-program (O2) CGU lowers a function only once something reaches
    // it. Not yet reached: link name -> cgu.fns index; the first reference (a ModuleBuilder::callee
    // miss) declares it and appends it to lower_queue, which run() drains to a fixed point.
    std::unordered_map<std::string_view, size_t> lazy_pending;
    // lower_queue indexes cgu.fns, then imports (at cgu.fns.size() + i).
    std::vector<size_t> lower_queue;
    // P2 a3 (D-P2.30, Partition::cross_unit_inline): bodies of other CGUs this one lowers too, on
    // first reference: a small callee as an `internal` copy (`copies`; LLVM drops it once
    // inlined), a generic instance no own function placed as its own `linkonce_odr` copy (its
    // owner may have inlined and dropped it).
    std::vector<CguFunction> imports;
    std::unordered_set<const Function*> copies;
    bool import_body(const Function& f);
    // R4d d2 / G0.3 A3 (xpkg-inline.md C5): the address of `name` as a `fn(..)` pointer. An
    // optional copy (a visible function copied for inlining) is emitted under its own symbol, so
    // the pointer names the original definition: the same in every CGU.
    Value function_pointer(const std::string& name);
    // P2 a4: the link name of each function of another unit a reference resolved to (copied or
    // called), in first-use order. The build cache keys the CGU on what codegen/cgu.hpp
    // copied_from answers for each (build_cache.hpp copy_key).
    std::vector<std::string> cross_unit_callees;
    uint64_t owned_temporary_id = 0, scratch_id = 0; // per function; 64-bit, cannot overflow
    // Scratch slots by IR type that hold nothing live: free for the next scratch().
    std::unordered_map<IrType, std::vector<Addr>, IrTypeHash> spare_scratch;
    // Scratch slots in use, in the order taken. A statement or a scalar expression hands back
    // every slot taken since it began (release_scratch), since nothing reads a scratch copy after
    // its statement ends or its scalar result is computed.
    std::vector<Addr> taken_scratch;
    // Pooled memory slots that live until the end of the statement that took them: match
    // scrutinees, `if let` and arm bindings, checker temporaries. A scalar expression never
    // frees them early, since its result may point into one. They share the scratch spare pool.
    std::vector<Addr> statement_slots;
    // Constant array literals by type + value text, each emitted once per module.
    std::unordered_map<std::string, Addr, TransparentStringHash, std::equal_to<>> array_constants;
    // String literal bytes (NUL-terminated globals), each emitted once per module (R2 step 3),
    // alongside their global symbol name (VG G4 Caller records).
    std::unordered_map<std::string, std::pair<Addr, std::string>, TransparentStringHash,
                       std::equal_to<>>
        text_constants;
    // VG G4 (std::source::Caller): distinct static call-site records emitted per site.
    size_t caller_counter = 0;
    // UA-11: runtime reflection annotation tables emitted only for queried (T, A) pairs.
    size_t reflect_ann_counter = 0;
    // R6a.9f `w"..."` literals by UTF-8 text: the UTF-16 global + its unit count.
    std::unordered_map<std::string, std::pair<Addr, size_t>, TransparentStringHash, std::equal_to<>>
        wide_constants;
    // L4 `@build::embed_dir`: empty slice backing global + emitted array table counter.
    std::optional<Addr> embed_dir_empty;
    size_t embed_dir_constants = 0;
    // R4d d1: the `&T` -> `&I` vtables by symbol, each emitted once per module.
    std::unordered_map<std::string, Addr, TransparentStringHash, std::equal_to<>> vtables;
    // Module constants by link name: the CGU's own units' (internal), then imported ones copied
    // on first use (private, D34).
    std::unordered_map<std::string, Addr, TransparentStringHash, std::equal_to<>> constants;

    // ir.cpp: function framing, labels, runtime guards, memory helpers. All IR goes through `fn`
    // and `module`, which check every operand's type.
    void close_function();
    std::string label();
    void begin(const std::string& name);
    void jump(const std::string& target);
    void guard(const Value& failure, const std::string& category, Span span);
    // H3.3a: P0004 when `value` does not fit the bitfield place `dest` (no-op elsewhere).
    void bit_range(const Value& value, const Addr& dest, Span span);
    // H2.4a (D581): P0008 checks, emitted only with options.unsafe_checks. `aligned` panics when
    // `pointer` is not aligned for `pointee` (no IR when its alignment is 1); `nonzero` when the
    // address is 0 (pointer makers into `T*`).
    void aligned(const Value& pointer, const Type& pointee, Span span);
    void nonzero(const Value& pointer, Span span);
    // H2.4b (D686): address overflow of `op` (add / sub / offset) by `count` elements, overlap
    // of copy_nonoverlapping, view length beyond isize::MAX bytes.
    void offset_checked(const Value& base, IrType element, const Value& count,
                        const std::string& op, Span span);
    void disjoint(const Value& origin, const Value& dest, const Value& bytes, Span span);
    // `count` elements of `element` span more than isize::MAX bytes -> trap `category`: a view
    // length (H2.4b, D587: "P0008.slice") or a copy / fill count (H2.6, D688: "P0008.overflow").
    void byte_span_checked(const Value& count, IrType element, const std::string& category,
                           Span span);
    // Set while lowering a `&raw` operand: no access, so `*p` there is not alignment-checked.
    // Every value sub-expression (expression() / into()) clears it for its own extent.
    bool raw_place = false;
    // R4c c7: the target of `a op= b` lowered as an operator method call; its PlaceValue
    // operand (the old value of `a`) reads here.
    std::optional<Addr> compound_place;
    // c7 slice 4: the place of a value-first `a[i] op= b` (Stmt::value_first); its address is taken
    // when the PlaceValue operand is first read, after the right operand ran.
    const Expr* compound_late = nullptr;
    struct ValueScope {
        bool& flag;
        bool saved;
        explicit ValueScope(bool& f) : flag(f), saved(f) {
            flag = false;
        }
        ~ValueScope() {
            flag = saved;
        }
        ValueScope(const ValueScope&) = delete;
        ValueScope& operator=(const ValueScope&) = delete;
    };
    // Debug info (H1.1): the instructions that follow come from the byte `at`; a no-op when
    // debug is off. Returns the position it replaced (restore with locate()).
    std::pair<size_t, size_t> locate_at(size_t at);
    void locate(std::pair<size_t, size_t> position);
    bool debug() const {
        return options.debug != LoweringOptions::Debug::None;
    }
    // The current debug position (0, 0 = none yet in this function).
    std::pair<size_t, size_t> debug_position{0, 0};
    // Restores the enclosing position when an expression's lowering returns, so an operation
    // after its operands carries its own position, not its last operand's.
    struct DebugRestore {
        Backend& backend;
        std::pair<size_t, size_t> saved;
        bool active;
        DebugRestore(Backend& b, size_t at)
            : backend(b), saved(b.debug_position), active(b.debug()) {
            if (active) {
                b.locate_at(at);
            }
        }
        ~DebugRestore() {
            if (active) {
                backend.locate(saved);
            }
        }
        DebugRestore(const DebugRestore&) = delete;
        DebugRestore& operator=(const DebugRestore&) = delete;
    };
    // H1.2a (debug_types.cpp): the debug description of `type` (cached per CGU by identity;
    // aliases keep their spelling), and the record of a parameter (`argument` 1-based) or local
    // (0) declared at byte `at`, living at `storage`. No-op below debug = full.
    std::shared_ptr<const DebugType> debug_type(const Type& type);
    void debug_variable(const std::string& name, size_t at, const Type& type, Ref storage,
                        unsigned argument);
    std::map<std::string, std::shared_ptr<const DebugType>> debug_types;
    // Structs / enums being described (H1.2b): a recursive use becomes a Forward to the entry.
    std::map<std::string, const DebugType*> debug_types_open;
    void copy(const Addr& dest, const Addr& from);
    void zero(const Addr& dest);
    void transfer(const Addr& dest, const Addr& from, const Type& type);
    Addr scratch(const Type& type);
    // Returns the scratch slots taken after the first `mark` to the spare pool.
    void release_scratch(size_t mark);
    Addr spare_slot(IrType type);
    Addr statement_slot(const Type& type);
    // Returns the statement slots taken after the first `mark`; throws if a drop still reads one
    // or any pointer derived from one (same root).
    void release_statement_slots(size_t mark);
    // The slot of a local symbol: pooled for statement-scoped memory locals, else `%sN`.
    const Addr& place(int symbol) const;

    // types.cpp: named type declarations, constants, resource labels.
    // The label global a resource's allocation / drop notes carry (its type name as bytes).
    Addr type_label(const Type& type);
    std::string drop_name(const Type& type);
    // types.cpp: the IR type of a Crux type and its spelling.
    IrType ir(const Type& t);
    std::string ty(const Type& t);
    // IrTypes::on_named: registers and declares the body of a struct or enum the CGU touches
    // (an enum is `{ i32, {variant 0 fields}, ... }`, a struct `{field, ...}`).
    void define_named(IrType named);
    void declare_constants(const Unit& unit);
    // H4.3: defines the statics of every unit this CGU owns (Cgu::statics).
    void define_statics();
    Addr static_storage(const GlobalDeclaration& g, bool define);
    // The global of the module constant `link_name`; an imported one is copied into this CGU
    // as a `private constant` on first use.
    const Addr& constant(const std::string& link_name);
    // D34: `hidden` (external) for a function other CGUs may call (`pub` or a destructor), else
    // `internal`; everything is `internal` in the whole-program CGU.
    std::string linkage(const Function& f) const;

    // abi.cpp: internal calling convention, signatures, prologue, calls, returns, entry point.
    // Scalars pass as SSA values. Memory values without an array inside and at most
    // `direct_limit` bytes of storage_layout() pass Direct: one scalar parameter per leaf
    // (IrTypes::leaves; same registers LLVM gives a first-class aggregate), results as a
    // first-class SSA value;
    // every other memory value passes Indirect: a `ptr noalias` to a fresh caller copy the callee
    // owns, and results through a first `ptr noalias sret` parameter. An Indirect parameter the
    // callee cannot write (immutable binding, nothing to drop) is also `readonly captures(none)`.
    // 32 bytes measured best on the aggregate kernels (A/B of 0 / 16 / 32, PERFORMANCE.md).
    enum class Passing { Scalar, Direct, Indirect };
    static constexpr uint64_t direct_limit = 32;
    Passing passing(const Type& type) const;
    // How a result of `type` returns: Direct ones needing more than `direct_result_leaves`
    // 8-byte register words go Indirect (sret); a leaf takes ceil(size / 8) words, so an i128
    // leaf counts 2 (int128.md D47). x86-64 returns at most 3 integer registers and LLVM demotes a
    // larger first-class result to a hidden sret pointer anyway; spelling it out keeps the
    // call and the `ret` FastISel-selectable (fast-builds step 6 (d)). 3 is the x86-64 integer
    // case only: AArch64 returns up to 8 leaves in x0-x7 and float leaves in XMM / v registers,
    // so the limit should become per target (fast-builds step 6 follow-ups).
    static constexpr size_t direct_result_leaves = 3;
    Passing returning(const Type& type);
    // Where the current function builds its result: `%ret` (sret) or `%retslot` (Direct).
    Addr result_slot;
    // The result goes through the sret pointer `%ret` (result_slot) rather than `%retslot`.
    bool result_indirect = false;
    // The IR signature of `f`; run() registers the CGU's own before any body is lowered, and a
    // call into another CGU registers its callee's on first use (ModuleBuilder::resolve).
    // A bool parameter (a Scalar one or an `i1` leaf of a Direct one) passes as `i8 zeroext`
    // and a bool result returns as `zeroext i1`: the register contract of C `bool` (clang:
    // `i1 zeroext` both ways, Windows and Linux x86-64), but FastISel cannot lower an `i1`
    // call argument even with `zeroext` and misses a plain `ret i1` (fast-builds step 6b).
    Callee signature(const Function& f);
    // R6a.1: an `extern C` / `export C` fn's C-convention signature (c_abi.cpp).
    Callee c_signature(const Function& f);
    Callee c_variadic_call(const Callee& declared, const Expr& call, size_t first_extra);
    // R6a.6 (c_abi.cpp): how a C parameter / result of `type` crosses on this target.
    // `registers` (SysV only): the argument registers still free, consumed by this element.
    struct CRegisters {
        unsigned integer = 0, sse = 0;
    };
    // H6.1: `rule` = the signature's ABI rule (c_aggregate_rule(target, abi)).
    CPass c_pass(const Type& type, bool result, CRegisters* registers, CAggregateRule rule);
    CPass sysv_pass(const Type& type, bool result, CRegisters* registers);
    CPass aapcs64_pass(const Type& type, bool result);
    // clang isHomogeneousAggregate over a record: 1-4 members of one floating / vector base
    // (`x86` = Windows x64 vectorcall bases: f16 / bf16 / f32 / f64, 128 / 256 / 512-bit Simd;
    // else AAPCS64: floats, 64 / 128-bit Simd). `fields` = the literal shape, one per member.
    struct Homogeneous {
        IrType base;
        uint64_t members = 0;
        std::vector<IrType> fields;
    };
    std::optional<Homogeneous> homogeneous(const Type& type, bool x86);
    std::vector<CPass> vectorcall_params(const Function& f); // H6.1b, per parameter
    Value c_load_coerced(const CPass& how, const Value& base, unsigned align);
    void c_store_coerced(const CPass& how, const Value& value, const Value& base, unsigned align);
    // The callee of a direct call to an `extern C` / `export C` fn, else null.
    const Callee* c_callee(const Expr& call);
    // R6a.7: the C signature of each `extern C fn(..)` pointer type a call goes through, keyed
    // by the type's display (HX1.5: not by the call `Expr*`, which a freed and reused node or a
    // shared generic body could alias).
    std::unordered_map<std::string, Callee> c_pointer_callees;
    // H9.1a: the own signature of each variadic C call (its extra arguments differ per call).
    std::unordered_map<const Expr*, Callee> c_variadic_callees;
    Value c_high_half(const Value& base);
    void c_arguments(const CPass& how, const Addr& copy, std::vector<Arg>& out);
    void c_store_parts(const CPass& how, const Value& lo, const Value* hi, const Addr& dest);
    void c_store_result(const CPass& how, const Value& value, const Addr& dest);
    Value c_load_result(const CPass& how, const Addr& slot);
    // R6a.6: the current function's C result rule (Coerce -> `%retslot` loaded as the integer).
    CPass c_result = {};
    // A bool argument widened for the call: `i8 0` / `i8 1` for a constant, else a `zext`.
    Value widen_bool(const Value& value);
    void begin_function(const Function& f);
    // Calls `f` with arguments already evaluated to IR operands; an Indirect result is
    // written into `dest`, otherwise the SSA result (or nothing for void) is returned.
    Value invoke(const Expr& f, const std::vector<Arg>& operands, const Addr& dest);
    // Evaluates the arguments of `call` in order (a Direct load or an Indirect copy each), then
    // consumes them.
    std::vector<Arg> operands(const Expr& call);
    // operands() + invoke() for a call expression; the Indirect argument copies, owned by the
    // callee and dead once it returns, become spare scratch.
    Value call_value(const Expr& call, const Addr& dest);
    // D787: a call of a projection (inline_projection) whose callee unit is the caller's or one
    // it imports (so the CGU key covers the body): the arguments in order, then the body read
    // from them in place, no call. nullopt = an ordinary call.
    std::optional<Value> inline_call(const Expr& call);
    const Function* projection_callee(const std::string& link_name);
    // The unit whose function is being lowered, the projections reachable from it by link
    // name (nullptr = none; reset per unit) and the inline nesting (no debug locations inside:
    // the body's spans index another file).
    size_t current_unit = SIZE_MAX;
    std::unordered_map<std::string, const Function*> projections;
    int inlining = 0;
    // Flushes temporaries, runs every cleanup, and returns the value built in `result_slot`.
    void finish_return();
    // The value finish_return() returns from `%retslot` (Direct results only).
    Value direct_result();
    void emit_entry_point();

    // statements.cpp: local slots, scopes, cleanup, defer, statements.
    static std::string live(int symbol);
    ResourceSlot local_resource(int symbol, const Type& type);
    void local_slot(int symbol, const Type& type);
    void statement_local(int symbol, const Type& type);
    const ResourceSlot& owned_temporary(const Expr& e, bool pooled = true);
    void drop_at(const Type& type, const Addr& pointer);
    void guarded_drop(const ResourceSlot& resource);
    void destructured_drop(int symbol, const Type& type);
    // D110: per-field drop flags for a local some move local.f.. takes fields out of.
    void moved_slots(int symbol);
    // Drops the value at pointer (the local's subvalue at prefix), skipping fields moved out.
    void partial_drop(const Type& type, const Addr& pointer, std::vector<size_t>& prefix,
                      const MovedFlags& moved);
    // The fields at or below prefix are initialised again: their moved flags clear.
    void reset_moved(int symbol, const std::vector<size_t>& prefix = {});
    // `move place`: the source local, or the moved field's flag, no longer owns the value.
    void moved_out(const Expr& place);
    // `local.f..` (field accesses only, from a local) -> the local and the field path.
    static bool field_chain(const Expr& place, int& symbol, std::vector<size_t>& path);
    void cleanup_from(size_t depth);
    void cleanup_deferred(const Stmt& st);
    void flush_temporaries();
    void consume(const Expr& e);
    void discard(const Expr& e);
    // Lowers `st` (lower_statement), then frees the scratch slots it took.
    void statement(const Stmt& st);
    void lower_statement(const Stmt& st);

    // async.cpp (R9 steps 4 + 6): the operation constructor, the state-machine poll and the
    // frame's flagged drop glue.
    struct AsyncFrame {
        const Function* body = nullptr;
        Addr state, poll_slot;
        Value cx;
        Passing passing = Passing::Scalar;
        std::map<int, Local> slots;
        std::vector<std::string> resumes;
        std::vector<bool> begun;
        struct Declared {
            std::string name;
            size_t at = 0;
            Type type;
            Ref storage;
        };
        std::vector<Declared> declared;
        size_t next_state = 0;
        bool done = false;
    };
    std::optional<AsyncFrame> async_frame;
    // The IR result of `f`: an async fn returns its operation.
    static const Type& lowered_result(const Function& f);
    void lower_async_constructor(const Function& f);
    void lower_async_poll(const Function& p);
    // A body local the frame holds: binds locals[symbol] to its frame slot.
    bool async_local(int symbol);
    void async_return();
    void async_complete();
    void async_return_statement(const Stmt& st);
    void await_binding(const Stmt& st);
    void yield_binding(size_t k, const Expr& operand);
    void drop_async_frame(const Structure& op, const Addr& object);

    // expressions.cpp: places, values, casts, arithmetic, match.
    // Sized arrays, structs, enums, results and optionals live in memory: built in place,
    // copied with memcpy.
    bool memory(const Type& type) const;
    Addr view(const Expr& e);
    Addr field(const Expr& e);
    void into(const Expr& e, const Addr& dest);
    void construct(const Expr& e, const Addr& dest);
    void repeat(const Expr& e, const Addr& dest);
    std::optional<Init> constant_init(const Expr& e);
    // The shared read-only global of a non-zero constant array literal, else nullopt.
    std::optional<Addr> array_constant(const Expr& e);
    Addr address(const Expr& e);
    // The referent of reference expression `reference`, typed `type` (the IR erases it).
    Addr referent(const Expr& reference, const Type& type);
    std::pair<Addr, Value> array_storage(const Expr& base);
    // An optional of `type` at `optional`: {i1 tag, payload}, or one pointer word with a null
    // niche (H4.2c, D889, Type::null_niche: the payload is the word itself, None = null).
    Value optional_present(const Addr& optional, const Type& type);
    Addr optional_payload(const Addr& optional, const Type& type);
    // Stores None, or Some(`pointer`) when `present` (a niche optional stores null for None).
    void optional_none(const Addr& dest, const Type& type);
    void optional_pointer(const Addr& dest, const Type& type, const Value& present,
                          const Value& pointer);
    std::optional<Init> const_annotation_init(const Expr& e);
    Value subslice(const Expr& e);
    // H2.2a `p.add(n)` .. `p.cast<U>()` (Expr::PointerMethod). `present`: the D588 null test of a
    // `T*?` result (wrapping_* / with_addr), set when non-null.
    Value pointer_method(const Expr& e, Value* present);
    // H4.2 `Atomic<T>` ops / fences (text `atomic.<op>`, link_name the orderings, cast_type T):
    // one atomic instruction. compare_exchange* writes its `T fails T` into `dest`.
    Value atomic_operation(const Expr& e, const Addr* dest);
    // H7.1 integer bit / byte methods (text `int.<op>`, cast_type the integer type): LLVM
    // ctpop / ctlz / cttz / fshl / fshr / bswap / bitreverse; `*_bytes` go through memory.
    Value int_method(const Expr& e);
    Value float_method(const Expr& e);
    void float_sin_cos(const Expr& e, const Addr& dest);
    // H7.8 `std::math::fast` (src/lowering/math_fast.cpp; text `fast.<op>`, cast_type f32 or
    // Simd<f32, N>): inline polynomial IR, no FMA, no libm. `cosine` receives sin_cos's cos.
    Value fast_math(const Expr& e, Value* cosine = nullptr);
    void fast_sin_cos(const Expr& e, const Addr& dest);
    // H7.8 float Simd `v.sin()` ..: the scalar correctly rounded crux_math_* call per lane.
    Value simd_lane_math(const Expr& e, std::string_view op, const Value& v);
    static bool simd_lane_math_op(std::string_view op);
    // D931: floor / ceil / trunc / round and fma of an f32 / f64 scalar or `<N x T>` without a
    // libm call (x86-64 below SSE4.1 / FMA lowers the llvm intrinsics to `floor` / `fma`).
    bool target_native(std::string_view feature);
    Value float_rounding(std::string_view op, const Value& x);
    Value float_fma(const Value& a, const Value& b, const Value& c);
    // H7.3 Simd<T, N> (src/lowering/simd.cpp): lane-wise operators, `simd.<op>` methods, the
    // expected-type literal and `to_array` into an array place.
    Value simd_arithmetic(const Expr& e, const Value& x, const Value& y);
    Value simd_unary(const Expr& e, const Value& a);
    Value simd_literal(const Expr& e);
    Value simd_method(const Expr& e);
    void simd_to_array(const Expr& e, const Addr& dest);
    Value lane_integer(IrType type, const std::string& digits);
    Value any_lane(const Value& mask);
    Value lanes_wide(const Value& v, const Type& t);
    Value lanes_narrow(const Value& v, const Type& t);
    Value lane_intrinsic(const std::string& name, const std::vector<Value>& arguments);
    Value lane_fold(const Expr& e, const Value& v, const std::string& op);
    Value checked_reduce_add(const Expr& e, const Value& v);
    Value simd_memory(const Expr& e, const Value* stored);
    // H2.3b: memory::bitcast / transmute / zeroed / read_from (the value, an SSA load of the
    // target IR type) and bytes_of[_mut] (a {ptr, len} view); empty when `e` is none of them.
    std::optional<Value> byte_operation(const Expr& e);
    // Producers return the value with the IR type of the instruction that made it; expression()
    // checks it against the Crux type (void: no value).
    // `bound`: the operand is known to lie in [0, bound] (known_bound); a target holding
    // that range needs no P0004 check.
    Value cast(const Value& value, const Type& from, const Type& to, Span span,
               std::optional<Wide> bound = std::nullopt);
    // R4d d1: `&T` -> `&I` (a Cast with dyn_interface): {data pointer, this module's vtable}.
    Value interface_reference(const Expr& coercion);
    // R4d d4 slice 3 (D753): frees an `own Fn(..)` {env, vtable}: the vtable drop slot (null =
    // no cleanup) on the env, then crux_deallocate by the size / align slots (D828 layout).
    // d4 slice 4 (D756): `drop` false after an `own FnOnce(..)` call (slot 0 consumed the env):
    // free only.
    void release_owned_closure(const Value& fat, bool drop = true);
    // d4 slice 4 (D756): vtable slot 0 of a closure as `own FnOnce(..)`: `(ptr env, A..): R`
    // that consumes the env behind the pointer. A body-FnOnce closure fn (env by value) gets
    // the env loaded from the box (an Indirect env is passed as the box itself); an Fn / FnMut
    // one is called with the pointer, then the env is dropped in place. Either way the caller
    // only frees the box after the call.
    std::string once_thunk(const Type& env, const std::string& closure);
    void emit_once_thunk(const OnceThunk& thunk);
    // d3 slice 6 (D754): the `(ptr env, A..): R` thunk that calls the `fn(A): R` pointer stored
    // at env (vtable slot 0 of `&p` as `&Fn`); named after the IR signature, defined once.
    std::string fn_pointer_thunk(const Type& pointer);
    void emit_fn_pointer_thunk(const std::string& name, const Callee& target);
    const Callee& vendor_thunk(const ArchIntrinsic& row, long long immediate);
    void emit_vendor_thunk(const ArchIntrinsic& row, long long immediate);
    Value vendor_call(const Expr& e);
    // Slot `index` of a `count`-slot vtable `table` (`&I` / `&Fn(..)` / `own Fn(..)`).
    Value vtable_slot(const Value& table, std::size_t count, std::size_t index);
    // The trace label of a `new` block of `payload`: its type, or one shared `closure` label for
    // a closure env (an `own Fn(..)` frees it without knowing the env type).
    Addr box_label(const Type& payload);
    // R4d d1: a call through vtable slot `call.dyn_slot` of its `&I` receiver.
    Value dynamic_call(const Expr& call, const std::vector<Arg>& operands, const Addr& dest);
    // R4d d2: a call through the `fn(..)` pointer args[0].
    Value pointer_call(const Expr& call, const std::vector<Arg>& operands, const Addr& dest);
    Value arithmetic(const Expr& e, const Value& a, const Value& b);
    Value expression(const Expr& e);
    Value expression_value(const Expr& e);
    // A string literal as a StringView {ptr, len} over a private constant (R2 step 3),
    // and its cached @.text.N global name / caller location global (VG G4).
    std::string text_global_name(const std::string& bytes);
    Addr caller_location(const Expr& e);
    Value text_view(const std::string& bytes);
    Value wide_text_view(const std::string& bytes);
    Value embed_dir_view(const Expr& e);
    const MatchSlot& match_slot(const Expr& e, const Enumeration& enumeration);
    // Branching values: a memory-typed result is written into `dest`; otherwise the SSA value
    // (a phi for `match` and `??`) is returned.
    Value match_expression(const Expr& e, const Addr& dest = {});
    Value matching(const Expr& e, const Addr& dest = {});
    Value matching_struct(const Expr& e, const Addr& dest = {});
    Value matching_values(const Expr& e, const Addr& dest = {});
    void arm_statements(const MatchArm& arm);
    void never_arm(const Expr& value);
    Addr match_field_path(Addr base, const std::vector<size_t>& path, size_t from = 0);
    void test_match_fields(const MatchArm& arm, const Addr& base, bool variant_payload,
                           const std::string& pass_label, const std::string& fail_label);
    void match_guard(const MatchArm& arm, size_t arm_index,
                     const std::vector<ResourceSlot>& outer_temporaries,
                     std::map<size_t, std::string>& retries);
    Value coalesce(const Expr& e, const Addr& dest = {});
    Value attempt(const Expr& e, const Addr& dest = {});
    // `try new T { .. }` (RF1.l): crux_try_allocate; null -> drop the payload, return the error.
    Value attempt_new(const Expr& e, const Addr& dest);

    // module.cpp: drop helper synthesis.
    void emit_drop(const Type& type);

  public:
    Backend(const Program& program, const Partition& partition, size_t cgu,
            const LoweringOptions& options, IrTypes& types, Sink& sink);
    ~Backend();
    Backend(const Backend&) = delete;
    Backend& operator=(const Backend&) = delete;
    void run();
    const IrCounts& counts() const {
        return module.counts();
    }
    // P2 a4: every function of another unit this CGU referenced (cross_unit_callees), sorted.
    std::vector<std::string> take_cross_unit_callees();
};
} // namespace crux::lowering
