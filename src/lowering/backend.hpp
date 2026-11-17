#pragma once

// Internal to src/lowering: the typed LLVM IR emitter behind coval::llvm_ir().
#include "lowering/builder.hpp"
#include "lowering/ir.hpp"

namespace coval::lowering {
// The IR type of a Coval type, interned in `types`.
IrType ir_type(IrTypes& types, const Type& t);

class Backend {
    Source* source = nullptr;
    const Program& program;
    Type current_result;
    LoweringOptions options;
    // The current unit's path, for panics.
    Addr source_global;
    // The module's types and text, and the function being emitted (block, temporaries, labels,
    // entry-block slots).
    IrTypes types;
    ModuleBuilder module{types};
    FunctionBuilder fn{types, module};
    std::ostringstream &globals = module.globals, &declarations = module.declarations,
                       &code = module.code;
    std::set<std::string> intrinsics;
    int message_id = 0;
    std::vector<std::pair<std::string, std::string>> loops;
    struct ResourceSlot {
        Addr pointer, flag;
        Type type;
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
    };
    std::map<int, Local> locals;
    std::vector<std::vector<CleanupAction>> scopes;
    std::map<const Stmt*, DeferredSlot> deferred_calls;
    struct MatchSlot {
        Addr pointer, flag;
        std::vector<std::vector<Addr>> fields;
    };
    std::map<const Expr*, MatchSlot> matches;
    std::vector<size_t> loop_scopes;
    std::map<const Expr*, ResourceSlot> owned_temporaries;
    std::vector<ResourceSlot> pending_temporaries;
    std::map<std::string, std::string> drop_names, type_labels;
    std::vector<Type> drop_types;
    int owned_temporary_id = 0, scratch_id = 0;
    // Scratch slots by IR type that hold nothing live: free for the next scratch().
    std::map<std::string, std::vector<std::string>> spare_scratch;
    // Scratch slots in use, as (IR type, slot), in the order taken. A statement or a scalar
    // expression hands back every slot taken since it began (release_scratch), since nothing
    // reads a scratch copy after its statement ends or its scalar result is computed.
    std::vector<std::pair<std::string, std::string>> taken_scratch;
    // Pooled memory slots that live until the end of the statement that took them: match
    // scrutinees, `if let` and arm bindings, checker temporaries. A scalar expression never
    // frees them early, since its result may point into one. They share the scratch spare pool.
    std::vector<Addr> statement_slots;
    // Constant array literals by type + value text, each emitted once per module.
    std::map<std::string, std::string> array_constants;

    // ir.cpp: function framing, instruction stream, labels, runtime guards, memory helpers.
    // Starts the body of `name` (its header already written); `result` is what it returns.
    void open_function(const std::string& name, IrType result);
    void close_function();
    // Migration bridge (counted by scripts/check_lowering_escapes.py, gone at step 9): the
    // address of a `type` at a pointer that untyped callers pass as text.
    Addr bridge(const std::string& pointer, const Type& type);
    std::string temp();
    std::string label();
    void line(const std::string& text);
    void begin(const std::string& name);
    void jump(const std::string& target);
    std::string instruction(const std::string& text);
    void guard(const std::string& failure, const std::string& category, Span span);
    void copy(const std::string& dest, const std::string& from, const Type& type);
    void zero(const std::string& dest, const Type& type);
    void transfer(const std::string& dest, const std::string& from, const Type& type);
    std::string member(const Type& type, const std::string& base, size_t index,
                       std::optional<size_t> inner = std::nullopt);
    std::string scratch(const Type& type);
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
    std::string type_label(const Type& type);
    std::string drop_name(const Type& type);
    // types.cpp: the IR type of a Coval type, its spelling, and its allocation size as an LLVM
    // constant expression.
    IrType ir(const Type& t);
    std::string ty(const Type& t);
    std::string size_of(const Type& t);
    void declare_types();
    void declare_constants(const Unit& unit);

