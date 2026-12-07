// The Sink that builds LLVM objects through the C API (fast-builds P1b step 10a-2): the same
// checked instruction stream TextSink prints becomes an LLVMModuleRef, so cruxc can skip the
// textual round trip. Read docs/architecture/fast-builds-p1b-capi-audit.md for the walls this
// handles (W1-W5, D27, D28).
#pragma once

#include "codegen/llvm_api.hpp"
#include "crux.hpp"
#include "lowering/sink.hpp"
#include "target.hpp"

#include <array>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>

namespace crux {
class LlvmSink final : public lowering::Sink {
  public:
    // Builds module `name` in `context` (one context per built module: a named struct in a shared
    // context would be renamed `%T.0`, W5). The datalayout and triple come from `target` and are
    // set before the first instruction (W4). `keep_names` names every value as TextSink spells it
    // (`%v3`, slots, labels; the sink_check mode, D22); otherwise the context discards local names
    // (LLVMContextSetDiscardValueNames).
    LlvmSink(const LlvmApi& api, LLVMContextRef context, const std::string& name,
             const TargetDescription& target, bool keep_names);
    ~LlvmSink() override;
    LlvmSink(const LlvmSink&) = delete;
    LlvmSink& operator=(const LlvmSink&) = delete;
    // The built module, now owned by the caller (the sink no longer disposes it).
    LLVMModuleRef take();

    void named_type(lowering::IrType named_struct, lowering::IrType struct_body) override;
    lowering::Ref global(const std::string& name, const std::string& linkage, lowering::IrType type,
                         const lowering::Init& init) override;
    lowering::Ref external_global(const std::string& name, lowering::IrType type,
                                  bool dllimport) override;
    lowering::Ref static_storage(const std::string& name, lowering::IrType type,
                                 const lowering::Init* init, bool writable, uint64_t align,
                                 lowering::ThreadLocal tls) override;
    void declare(const lowering::Callee& callee) override;
    void declare_external(const lowering::Callee& callee) override;
    void entry_point(const lowering::Callee& main, const lowering::Attributes& attributes,
                     const lowering::StartupHooks& hooks) override;
    void test_entry_point(const std::vector<lowering::Callee>& tests, const std::string& list,
                          const lowering::Attributes& attributes) override;
    void bench_entry_point(const std::vector<lowering::Callee>& benches, const std::string& list,
                           const lowering::Attributes& attributes) override;
    void fuzz_entry_point(const lowering::Callee& target,
                          const lowering::Attributes& attributes) override;
    void define(const std::string& linkage, const lowering::Callee& callee,
                const std::vector<lowering::Parameter>& parameters,
                const lowering::Attributes& attributes) override;
    void open(const std::string& name, lowering::IrType result) override;
    void close() override;
    void begin(const std::string& label) override;
    lowering::Ref parameter(const std::string& name) override;
    lowering::Ref frame_alloca(const std::string& slot, lowering::IrType type) override;
    void frame_store(lowering::Ref value, lowering::IrType type, lowering::Ref dest) override;
    lowering::Ref integer(lowering::IrType type, const std::string& digits) override;
    lowering::Ref floating(lowering::IrType type, const std::string& bits) override;
    lowering::Ref poison(lowering::IrType type) override;
    lowering::Ref boolean(bool value) override;
    std::optional<bool> known_bool(lowering::Ref value) const override;
    lowering::Ref load(lowering::IrType type, lowering::Ref from) override;
    void store(lowering::IrType type, lowering::Ref value, lowering::Ref dest) override;
    lowering::Ref load_access(lowering::IrType type, lowering::Ref from, unsigned align,
                              bool is_volatile) override;
    lowering::Ref null_pointer() override;
    void store_access(lowering::IrType type, lowering::Ref value, lowering::Ref dest,
                      unsigned align, bool is_volatile) override;
    lowering::Ref atomic_load(lowering::IrType type, lowering::Ref from, unsigned align,
                              lowering::AtomicOrder order) override;
    void atomic_store(lowering::IrType type, lowering::Ref value, lowering::Ref dest,
                      unsigned align, lowering::AtomicOrder order) override;
    lowering::Ref atomic_rmw(lowering::AtomicRmw op, lowering::IrType type, lowering::Ref dest,
                             lowering::Ref value, unsigned align,
                             lowering::AtomicOrder order) override;
    lowering::Ref cmpxchg(lowering::IrType type, lowering::Ref dest, lowering::Ref expected,
                          lowering::Ref desired, unsigned align, lowering::AtomicOrder success,
                          lowering::AtomicOrder failure, bool weak) override;
    void fence(lowering::AtomicOrder order, bool single_thread) override;
    void black_box_barrier(lowering::Ref pointer) override;
    lowering::Ref gep(lowering::IrType source, lowering::Ref base,
                      const std::vector<std::pair<lowering::IrType, lowering::Ref>>& indices,
                      bool inbounds) override;
    bool folded(lowering::Ref value) const override;
    lowering::Ref icmp(lowering::Pred pred, lowering::IrType type, lowering::Ref a,
                       lowering::Ref b) override;
    lowering::Ref fcmp(lowering::FPred pred, lowering::IrType type, lowering::Ref a,
                       lowering::Ref b) override;
    lowering::Ref select(lowering::IrType type, lowering::Ref condition, lowering::Ref a,
                         lowering::Ref b) override;
    lowering::Ref binary(lowering::BinOp op, lowering::IrType type, lowering::Ref a,
                         lowering::Ref b) override;
    lowering::Ref fneg(lowering::IrType type, lowering::Ref a) override;
    lowering::Ref cast(lowering::CastOp op, lowering::IrType from, lowering::Ref value,
                       lowering::IrType to) override;
    lowering::Ref extract(lowering::IrType aggregate, lowering::Ref value, size_t index) override;
    lowering::Ref insert(lowering::IrType aggregate, lowering::Ref value,
                         lowering::IrType element_type, lowering::Ref element,
                         size_t index) override;
    lowering::Ref extract_element(lowering::IrType vector, lowering::Ref value,
                                  lowering::Ref index) override;
    lowering::Ref insert_element(lowering::IrType vector, lowering::Ref value,
                                 lowering::Ref element, lowering::Ref index) override;
    lowering::Ref shuffle(lowering::IrType vector, lowering::Ref a, lowering::Ref b,
                          lowering::IrType result, const std::vector<uint32_t>& mask) override;
    lowering::Ref phi(lowering::IrType type,
                      const std::vector<std::pair<lowering::Ref, std::string>>& incoming) override;
    lowering::Ref call(const lowering::Callee& callee, const std::vector<lowering::Ref>& arguments,
                       lowering::Ref sret) override;
    lowering::Ref call_indirect(const lowering::Callee& callee, lowering::Ref target,
                                const std::vector<lowering::Ref>& arguments,
                                lowering::Ref sret) override;
    lowering::Ref vtable(const std::string& name, bool comdat,
                         const std::vector<lowering::Callee>& slots,
                         const std::vector<uint64_t>& words) override;
    lowering::Ref function_address(const lowering::Callee& callee) override;
    void br(const std::string& target) override;
    void cond_br(lowering::Ref condition, const std::string& yes, const std::string& no) override;
    void cond_br_weighted(lowering::Ref condition, const std::string& yes, const std::string& no,
                          uint32_t yes_weight, uint32_t no_weight) override;
    void switch_(lowering::IrType type, lowering::Ref value, const std::string& otherwise,
                 const std::vector<std::pair<lowering::Ref, std::string>>& cases) override;
    void ret(lowering::IrType type, lowering::Ref value) override;
    void ret_void() override;
    void unreachable() override;

