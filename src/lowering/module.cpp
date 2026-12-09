#include "lowering/backend.hpp"
#include "summary.hpp"

#include <cctype>

namespace crux::lowering {
namespace {
// G0.3 A3 (C5): appended to the symbol of an optional cross-unit copy (import_body).
constexpr char copy_suffix[] = ".copy";
} // namespace
std::string Backend::fn_pointer_thunk(const Type& pointer) {
    Function shape;
    shape.result = *pointer.element;
    for (const auto& param : *pointer.params) {
        crux::Parameter p{};
        p.type = param;
        shape.parameters.push_back(std::move(p));
    }
    shape.link_name = "fnptr";
    auto target = signature(shape);
    // Named after the IR signature: pointers of one ABI share a thunk, and every CGU that
    // needs it defines the same body (linkonce, like drop glue).
    std::string name = "crux_fnthunk$" + target.result.text();
    const auto mangle = [&](const IrType& type) {
        name += '$';
        for (const char c : type.text()) {
            name += std::isalnum(static_cast<unsigned char>(c)) ? c : '_';
        }
    };
    // Attributes are part of the ABI (`zeroext` on a bool, backend.hpp): `fn(bool)` and
    // `fn(u8)` share an IR type but not a thunk, else one body calls with the other's contract.
    const auto attributes = [&](const Attributes& a) {
        if (!a.empty()) {
            name += '$' + attributes_text(a);
        }
    };
    mangle(target.sret ? target.sret : types.void_type());
    attributes(target.result_attributes);
    for (size_t i = 0; i < target.params.size(); ++i) {
        mangle(target.params[i]);
        if (target.pointees[i]) {
            mangle(target.pointees[i]);
        }
        if (i < target.param_attributes.size()) {
            attributes(target.param_attributes[i]);
        }
    }
    for (char& c : name) {
        c = std::isalnum(static_cast<unsigned char>(c)) || c == '$' ? c : '_';
    }
    if (fn_thunks.insert(name).second) {
        Callee thunk = target;
        thunk.name = name;
        thunk.symbol.clear(); // its own symbol, never the target's
        thunk.params.insert(thunk.params.begin(), types.ptr());
        thunk.pointees.insert(thunk.pointees.begin(), IrType());
        thunk.param_attributes.insert(thunk.param_attributes.begin(), Attributes{});
        module.declare(thunk);
        fn_thunk_queue.emplace_back(name, target);
    }
    return name;
}
void Backend::emit_fn_pointer_thunk(const std::string& name, const Callee& target) {
    std::vector<Parameter> parameters{{{}, "%env"}};
    for (size_t i = 0; i < target.params.size(); ++i) {
        parameters.push_back({{}, "%a" + std::to_string(i)});
    }
    fn.define(cgu.whole_program ? "internal" : "linkonce_odr hidden", module.callee(name),
              parameters, {});
    if (debug()) {
        sink.debug_artificial(name);
    }
    const auto pointer = fn.load(fn.parameter("%env", types.ptr()));
    std::vector<Arg> arguments;
    for (size_t i = 0; i < target.params.size(); ++i) {
        const auto arg_name = "%a" + std::to_string(i);
        if (target.pointees[i]) {
            arguments.emplace_back(fn.parameter(arg_name, target.pointees[i]), types);
        } else {
            arguments.emplace_back(fn.argument(arg_name));
        }
    }
    if (target.sret) {
        const auto dest = fn.parameter("%ret", target.sret);
        fn.call_indirect(target, pointer, arguments, &dest);
        fn.ret();
    } else if (const auto result = fn.call_indirect(target, pointer, arguments)) {
        fn.ret(*result);
    } else {
        fn.ret();
    }
    close_function();
}
std::string Backend::once_thunk(const Type& env, const std::string& closure) {
    std::string name = "crux_oncethunk$" + closure;
    if (once_thunks.insert(name).second) {
        // The env leads the closure fn's IR parameters: a pointer (Fn / FnMut), or the env
        // by value (body-FnOnce: one Scalar / Indirect parameter or its Direct leaves).
        Callee thunk = module.callee(closure);
        size_t lead = 1;
        const auto found = program.structures->find(env.name.str());
        if (found != program.structures->end() && found->second->closure_once &&
            passing(env) == Passing::Direct) {
            lead = types.leaves(ir(env)).size();
        }
        thunk.name = name;
        thunk.symbol.clear(); // its own symbol, never the copied closure's `.copy` (G0.3 A3)
        const auto drop_lead = [&](auto& list) {
            list.erase(list.begin(), std::next(list.begin(), static_cast<std::ptrdiff_t>(
                                                                 std::min(lead, list.size()))));
        };
        drop_lead(thunk.params);
        drop_lead(thunk.pointees);
        drop_lead(thunk.param_attributes);
        thunk.params.insert(thunk.params.begin(), types.ptr());
        thunk.pointees.insert(thunk.pointees.begin(), IrType());
        thunk.param_attributes.insert(thunk.param_attributes.begin(), Attributes{});
        thunk.foreign = false;
        module.declare(thunk);
        if (env.needs_cleanup()) {
            drop_name(env); // queued before the drop glue loop ends
        }
        once_thunk_queue.push_back({name, closure, env});
    }
    return name;
}
void Backend::emit_once_thunk(const OnceThunk& thunk) {
    const Callee target = module.callee(thunk.closure);
    const Callee& own = module.callee(thunk.name);
    std::vector<Parameter> parameters{{{}, "%env"}};
    for (size_t i = 1; i < own.params.size(); ++i) {
        parameters.push_back({{}, "%a" + std::to_string(i)});
    }
    fn.define(cgu.whole_program ? "internal" : "linkonce_odr hidden", own, parameters, {});
    if (debug()) {
        sink.debug_artificial(thunk.name);
    }
    const auto pointer = fn.argument("%env");
    const auto env = fn.parameter("%env", ir(thunk.env)); // the box holding the env
    const auto found = program.structures->find(thunk.env.name.str());
    const bool once = found != program.structures->end() && found->second->closure_once;
    std::vector<Arg> arguments;
    if (!once) {
        arguments.emplace_back(pointer);
    } else if (const auto how = passing(thunk.env); how == Passing::Direct) {
        for (auto& leaf : fn.load_leaves(env)) {
            arguments.emplace_back(leaf.type == types.i1() ? widen_bool(leaf) : leaf);
        }
    } else if (how == Passing::Indirect) {
        // The callee owns its by-value copy: the box itself serves (freed after, not dropped).
        arguments.emplace_back(env, types);
    } else {
        arguments.emplace_back(fn.load(env));
    }
    for (size_t i = 1; i < own.params.size(); ++i) {
        const auto arg_name = "%a" + std::to_string(i);
        if (own.pointees[i]) {
            arguments.emplace_back(fn.parameter(arg_name, own.pointees[i]), types);
        } else {
            arguments.emplace_back(fn.argument(arg_name));
        }
    }
    std::optional<Value> result;
    if (target.sret) {
        const auto dest = fn.parameter("%ret", target.sret);
        fn.call(target, arguments, &dest);
    } else {
        result = fn.call(target, arguments);
    }
    if (!once) {
        drop_at(thunk.env, env);
    }
    if (result) {
        fn.ret(*result);
    } else {
        fn.ret();
    }
    close_function();
}
// RF2.d.6 F-044 (D1092): a struct with a `drop fn` is not linear through an optional field
// holding a linear value (`cmd: Cmd?`); after its drop fn runs, a field still set stops the
// program with P0009 (a linear value must never be dropped silently).
void Backend::linear_field_check(const Structure& structure, const Addr& object) {
    const Function* destructor = structure.destructor;
    const Structure* owner = &structure;
    if (!destructor && structure.instance_of) {
        destructor = structure.instance_of->destructor;
        owner = structure.instance_of;
    }
    if (!destructor) {
        return;
    }
    for (size_t field = 0; field < structure.fields.size(); ++field) {
        const auto& member = structure.fields[field];
        if (member.type.form != Type::Optional || member.type.null_niche() ||
            !member.type.contains_linear()) {
            continue;
        }
        // The panic names the drop fn's site in its own unit.
        size_t index = program.units.size();
        for (size_t u = 0; u < program.units.size(); ++u) {
            if (program.units[u].get() == owner->generic_unit ||
                (!owner->generic_unit && program.units[u]->module.name == owner->module_name)) {
                index = u;
                break;
            }
        }
        if (index == program.units.size()) {
            continue; // no unit to name (never for a checked program)
        }
        const auto& unit = *program.units[index];
        auto& file = drop_sources[index];
        if (!file) {
            const auto path = remap_path(
                unit.runtime_path.empty() ? unit.source->path : unit.runtime_path, options.remap);
            const std::string src_sym = (cgu.std_instances || unit.shipped_std)
                                            ? "@.source.drop." + unit.module.name
                                            : "@.source.drop." + std::to_string(index);
            file = module.global(src_sym, "private unnamed_addr constant",
                                 types.array(path.size() + 1, types.i8()), Init::bytes(path));
        }
        const std::string message = "P0009: linear field '" + owner->name + "." + member.name +
                                    "' still set after its drop fn";
        const auto text = module.global(
            "@.panic.linear." + std::to_string(linear_checks++), "private unnamed_addr constant",
            types.array(message.size() + 1, types.i8()), Init::bytes(message));
        const auto [line, column] = unit.source->position(destructor->span.start);
        const auto active = fn.load(fn.field(fn.field(object, field), 0));
        fn.guard(active, text, file, line, column);
    }
}
void Backend::emit_drop(const Type& type) {
    const auto& name = drop_names.at(type.name);
    fn.define(cgu.whole_program ? "internal" : "linkonce_odr hidden", module.callee(name),
              {{{}, "%object"}}, {});
    if (debug()) {
        sink.debug_artificial(name);
    }
    const auto object = fn.parameter("%object", ir(type));
    // crux_note_drop(label) under --trace-resources.
    auto note = [&] {
        auto label_text = type_label(type).value(types);
        fn.call(module.callee("crux_note_drop"), {label_text});
    };
    if (type.owned_closure()) {
        release_owned_closure(fn.load(object));
    } else if ((type.form == Type::Array && type.length == 0) || type.null_niche()) {
        // Nothing to drop (H4.2c: a niche `T*?` is a plain word).
    } else if (type.form == Type::Array) {
        // DF.1a: elements drop in reverse index order (spec section 10 arrays), one loop
        // whatever N is.
        const auto i64 = types.i64();
        const auto last = fn.integer(i64, std::to_string(type.length - 1));
        fn.counter_loop(fn.integer(i64, std::to_string(type.length)), [&](const Value& step) {
            const auto index = fn.binary(BinOp::Sub, last, step);
            drop_at(*type.element, fn.element(object, index, true));
        });
    } else if (type.form == Type::Owner) {
        auto payload = fn.load(object);
        drop_at(*type.element, Addr::assume(payload, ir(*type.element)));
        auto label_text = box_label(*type.element).value(types);
        // R5.1a: the block's size + align pick the matching free (_aligned_free above 16).
        const auto held = ir(*type.element);
        fn.call(module.callee("crux_deallocate"),
                {payload, fn.size_of(held),
                 fn.integer(types.i64(), std::to_string(types.alignment(held))), label_text});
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
        // c5 slice 7 (D486): an enum's destructor runs before its payload drops.
        if (enumeration.destructor) {
            fn.call(module.callee(enumeration.destructor->link_name), {Arg(object, types)});
        } else if (enumeration.instance_of && enumeration.instance_of->destructor) {
            const auto link = instance_link_name(enumeration.instance_of->destructor->link_name,
                                                 enumeration.instance_args);
            fn.call(module.callee(link), {Arg(object, types)});
        }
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
        const auto& structure = *program.structures->at(type.name);
        if (options.trace_resources && !structure.tuple) {
            note();
        }
        if (structure.destructor) {
            const auto& link = structure.destructor->link_name;
            fn.call(module.callee(link), {Arg(object, types)});
        } else if (structure.instance_of && structure.instance_of->destructor) {
            // c5 slice 5: a generic struct's destructor, instantiated with the instance's args
            // (place_instances puts that instance in every CGU).
            const auto link = instance_link_name(structure.instance_of->destructor->link_name,
                                                 structure.instance_args);
            fn.call(module.callee(link), {Arg(object, types)});
        }
        linear_field_check(structure, object);
        if (structure.async_fn) {
            // R9 step 6 (D1061): cancellation = drop at any state: each frame slot drops only
            // while its flag says it holds a live value (zeroed frame = nothing live).
            drop_async_frame(structure, object);
        }
        for (size_t field = structure.fields.size(); field > 0 && !structure.async_fn; --field) {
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
Backend::Backend(const Program& program, const Partition& partition, size_t cgu,
                 const LoweringOptions& options, IrTypes& types, Sink& sink)
    : program(program), partition(partition), cgu(partition.cgus.at(cgu)), options(options),
      types(types), sink(sink), memory_names(partition.memory_names) {
    if (options.address_sanitizer) {
        // H1.5 (D81): the `asan` pass instruments only functions with `sanitize_address`.
        module.every_function.kinds.push_back(Attribute::SanitizeAddress);
    }
    if (options.thread_sanitizer) {
        // R8.2: the `tsan` pass instruments only functions with `sanitize_thread`.
        module.every_function.kinds.push_back(Attribute::SanitizeThread);
    }
    // H5.2: a non-default CPU / feature set marks every function (clang's shape), so the
    // per-function slot H7.4 reuses exists; the default configuration adds nothing.
    if (auto features = llvm_target_features(program.build); !features.empty()) {
        module.every_function.strings.emplace_back("target-cpu", llvm_target_cpu(program.build));
        module.every_function.strings.emplace_back("target-features", std::move(features));
    }
    // A CGU declares only the named types it touches, each on first use.
    types.on_named = [this](IrType named) { define_named(named); };
    // A call into another CGU declares the callee from its signature (fast-builds-p1c 12a).
    module.resolve = [this](const std::string& name) -> std::optional<Callee> {
        if (const auto lazy = lazy_pending.find(name); lazy != lazy_pending.end()) {
            // RF1.i (D-C376): first reference to a function of this CGU: define it after all.
            const size_t index = lazy->second;
            lazy_pending.erase(lazy);
            module.declare(signature(*this->cgu.fns[index].function));
            lower_queue.push_back(index);
            return std::nullopt; // registered here, so ModuleBuilder::callee finds it
        }
        const auto found = this->partition.functions.find(name);
        if (found == this->partition.functions.end()) {
            // R5.1b: the raw `std::memory` trio, declared on first use only (no IR in
            // programs that never call it).
            auto& ir_types = this->types;
            const auto p = ir_types.ptr(), i64 = ir_types.i64();
            if (name.starts_with("crux_math_")) {
                // H7.7 (D920): the correctly-rounded math members of builtins.a (runtime/math.cpp),
                // declared on first use: f32 names end in `f`; sincos writes through two pointers.
                const auto t = name.ends_with('f') ? ir_types.f32() : ir_types.f64();
                if (name.starts_with("crux_math_sincos")) {
                    return Callee{name, ir_types.void_type(), {t, p, p}, {}, {}};
                }
                if (name.starts_with("crux_math_hypot") || name.starts_with("crux_math_pow") ||
                    name.starts_with("crux_math_atan2")) {
                    return Callee{name, t, {t, t}, {}, {}};
                }
                if (name.starts_with("crux_math_fma")) {
                    return Callee{name, t, {t, t, t}, {}, {}}; // D931
                }
                return Callee{name, t, {t}, {}, {}};
            }
            if (name == "crux_cpu_detect") { // H7.4: runtime/cpu.c, fills crux_cpu_features
                return Callee{name, i64, {}, {}, {}};
            }
            if (name == "crux_rt_allocate") {
                return Callee{name, p, {i64, i64}, {}, {}};
            }
            if (name == "crux_try_allocate") { // RF1.l `try new`: (bytes, align, type label)
                return Callee{name, p, {i64, i64, p}, {}, {}};
            }
            if (name == "crux_rt_deallocate") {
                return Callee{name, ir_types.void_type(), {p, i64, i64}, {}, {}};
            }
            if (name == "crux_rt_reallocate") {
                return Callee{name, p, {p, i64, i64, i64}, {}, {}};
            }
            return std::nullopt;
        }
        if (found->second->builtin) {
            // SA.6 slice 3: a builtin has no body or symbol; the checker binds only direct
            // intrinsic calls (E9000-class guard so a stray call never reaches the linker).
            throw std::logic_error("internal error: call to @runtime::builtin fn '" + name + "'");
        }
        if (this->partition.cross_unit_inline && import_body(*found->second)) {
            return std::nullopt; // registered here, so ModuleBuilder::callee finds it
        }
        return signature(*found->second);
    };
    // The runtime (runtime/panic.c); run() prints these declarations.
    auto ptr = types.ptr(), i32 = types.i32(), none = types.void_type();
    module.declare({"crux_panic", none, {ptr, ptr, i32, i32}, {}, {}});
    module.declare({"crux_allocate", ptr, {types.i64(), types.i64(), ptr, ptr, i32, i32}, {}, {}});
    module.declare({"crux_deallocate", none, {ptr, types.i64(), types.i64(), ptr}, {}, {}});
    module.declare({"crux_note_drop", none, {ptr}, {}, {}});
}
Backend::~Backend() {
    types.on_named = nullptr;
}
bool Backend::import_body(const Function& f) {
    const auto unit = partition.function_units.find(&f);
    if (unit == partition.function_units.end()) {
        return false;
    }
    if (cgu.instances || unit->second != cgu.unit) {
        cross_unit_callees.push_back(f.link_name);
    }
    const auto from = copied_from(partition, f);
    if (!from) {
        return false;
    }
    if (f.summary_skipped) {
        // P2 a4b: a copy of a body this build never checked (its unit's summary skipped it: no
        // CGU copied it last build). The build reruns without summaries; nothing is stored.
        throw SummaryStale{};
    }
    auto copy = signature(f);
    if (!f.instance || partition.instances_owned) {
        copies.insert(&f);
        // G0.3 A3 (C5): a function another CGU defines too (visible, or an owned instance)
        // keeps that symbol for its address (function_pointer); its copy serves direct calls
        // under a symbol of its own. A private function has no other definition to name.
        if (f.instance || cgu_visible(partition, f, partition.unit_buckets[*from])) {
            copy.symbol = f.link_name + copy_suffix;
        }
    }
    module.declare(copy);
    lower_queue.push_back(cgu.fns.size() + imports.size());
    imports.push_back({*from, &f});
    return true;
}
Value Backend::function_pointer(const std::string& name) {
    const Callee& target = module.callee(name);
    if (!target.symbol.ends_with(copy_suffix)) {
        return module.function_address(target);
    }
    // The original definition, under a registry key no link name spells.
    Callee original = target;
    original.name = std::string(1, '\x01') + "addr " + name;
    original.symbol = target.symbol.substr(0, target.symbol.size() - (sizeof copy_suffix - 1));
    return module.function_address(module.external(original));
}
std::vector<std::string> Backend::take_cross_unit_callees() {
    auto names = std::move(cross_unit_callees);
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}
std::string Backend::linkage(const Function& f) const {
    if (copies.contains(&f)) {
        // P2 a3 (D-P2.30): a private copy, like an `available_externally` body but with the
        // local-linkage inlining bonus (a single-call helper inlines whatever its size), so the
        // map twin runs at whole-program speed (AE: 1.10-1.19x). A `fn(..)` pointer names the
        // original, not the copy (G0.3 A3, function_pointer); `export C fn`s are never copied.
        return "internal";
    }
    if (f.c_abi == Function::CAbi::Export) {
        // R6a.1: a C caller links to it by its plain name; RF2.a1: a DLL exports it, F-038
        // (D-C387): only the root package's.
        return options.dll_export && current_unit < program.units.size() &&
                       library_export(program, *program.units[current_unit], f)
                   ? "dllexport"
                   : "external";
    }
    if (f.instance) {
        // D116: every CGU using a generic instance holds its own copy; the linker keeps one.
        // P2 b7 (D-P2.49): owned, its one instance shard defines it for every caller.
        if (cgu.whole_program) {
            return "internal";
        }
        return partition.instances_owned ? "hidden" : "linkonce_odr hidden";
    }
    return !cgu.whole_program && cgu_visible(partition, f, cgu.buckets) ? "hidden" : "internal";
}
void Backend::run() {
    // The CGU's own signatures first, so calls and drop helpers find their callee before its
    // definition; any other callee is declared on first call (ModuleBuilder::resolve).
    // RF1.i (D-C376): in the whole-program CGU only the roots (exports, tests under --test) are
    // queued up front; main, the vtables, drop glue and every call reach the rest through
    // ModuleBuilder::callee, so a function nothing reaches (most of a C binding's wrappers) is
    // never lowered. LLVM would drop those internal definitions at O2 anyway; skipping them
    // saves their lowering, verification and optimization time.
    const bool lazy = cgu.whole_program;
    for (size_t i = 0; i < cgu.fns.size(); ++i) {
        const Function& f = *cgu.fns[i].function;
        // R6a.1: an `extern C fn` is declared on first call (ModuleBuilder::callee), so the
        // sink prints its foreign declaration only when the CGU uses it.
        if ((f.test && !options.test) || (f.bench && !options.bench && !options.test) ||
            f.c_abi == Function::CAbi::Extern || f.builtin) {
            continue;
        }
        if (lazy && f.c_abi != Function::CAbi::Export && !f.test && !f.bench && !f.panic_hook) {
            lazy_pending.emplace(f.link_name, i);
            continue;
        }
        module.declare(signature(f));
        lower_queue.push_back(i);
    }
    // The constants of the CGU's units (internal); imported ones are copied on first use.
    // (Instances, R4c c4, may return to a unit already seen: each unit's globals come once.)
    define_statics();
    std::unordered_map<size_t, Addr> unit_sources;
    for (size_t i = 0; i < cgu.fns.size(); ++i) {
        if (!unit_sources.contains(cgu.fns[i].unit)) {
            unit_sources.emplace(cgu.fns[i].unit, Addr{});
            declare_constants(*program.units[cgu.fns[i].unit]);
        }
    }
    size_t lowered_unit = SIZE_MAX;
    size_t current_depth = 0;
    // G0.3 A2 (fair budget, CrossUnitInlineBudget): plain and explicit-`inline` optional copies
    // count against separate pools; a tiny callee against neither.
    struct CopyPool {
        size_t clones = 0, bytes = 0;
    };
    CopyPool plain_pool, hot_pool;
    const auto pool_of = [&](const Function& f) -> CopyPool* {
        if (function_source_bytes(f) <= partition.cross_unit_budget.tiny_callee_max_bytes) {
            return nullptr;
        }
        return f.inline_hint == "inline" ? &hot_pool : &plain_pool;
    };
    std::vector<size_t> import_depths;
    auto base_resolve = std::move(module.resolve);
    struct RestoreResolve {
        ModuleBuilder& builder;
        std::function<std::optional<Callee>(const std::string&)>& prev;
        ~RestoreResolve() {
            builder.resolve = std::move(prev);
        }
    } restore_resolve{module, base_resolve};
    module.resolve = [&](const std::string& name) -> std::optional<Callee> {
        if (partition.cross_unit_inline) {
            if (const auto found = partition.functions.find(name);
                found != partition.functions.end() && !found->second->builtin) {
                const Function& f = *found->second;
                const auto unit = partition.function_units.find(&f);
                if (unit != partition.function_units.end() && copied_from(partition, f)) {
                    const bool must_copy_instance = f.instance && !partition.instances_owned;
                    const bool must_copy_internal =
                        !f.instance &&
                        !cgu_visible(partition, f, partition.unit_buckets[unit->second]);
                    if (!must_copy_internal && !must_copy_instance) {
                        const auto& budget = partition.cross_unit_budget;
                        const bool explicit_inline = f.inline_hint == "inline";
                        const size_t max_depth =
                            budget.max_depth(partition.unit_origins[unit->second]);
                        const size_t fn_bytes = function_source_bytes(f);
                        const CopyPool* pool = pool_of(f);
                        const size_t clone_cap = explicit_inline ? budget.hot_max_clones_per_cgu
                                                                 : budget.max_clones_per_cgu;
                        const size_t byte_cap = explicit_inline ? budget.hot_max_bytes_per_cgu
                                                                : budget.max_bytes_per_cgu;
                        const bool over_depth = !explicit_inline && current_depth >= max_depth;
                        const bool over_budget = pool && (pool->clones >= clone_cap ||
                                                          pool->bytes + fn_bytes > byte_cap);
                        if (over_depth || over_budget) {
                            if (cgu.instances || unit->second != cgu.unit) {
                                cross_unit_callees.push_back(f.link_name);
                            }
                            return signature(f);
                        }
                    }
                }
            }
        }
        const size_t before = imports.size();
        auto resolved = base_resolve(name);
        if (imports.size() > before) {
            import_depths.resize(imports.size(), current_depth + 1);
            for (size_t idx = before; idx < imports.size(); ++idx) {
                const Function& imported = *imports[idx].function;
                const size_t imported_unit = imports[idx].unit;
                const bool must_copy_instance = imported.instance && !partition.instances_owned;
                const bool must_copy_internal =
                    !imported.instance && imported_unit < partition.unit_buckets.size() &&
                    !cgu_visible(partition, imported, partition.unit_buckets[imported_unit]);
                if (CopyPool* pool = pool_of(imported);
                    pool && !must_copy_internal && !must_copy_instance) {
                    ++pool->clones;
                    pool->bytes += function_source_bytes(imported);
                }
            }
        }
        return resolved;
    };
    // L3 (D637): a test is lowered only by `--test`; R6a.1: an extern / builtin is defined by
    // the C side (or the compiler, SA.6): neither is ever queued above.
    const auto lower_one = [&](size_t i) {
        // A copy: lowering may import more bodies, growing `imports`.
        current_depth = i < cgu.fns.size() ? 0 : import_depths[i - cgu.fns.size()];
        const CguFunction queued = i < cgu.fns.size() ? cgu.fns[i] : imports[i - cgu.fns.size()];
        const auto [index, function] = queued;
        const auto& f = *function;
        if (index != lowered_unit) {
            lowered_unit = index;
            current_unit = index;
            projections.clear();
            const auto& unit = *program.units[index];
            source = unit.source;
            const auto path = remap_path(
                unit.runtime_path.empty() ? source->path : unit.runtime_path, options.remap);
            if (debug()) {
                // File per module (H1.1): directory + name, both after remapping.
                const auto slash = path.find_last_of("/\\");
                sink.debug_file(slash == std::string::npos ? std::string(".")
                                                           : path.substr(0, slash),
                                slash == std::string::npos ? path : path.substr(slash + 1));
            }
            // One unit per CGU (O0): `@.source`, whatever the unit's index in this program; an
            // instance from another unit (R4c c4) names its provider's path by index.
            auto& known = unit_sources[index]; // an imported body's unit is new here (P2 a3)
            if (!known) {
                const std::string src_sym =
                    (cgu.std_instances ||
                     (unit.shipped_std && (cgu.whole_program || index != cgu.unit)))
                        ? "@.source." + unit.module.name
                    : cgu.whole_program || index != cgu.unit ? "@.source." + std::to_string(index)
                                                             : std::string("@.source");
                known = module.global(src_sym, "private unnamed_addr constant",
                                      types.array(path.size() + 1, types.i8()), Init::bytes(path));
            }
            source_global = known;
        }
        current_result = f.result;
        owned_temporary_id = 0;
        scratch_id = 0;
        locals.clear();
        owned_temporaries.clear();
        deferred_calls.clear();
        matches.clear();
        pending_temporaries.clear();
        scopes = {{}};
        begin_function(f);
        if (options.type_fault) {
            // Fault injection: an i64 stored through a pointer to i32 must never print.
            fn.store(fn.integer(types.i64(), "0"), fn.stack_slot("%crux.fault", types.i32()));
        }
        if (f.async_op) {
            lower_async_constructor(f); // R9 step 4: the body lowers in `<f>$op.poll`
            close_function();
            return;
        }
        if (f.async_body) {
            lower_async_poll(f);
            close_function();
            return;
        }
        statement(*f.body);
        if (!fn.ended()) {
            cleanup_from(0);
            if (f.result.name == "void" && !f.never_result) {
                fn.ret();
            } else {
                fn.unreachable();
            }
        }
        close_function();
    };
    const bool entry = cgu.entry;
    if (entry && !options.abi_symbol.empty()) {
        // The generated C header's ABI tie (c_header.hpp): exported like an `export C fn`.
        module.global("@" + options.abi_symbol,
                      options.dll_export ? "dllexport constant" : "constant", types.i8(),
                      Init::integer("1"));
    }
    // Functions, then the entry point, drop glue and thunks; each of those may reach a function
    // still pending (RF1.i), so repeat until nothing new is queued. Every queue only grows.
    size_t lowered = 0, drops = 0, fn_thunks_done = 0, once_thunks_done = 0, vendor_done = 0;
    bool entry_done = !entry;
    while (true) {
        while (lowered < lower_queue.size()) {
            lower_one(lower_queue[lowered++]);
        }
        if (!entry_done) {
            entry_done = true;
            current_depth = 0;
            emit_entry_point();
            continue;
        }
        if (drops < drop_types.size()) {
            // Emitting a child helper can grow the queue.
            current_depth = 0;
            auto type = drop_types[drops++];
            emit_drop(type);
            continue;
        }
        if (fn_thunks_done < fn_thunk_queue.size()) {
            current_depth = 0;
            const auto thunk = fn_thunk_queue[fn_thunks_done++];
            emit_fn_pointer_thunk(thunk.first, thunk.second);
            continue;
        }
        if (vendor_done < vendor_queue.size()) {
            current_depth = 0;
            const auto [row, immediate] = vendor_queue[vendor_done++];
            emit_vendor_thunk(*row, immediate);
            continue;
        }
        if (once_thunks_done < once_thunk_queue.size()) {
            current_depth = 0;
            const auto thunk = once_thunk_queue[once_thunks_done++];
            emit_once_thunk(thunk);
            continue;
        }
        if (lowered == lower_queue.size()) {
            break;
        }
    }
    // ir-verify goes to the entry CGU only; llvm-fatal to whichever CGU the driver set it for
    // (the entry CGU unless CRUX_INTERNAL_IR_FAULT_CGU names another, P1c 13).
    if (entry && options.verify_fault) {
        // Fault injection: a definition whose entry block never ends; only the LLVM verifier
        // can reject it (the builder takes it as already terminated).
        module.declare({"crux.fault", types.void_type(), {}, {}, {}});
        fn.define("internal", module.callee("crux.fault"), {}, {});
        fn.set_ended(true);
        close_function();
    }
    if (options.fatal_fault) {
        // Fault injection (D24): an AArch64-only intrinsic the verifier accepts and x86
        // instruction selection cannot select, so LLVM reports a fatal error during emission.
        module.declare({"crux.fault.fatal", types.void_type(), {}, {}, {}});
        fn.define("internal", module.callee("crux.fault.fatal"), {}, {});
        const auto ptr = types.ptr();
        const auto& irg =
            module.intrinsic({"llvm.aarch64.irg", ptr, {ptr, types.i64()}, {{}, {}}, {}});
        fn.call(irg, {fn.poison(ptr), fn.integer(types.i64(), "0")});
        fn.ret();
        close_function();
    }
}
IrCounts lower(const Program& program, const Partition& partition, size_t cgu,
               const LoweringOptions& options, IrTypes& types, Sink& sink) {
    Backend backend(program, partition, cgu, options, types, sink);
    backend.run();
    auto counts = backend.counts();
    counts.cross_unit_callees = backend.take_cross_unit_callees();
    return counts;
}
} // namespace crux::lowering

namespace crux {
namespace {
// P2 a3 (D-P2.30): a body another CGU can lower as its own `internal` copy (import_body).
bool copyable(const Function& f) {
    return f.body && !f.builtin && !f.test && !f.bench && f.c_abi == Function::CAbi::None &&
           !f.async_op && !f.async_body && !f.async_poll;
}
// Worth copying for inlining: `inline` (up to explicit_inline_max_bytes), or (not `noinline`) at
// most the source byte threshold of its origin class (CrossUnitInlineBudget, G0.3 A3).
bool small(const Partition& partition, const Function& f, CopyOrigin origin) {
    const auto& budget = partition.cross_unit_budget;
    const size_t bytes = function_source_bytes(f);
    if (f.inline_hint == "inline") {
        return bytes <= budget.explicit_inline_max_bytes;
    }
    return f.inline_hint != "noinline" && bytes <= budget.callee_max_bytes(origin);
}
} // namespace
size_t function_source_bytes(const Function& f) {
    return f.span.end > f.span.start ? f.span.end - f.span.start : 0;
}
// A bucketed unit's functions call across its own buckets (D36); a unit declaring generics has
// its functions called by instances other CGUs place (D116); L3: the entry CGU's test table
// names every test of the package. P2 a3: a private function no copy can stand in for.
bool cgu_visible(const Partition& partition, const Function& f, size_t buckets) {
    // P2 b7 (D-P2.50): with owned instances, a closure or async poll (reached through a type
    // argument: an `Fn` / operation bound) is called from its instance's CGU, so it is `hidden`
    // too (a rule of the function alone, so a cached object never depends on which instances
    // exist). Never with cross_unit_inline (O2 keeps instance copies).
    const bool type_argument_callee =
        partition.instances_owned && (f.closure || f.async_body != nullptr);
    return buckets > 1 || f.public_symbol || f.test || f.bench || f.panic_hook ||
           type_argument_callee || !f.destructor_target.empty() ||
           partition.exported.contains(&f) || (partition.cross_unit_inline && !copyable(f));
}
std::optional<size_t> copied_from(const Partition& partition, const Function& f) {
    if (!partition.cross_unit_inline) {
        return std::nullopt;
    }
    const auto unit = partition.function_units.find(&f);
    if (unit == partition.function_units.end()) {
        return std::nullopt;
    }
    // Owned generic instances are already defined (`hidden`) in their owner shard, so only
    // small ones are copied for inlining; unowned instances (`CRUX_INTERNAL_INSTANCES=copies`)
    // must still be copied on demand. An `internal` function of another unit (reached from a
    // copy) is copied whatever its size so private functions keep internal linkage. A visible
    // function is copied only when small.
    const bool must_copy_instance = f.instance && !partition.instances_owned;
    const bool must_copy_internal =
        !f.instance && !cgu_visible(partition, f, partition.unit_buckets[unit->second]);
    const CopyOrigin origin = unit->second < partition.unit_origins.size()
                                  ? partition.unit_origins[unit->second]
                                  : CopyOrigin::root;
    if (!must_copy_instance && !must_copy_internal &&
        !(copyable(f) && small(partition, f, origin))) {
        return std::nullopt;
    }
    return unit->second;
}
std::string remap_path(const std::string& path,
                       const std::vector<std::pair<std::string, std::string>>& remap) {
    // GCC / Clang semantics (D294): the last matching flag wins; a prefix matches on a path
    // component boundary only. Windows paths: `/` == `\`, ASCII case-insensitive.
#ifdef _WIN32
    constexpr bool windows = true;
#else
    constexpr bool windows = false;
#endif
    const auto separator = [](char c) { return c == '/' || (windows && c == '\\'); };
    const auto same = [&](char a, char b) {
        if (separator(a) && separator(b)) {
            return true;
        }
        const auto ua = static_cast<unsigned char>(a), ub = static_cast<unsigned char>(b);
        if (windows && ua < 0x80 && ub < 0x80) {
            return std::tolower(ua) == std::tolower(ub);
        }
        return a == b;
    };
    for (auto entry = remap.rbegin(); entry != remap.rend(); ++entry) {
        const auto& [from, to] = *entry;
        if (from.empty() || from.size() > path.size()) {
            continue;
        }
        bool match = true;
        for (size_t i = 0; i < from.size() && match; ++i) {
            match = same(path[i], from[i]);
        }
        if (match && (path.size() == from.size() || separator(from.back()) ||
                      separator(path[from.size()]))) {
            return to + path.substr(from.size());
        }
    }
    return path;
}
std::string llvm_ir(const Program& program, const Partition& partition, size_t cgu,
                    const LoweringOptions& options) {
    lowering::IrTypes types;
    lowering::TextSink sink(types, program.target->llvm_datalayout, program.target->llvm_triple);
    lowering::lower(program, partition, cgu, options, types, sink);
    return sink.finish();
}
} // namespace crux