    // abi.cpp: internal calling convention, signatures, prologue, calls, returns, entry point.
    // Scalars pass as SSA values. Memory values without an array inside and at most
    // `direct_limit` bytes of storage_layout() pass Direct (first-class SSA at the boundary only);
    // every other memory value passes Indirect: a `ptr noalias` to a fresh caller copy the callee
    // owns, and results through a first `ptr noalias sret` parameter. An Indirect parameter the
    // callee cannot write (immutable binding, nothing to drop) is also `readonly captures(none)`.
    // 32 bytes measured best on the aggregate kernels (A/B of 0 / 16 / 32, PERFORMANCE.md).
    enum class Passing { Scalar, Direct, Indirect };
    static constexpr uint64_t direct_limit = 32;
    Passing passing(const Type& type) const;
    // Where the current function builds its result: `%ret` (sret) or `%retslot` (Direct).
    std::string result_slot;
    // The IR signature of `f`; run() registers every one before any body is lowered.
    Callee signature(const Function& f);
    void begin_function(const Function& f);
    // Calls `f` with arguments already evaluated to IR operands; an Indirect result is
    // written into `dest`, otherwise the SSA result (or nothing for void) is returned.
    std::string invoke(const Expr& f, const std::vector<Arg>& operands, const Addr& dest);
    // Evaluates the arguments of `call` in order (a Direct load or an Indirect copy each), then
    // consumes them.
    std::vector<Arg> operands(const Expr& call);
    // operands() + invoke() for a call expression; the Indirect argument copies, owned by the
    // callee and dead once it returns, become spare scratch.
    std::string call_value(const Expr& call, const std::string& dest);
    // Flushes temporaries, runs every cleanup, and returns the value built in `result_slot`.
    void finish_return();
    void emit_entry_point();

    // statements.cpp: local slots, scopes, cleanup, defer, statements.
    static std::string live(int symbol);
    ResourceSlot local_resource(int symbol, const Type& type);
    void local_slot(int symbol, const Type& type);
    void statement_local(int symbol, const Type& type);
    const ResourceSlot& owned_temporary(const Expr& e, bool pooled = true);
    void drop_at(const Type& type, const Addr& pointer);
    void guarded_drop(const ResourceSlot& resource);
    void cleanup_from(size_t depth);
    void cleanup_deferred(const Stmt& st);
    void flush_temporaries();
    void consume(const Expr& e);
    void discard(const Expr& e);
    // Lowers `st` (lower_statement), then frees the scratch slots it took.
    void statement(const Stmt& st);
    void lower_statement(const Stmt& st);

    // expressions.cpp: places, values, casts, arithmetic, match.
    // Sized arrays, structs, enums, results and optionals live in memory: built in place,
    // copied with memcpy.
    bool memory(const Type& type) const;
    std::string view(const Expr& e);
    std::string field(const Expr& e);
    void into(const Expr& e, const std::string& dest);
    void construct(const Expr& e, const std::string& dest);
    std::optional<std::string> constant_text(const Expr& e);
    std::string address(const Expr& e);
    std::pair<std::string, std::string> array_storage(const Expr& base);
    std::string cast(const std::string& value, const Type& from, const Type& to, Span span);
    std::string arithmetic(const Expr& e, const std::string& a, const std::string& b);
    std::string expression(const Expr& e);
    std::string expression_value(const Expr& e);
    const MatchSlot& match_slot(const Expr& e, const Enumeration& enumeration);
    // Branching values: a memory-typed result is written into `dest`; otherwise the SSA value
    // (a phi for `match` and `??`) is returned.
    std::string matching(const Expr& e, const std::string& dest = {});
    std::string coalesce(const Expr& e, const std::string& dest = {});
    std::string attempt(const Expr& e, const std::string& dest = {});

    // module.cpp: drop helper synthesis.
    void emit_drop(const Type& type);

  public:
    Backend(const Program& program, const LoweringOptions& options);
    std::string run();
};
} // namespace coval::lowering