    // Debug info (H1.1, D75). enable_debug() before lowering turns the hooks on: one compile unit
    // per module (CodeView or DWARF 5 per target, D287 module flags), take() finalizes it.
    void enable_debug(LoweringOptions::Debug level);
    void debug_file(const std::string& directory, const std::string& file) override;
    void debug_function(const std::string& name, const std::string& link_name, size_t line,
                        const lowering::DebugSignature& signature) override;
    void debug_artificial(const std::string& link_name) override;
    void debug_variable(const std::string& name, size_t line, size_t column,
                        const lowering::DebugType& type, lowering::Ref storage,
                        unsigned argument) override;
    void location(size_t line, size_t column) override;
    void scope_open(size_t line, size_t column) override;
    void scope_close() override;

  private:
    // The current position in the innermost scope, on the instruction builder (and the frame
    // builder, whose slots take the function's declaration position).
    void apply_location();
    // An artificial subprogram for `function` (drop helper, `main` shim): line 0, every
    // instruction located there.
    void artificial_subprogram(LLVMValueRef function, const std::string& link_name);
    // The DI node of `type`, cached per CU by its key (H1.2a).
    LLVMMetadataRef debug_type(const lowering::DebugType& type);
    std::map<std::string, LLVMMetadataRef> di_types;
    // H1.2b recursive types: composites being built, and their forward declarations
    // (replaceable composites, replaced by the finished node).
    std::set<std::string> di_open;
    std::map<std::string, LLVMMetadataRef> di_forwards;
    LLVMDIBuilderRef di = nullptr;
    LLVMMetadataRef di_unit = nullptr, di_file = nullptr, di_subroutine = nullptr;
    LLVMDWARFEmissionKind di_kind = LLVMDWARFEmissionLineTablesOnly;
    std::map<std::pair<std::string, std::string>, LLVMMetadataRef> di_files;
    // Subprogram, then the open lexical blocks; empty outside a function with debug info.
    std::vector<LLVMMetadataRef> di_scopes;
    LLVMMetadataRef frame_location = nullptr;
    unsigned di_line = 0, di_column = 0;
    bool codeview = false;
    // Mach-O has no COMDATs: `linkonce_odr` alone becomes a weak_def and ld64 keeps one copy.
    bool comdats = true;
    // What a Ref points at (D27): the LLVM value, and the constant spelling TextSink's known_bool
    // reads (`true` / `1` -> true, `false` / `0` -> false). Recorded at creation, never read back
    // from the value: the IRBuilder folds constant operands, so a folded `icmp` is a ConstantInt
    // that TextSink would still print as `%vN` and known_bool must not answer for (W1a). Raw
    // LLVMValueRefs cannot be Refs either: constants are uniqued, so two Refs would compare equal.
    struct Record {
        LLVMValueRef value;
        std::optional<bool> literal;
        // W1b, recorded at creation for the same reason: an integer() constant (TextSink spells
        // digits), a global / function / null (TextSink spells `@..` / `null`), and a GEP
        // TextSink spells as a constant expression (folded()).
        bool integer = false;
        bool address = false;
        bool folded_gep = false;
    };
    lowering::Ref make(LLVMValueRef value, std::optional<bool> literal = std::nullopt);
    lowering::Ref make_address(LLVMValueRef value);
    // The LLVM value of an operand this sink made.
    LLVMValueRef value(lowering::Ref ref) const;
    // Hands every label referenced but never begun to the current function, so the module frees
    // it (the ICE path: close() throwing, or the sink destroyed mid-function).
    void adopt_unbegun();
    LLVMTypeRef type(lowering::IrType type);
    LLVMValueRef function(const lowering::Callee& callee);
    LLVMBasicBlockRef block(const std::string& label);
    LLVMValueRef init_value(lowering::IrType type, const lowering::Init& init);
    LLVMValueRef floating_value(lowering::IrType type, const std::string& bits);
    // The name of the next instruction result: `vN` as TextSink numbers it (counted even when
    // the IRBuilder folds the instruction away), or "" when names are discarded.
    const char* temporary_name();
    void named(LLVMValueRef built);
    // `%x` / `@x` -> `x` when names are kept, else "".
    const char* local_name(const std::string& spelled);
    unsigned attribute_kind(const char* name);
    LLVMAttributeRef enum_attribute(lowering::Attribute attribute);
    LLVMAttributeRef named_attribute(const char* name);
    // Adds `attributes` at `index` of a function (call == nullptr) or of a call site.
    void add_attributes(LLVMValueRef function, LLVMValueRef call, unsigned index,
                        const lowering::Attributes& attributes);
    // The signature's own attributes: result, sret (`noalias sret(T)`), per-parameter.
    void add_signature_attributes(LLVMValueRef function, LLVMValueRef call,
                                  const lowering::Callee& callee);
    // Places the frame builder after the last entry-block slot instruction.
    void position_frame();

