#include "lowering/backend.hpp"

namespace coval::lowering {
void Backend::emit_drop(const Type& type) {
    fn.restart_temps();
    code << "define internal void @" << drop_names.at(type.name) << "(ptr %object) {\n";
    open_function(drop_names.at(type.name), types.void_type());
    if (type.form == Type::Owner) {
        auto payload = instruction("load ptr, ptr %object");
        drop_at(*type.element, payload);
        line("call void @coval_deallocate(ptr " + payload + ", ptr " + type_label(*type.element) +
             ")");
    } else if (type.form == Type::Optional) {
        auto tag = instruction("getelementptr " + ty(type) + ", ptr %object, i32 0, i32 0");
        auto active = instruction("load i1, ptr " + tag);
        auto yes = label(), end = label();
        std::string branch = "br i1 ";
        branch += active;
        branch += ", label %";
        branch += yes;
        branch += ", label %";
        branch += end;
        line(branch);
        begin(yes);
        auto payload = instruction("getelementptr " + ty(type) + ", ptr %object, i32 0, i32 1");
        drop_at(*type.element, payload);
        jump(end);
        begin(end);
    } else if (type.traits && type.traits->enumeration) {
        if (options.trace_resources && type.form != Type::Result) {
            line("call void @coval_note_drop(ptr " + type_label(type) + ")");
        }
        const auto& enumeration = *program.enumerations->at(type.name);
        auto tag_pointer = instruction("getelementptr " + ty(type) + ", ptr %object, i32 0, i32 0");
        auto tag = instruction("load i32, ptr " + tag_pointer);
        auto end = label(), invalid = label();
        std::vector<std::string> variants;
        std::string dispatch = "switch i32 ";
        dispatch += tag;
        dispatch += ", label %";
        dispatch += invalid;
        dispatch += " [";
        for (size_t v = 0; v < enumeration.variants.size(); ++v) {
            variants.push_back(label());
            dispatch += " i32 " + std::to_string(v) + ", label %" + variants.back();
        }
        dispatch += " ]";
        line(dispatch);
        begin(invalid);
        line("unreachable");
        for (size_t v = 0; v < enumeration.variants.size(); ++v) {
            begin(variants[v]);
            const auto& fields = enumeration.variants[v].fields;
            for (size_t f = fields.size(); f > 0; --f) {
                if (fields[f - 1].type.needs_cleanup()) {
                    auto pointer =
                        instruction("getelementptr " + ty(type) + ", ptr %object, i32 0, i32 " +
                                    std::to_string(v + 1) + ", i32 " + std::to_string(f - 1));
                    drop_at(fields[f - 1].type, pointer);
                }
            }
            jump(end);
        }
        begin(end);
    } else {
        if (options.trace_resources) {
            line("call void @coval_note_drop(ptr " + type_label(type) + ")");
        }
        const auto& structure = *program.structures->at(type.name);
        if (structure.destructor) {
            line("call void @" + structure.destructor->link_name + "(ptr %object)");
        }
        for (size_t field = structure.fields.size(); field > 0; --field) {
            const auto& member = structure.fields[field - 1];
            if (member.type.needs_cleanup()) {
                auto pointer =
                    instruction("getelementptr " + ty(type) + ", ptr %object, i32 0, i32 " +
                                std::to_string(field - 1));
                drop_at(member.type, pointer);
            }
        }
    }
    line("ret void");
    close_function();
}
Backend::Backend(const Program& program, const LoweringOptions& options)
    : program(program), options(options) {
    // The runtime (runtime/panic.c); run() prints these declarations.
    auto ptr = types.ptr(), i32 = types.i32();
    module.declare({"coval_panic", types.void_type(), {ptr, ptr, i32, i32}, {}, {}});
}
std::string Backend::run() {
    declare_types();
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
            pooled_places.clear();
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
                line(f.result.name == "void" ? "ret void" : "unreachable");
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
           globals.str() + "\ndeclare void @coval_panic(ptr, ptr, i32, i32) noreturn\n" +
           "declare ptr @coval_allocate(i64, ptr, ptr, i32, i32)\n"
           "declare void @coval_deallocate(ptr, ptr)\n"
           "declare void @coval_note_drop(ptr)\n" +
           declarations.str() + "\n" + code.str();
}
} // namespace coval::lowering

namespace coval {
std::string llvm_ir(const Program& program, const LoweringOptions& options) {
    return lowering::Backend(program, options).run();
}
} // namespace coval
