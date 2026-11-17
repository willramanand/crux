#pragma once

// Internal to src/lowering: the typed LLVM IR emitter behind coval::llvm_ir().
#include "lowering/ir.hpp"

namespace coval::lowering {
std::string ty(const Type& t);

class Backend {
    Source* source = nullptr;
    const Program& program;
    Type current_result;
    bool trace_resources;
    std::string source_global;
    std::ostringstream globals, declarations, code;
    std::set<std::string> intrinsics;
    int temporary = 0, label_id = 0, message_id = 0;
    bool ended = false;
    std::string current;
    std::vector<std::pair<std::string, std::string>> loops;
    struct ResourceSlot {
        std::string pointer, flag;
        Type type;
    };
    struct CleanupAction {
        ResourceSlot resource;
        const Stmt* deferred = nullptr;
        CleanupAction(ResourceSlot resource) : resource(std::move(resource)) {}
        explicit CleanupAction(const Stmt* deferred) : deferred(deferred) {}
    };
    struct DeferredSlot {
        std::string flag;
        std::vector<std::string> arguments;
    };
    std::vector<std::vector<CleanupAction>> scopes;
    std::map<const Stmt*, DeferredSlot> deferred_calls;
    struct MatchSlot {
        std::string pointer, flag;
        std::vector<std::vector<std::string>> fields;
    };
    std::map<const Expr*, MatchSlot> matches;
    std::vector<size_t> loop_scopes;
    std::map<const Expr*, ResourceSlot> owned_temporaries;
    std::vector<ResourceSlot> pending_temporaries;
    std::map<std::string, std::string> drop_names, type_labels;
    std::vector<Type> drop_types;
    int owned_temporary_id = 0;

    // ir.cpp: instruction stream, labels, runtime guards.
    std::string temp();
    std::string label();
    void line(const std::string& text);
    void begin(const std::string& name);
    void jump(const std::string& target);
    std::string instruction(const std::string& text);
    void guard(const std::string& failure, const std::string& category, Span span);

    // types.cpp: named type declarations, constants, resource labels.
    std::string type_label(const Type& type);
    std::string drop_name(const Type& type);
    void declare_types();
    void declare_constants(const Unit& unit);

    // abi.cpp: function signatures, parameter prologue, process entry point.
    void begin_function(const Function& f);
    void emit_entry_point();

    // statements.cpp: scopes, cleanup, defer, allocas, statements.
    static std::string live(int symbol);
    ResourceSlot local_resource(int symbol, const Type& type);
    void drop_at(const Type& type, const std::string& pointer);
    void guarded_drop(const ResourceSlot& resource);
    void cleanup_from(size_t depth);
    void cleanup_deferred(const Stmt& st);
    void flush_temporaries();
    void consume(const Expr& e);
    void expression_allocas(const Expr& e);
    void allocas(const Stmt& st);
    void statement(const Stmt& st);

    // expressions.cpp: places, values, casts, arithmetic, match.
    std::string address(const Expr& e);
    std::pair<std::string, std::string> array_storage(const Expr& base);
    std::string cast(const std::string& value, const Type& from, const Type& to, Span span);
    std::string arithmetic(const Expr& e, const std::string& a, const std::string& b);
    std::string expression(const Expr& e);
    std::string expression_value(const Expr& e);
    std::string matching(const Expr& e);

    // module.cpp: drop helper synthesis.
    void emit_drop(const Type& type);

  public:
    explicit Backend(const Program& program, bool trace_resources);
    std::string run();
};
} // namespace coval::lowering