    const LlvmApi& api;
    LLVMContextRef context;
    LLVMModuleRef module = nullptr;
    LLVMBuilderRef builder = nullptr, frame_builder = nullptr;
    bool keep_names;
    std::deque<Record> records;
    std::unordered_map<const lowering::IrTypeNode*, LLVMTypeRef> types;
    std::unordered_map<std::string, unsigned, StringHash, std::equal_to<>> attribute_kinds;
    std::array<LLVMAttributeRef, 16> enum_attr_cache{};
    unsigned attr_byval = 0, attr_align = 0, attr_alignstack = 0, attr_deref = 0, attr_sret = 0;
    std::unordered_map<std::string, LLVMValueRef, StringHash, std::equal_to<>> functions_by_name;
    unsigned prof_kind = 0;
    std::map<std::pair<uint32_t, uint32_t>, LLVMValueRef> branch_weights;
    // The function being built: its parameters by spelled name, its labels (a label is created
    // detached on first reference and appended at begin), its entry block and last slot
    // instruction.
    LLVMValueRef current = nullptr;
    LLVMBasicBlockRef entry = nullptr;
    LLVMValueRef frame_end = nullptr;
    std::unordered_map<std::string, lowering::Ref, StringHash, std::equal_to<>> parameters;
    std::unordered_map<std::string, std::pair<LLVMBasicBlockRef, bool>, StringHash, std::equal_to<>>
        labels;
    uint64_t temporary = 0;
    std::string name_buffer;
};

// Lowers CGU `cgu` of `partition` (codegen/cgu.hpp) into a new module of `context` through an
// LlvmSink (`keep_names`: as above);
// `counts`, when given, receives what lowering emitted. Declared here, not in crux.hpp, which
// does not see the LLVM C API types.
LLVMModuleRef lower_to_llvm(const Program& program, const Partition& partition, size_t cgu,
                            const LoweringOptions& options, LLVMContextRef context, bool keep_names,
                            lowering::IrCounts* counts = nullptr);
} // namespace crux
