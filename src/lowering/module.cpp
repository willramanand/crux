#include "lowering/backend.hpp"

namespace coval::lowering {
void Backend::emit_drop(const Type& type) {
    fn.restart_temps();
    const auto& name = drop_names.at(type.name);
    module.code << "define internal void @" << name << "(ptr %object) {\n";
    open_function(name, types.void_type());
    const auto object = fn.parameter("%object", ir(type));
    // coval_note_drop(label) under --trace-resources.
    auto note = [&] {
        auto label_text = Value{types.ptr(), type_label(type)};
        fn.call(module.callee("coval_note_drop"), {label_text});
    };
    if (type.form == Type::Owner) {
        auto payload = fn.load(object);
        drop_at(*type.element, Addr::assume(payload, ir(*type.element)));
        auto label_text = Value{types.ptr(), type_label(*type.element)};
        fn.call(module.callee("coval_deallocate"), {payload, label_text});
    } else if (type.form == Type::Optional) {
        auto tag = fn.field(object, 0);
        auto active = fn.load(tag);
        auto yes = label(), end = label();
        fn.br(active, yes, end);
        begin(yes);
        auto payload = fn.field(object, 1);
        drop_at(*type.element, payload);
        jump(end);
        begin(end);
    } else if (type.traits && type.traits->enumeration) {
        if (options.trace_resources && type.form != Type::Result) {
            note();
        }
        const auto& enumeration = *program.enumerations->at(type.name);
        auto tag_pointer = fn.field(object, 0);
        auto tag = fn.load(tag_pointer);
        auto end = label(), invalid = label();
        std::vector<std::pair<Value, std::string>> variants;
        variants.reserve(enumeration.variants.size());
        for (size_t v = 0; v < enumeration.variants.size(); ++v) {
            variants.emplace_back(fn.integer(types.i32(), std::to_string(v)), label());
        }
        fn.switch_(tag, invalid, variants);
        begin(invalid);
        fn.unreachable();
        for (size_t v = 0; v < enumeration.variants.size(); ++v) {
            begin(variants[v].second);
            const auto& fields = enumeration.variants[v].fields;
            for (size_t f = fields.size(); f > 0; --f) {
                if (fields[f - 1].type.needs_cleanup()) {
                    auto pointer = fn.field(object, v + 1, f - 1);
                    drop_at(fields[f - 1].type, pointer);
                }
            }
            jump(end);
        }
        begin(end);
    } else {
        if (options.trace_resources) {
            note();
        }
        const auto& structure = *program.structures->at(type.name);
        if (structure.destructor) {
            const auto& link = structure.destructor->link_name;
            fn.call(module.callee(link), {Arg(object, types)});
        }
        for (size_t field = structure.fields.size(); field > 0; --field) {
            const auto& member = structure.fields[field - 1];
            if (member.type.needs_cleanup()) {
                auto pointer = fn.field(object, field - 1);
                drop_at(member.type, pointer);
            }
        }
    }
    fn.ret();
    close_function();
}
Backend::Backend(const Program& program, const LoweringOptions& options)
    : program(program), options(options) {
    // The runtime (runtime/panic.c); run() prints these declarations.
    auto ptr = types.ptr(), i32 = types.i32(), none = types.void_type();
    module.declare({"coval_panic", none, {ptr, ptr, i32, i32}, {}, {}});
    module.declare({"coval_allocate", ptr, {types.i64(), ptr, ptr, i32, i32}, {}, {}});
    module.declare({"coval_deallocate", none, {ptr, ptr}, {}, {}});
    module.declare({"coval_note_drop", none, {ptr}, {}, {}});
}
std::string Backend::run() {
    declare_types();
    // Every signature first, so calls and drop helpers find their callee before its definition.
    for (size_t index : program.order) {
        for (const auto& f : program.units[index]->module.functions) {
            module.declare(signature(f));
        }
    }
    for (size_t index : program.order) {
        const auto& unit = *program.units[index];
        source = unit.source;
        declare_constants(unit);
        source_global =
            module.global("@.source." + std::to_string(index), "private unnamed_addr constant",
                          types.array(source->path.size() + 1, types.i8()),
                          "c\"" + llvm_bytes(source->path) + "\"");
        for (const auto& f : unit.module.functions) {
            current_result = f.result;
            fn.restart_temps();
            owned_temporary_id = 0;
            scratch_id = 0;
            spare_scratch.clear();
            taken_scratch.clear();
            statement_slots.clear();
            locals.clear();
            owned_temporaries.clear();
            deferred_calls.clear();
            matches.clear();
            pending_temporaries.clear();
            scopes = {{}};
            begin_function(f);
            if (options.type_fault) {
                // Fault injection: an i64 stored through a pointer to i32 must never print.
                fn.store(fn.integer(types.i64(), "0"), fn.stack_slot("%coval.fault", types.i32()));
            }
            statement(*f.body);
            if (!fn.ended()) {
                cleanup_from(0);
                if (f.result.name == "void") {
                    fn.ret();
                } else {
                    fn.unreachable();
                }
            }
            close_function();
        }
    }
    emit_entry_point();
    for (size_t i = 0; i < drop_types.size(); ++i) {
        // Emitting a child helper can grow the queue.
        auto type = drop_types[i];
        emit_drop(type);
    }
    return "; Coval typed value lowering; runtime checks precede optimization\n" +
           std::string("target triple = \"") + program.target->llvm_triple + "\"\n" +
           module.globals.str() + "\ndeclare void @coval_panic(ptr, ptr, i32, i32) noreturn\n" +
           "declare ptr @coval_allocate(i64, ptr, ptr, i32, i32)\n"
           "declare void @coval_deallocate(ptr, ptr)\n"
           "declare void @coval_note_drop(ptr)\n" +
           module.declarations.str() + "\n" + module.code.str();
}
} // namespace coval::lowering

namespace coval {
std::string llvm_ir(const Program& program, const LoweringOptions& options) {
    return lowering::Backend(program, options).run();
}
} // namespace coval
