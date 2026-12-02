// LlvmSink (fast-builds P1b 10a-2): every op group goes through the typed builder twice, once
// into a TextSink and once into an LlvmSink; the built module must verify and say what the text
// says (sink_mismatch, D22). Unit tests pin the D22 normalisation itself.
#include "codegen/llvm_sink.hpp"

#include "codegen/sink_check.hpp"
#include "lowering/sink.hpp"
#include "target.hpp"

#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>

using namespace crux;
using namespace crux::lowering;

namespace {
void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

using Emit = std::function<void(IrTypes&, ModuleBuilder&, FunctionBuilder&)>;

// The runtime signatures lowering registers (module.cpp), so guard() finds crux_panic.
void declare_runtime(IrTypes& t, ModuleBuilder& m) {
    auto ptr = t.ptr(), i32 = t.i32(), none = t.void_type();
    m.declare({"crux_panic", none, {ptr, ptr, i32, i32}, {}, {}});
    m.declare({"crux_allocate", ptr, {t.i64(), t.i64(), ptr, ptr, i32, i32}, {}, {}});
    m.declare({"crux_deallocate", none, {ptr, t.i64(), t.i64(), ptr}, {}, {}});
    m.declare({"crux_note_drop", none, {ptr}, {}, {}});
}

LLVMModuleRef parse(const LlvmApi& api, LLVMContextRef context, const std::string& text) {
    auto* buffer = api.LLVMCreateMemoryBufferWithMemoryRangeCopy(text.data(), text.size(), "t");
    LLVMModuleRef module = nullptr;
    char* message = nullptr;
    if (api.LLVMParseIRInContext(context, buffer, &module, &message)) {
        const std::string error = message ? message : "?";
        api.LLVMDisposeMessage(message);
        throw std::runtime_error("parse: " + error);
    }
    return module;
}

// Runs `emit` into both sinks (same datalayout and triple, W4; one context, W5); returns
// sink_mismatch, after requiring that the built module verifies.
// `instructions`, when given, receives the builder's instruction count on each side.
std::string both(const std::string& what, const Emit& emit,
                 std::pair<uint64_t, uint64_t>* instructions = nullptr) {
    const auto& api = llvm_api();
    const auto& target = host_target();
    IrTypes text_types;
    TextSink text(text_types, target.llvm_datalayout, target.llvm_triple);
    {
        ModuleBuilder module{text_types, text};
        FunctionBuilder fn{text_types, module};
        declare_runtime(text_types, module);
        emit(text_types, module, fn);
        if (instructions) {
            instructions->first = module.counts().instructions;
        }
    }
    auto* context = api.LLVMContextCreate();
    LLVMModuleRef built = nullptr;
    {
        IrTypes llvm_types;
        LlvmSink sink(api, context, what, target, true);
        ModuleBuilder module{llvm_types, sink};
        FunctionBuilder fn{llvm_types, module};
        declare_runtime(llvm_types, module);
        emit(llvm_types, module, fn);
        if (instructions) {
            instructions->second = module.counts().instructions;
        }
        built = sink.take();
    }
    char* error = nullptr;
    const bool broken = api.LLVMVerifyModule(built, LLVMReturnStatusAction, &error) != 0;
    const std::string verify = error ? error : "";
    api.LLVMDisposeMessage(error);
    auto mismatch = broken ? "verify: " + verify : sink_mismatch(api, text.finish(), built);
    api.LLVMDisposeModule(built);
    api.LLVMContextDispose(context);
    return mismatch;
}
void equivalent(const std::string& what, const Emit& emit) {
    const auto mismatch = both(what, emit);
    require(mismatch.empty(), what + ": " + mismatch);
}

// Allocas, frame stores, loads, stores, every GEP form, leaf moves, memcpy / memset.
void emit_memory(IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
    auto named = t.named("crux_user_S");
    m.define_type(named, t.literal({t.i32(), t.array(4, t.i32())}, true));
    auto nested = t.literal({t.i32(), t.literal({t.i32(), t.i64()}, true)}, true);
    m.declare({"memory", t.i64(), {t.ptr()}, {}, {}});
    fn.define("internal", m.callee("memory"), {{{}, "%arg0"}}, {});
    auto pointer = fn.stack_slot("%p", t.ptr());
    fn.frame_store(fn.argument("%arg0"), pointer);
    auto s = fn.stack_slot("%s0", named), copy = fn.stack_slot("%s1", named);
    auto live = fn.flag("%live0");
    fn.store(fn.boolean(true), live);
    auto x = fn.field(s, 0);
    fn.store(fn.integer(t.i32(), "7"), x);
    auto array = fn.field(s, 1);
    fn.store(fn.load(x), fn.element(array, fn.integer(t.i64(), "2"), true));
    auto index = fn.cast(CastOp::Sext, fn.load(x), t.i64());
    fn.store(fn.integer(t.i32(), "-1"), fn.element(array, index, false));
    auto heap = Addr::assume(fn.load(pointer), t.i32());
    fn.store(fn.integer(t.i32(), "3"), fn.offset(heap, index));
    fn.memcpy(copy, s);
    fn.memset0(s);
    auto n = fn.stack_slot("%n", nested);
    auto flat = t.flat(nested);
    auto packed = fn.insert(fn.poison(flat), fn.integer(t.i32(), "1"), 0);
    packed = fn.insert(packed, fn.load(x), 1);
    packed = fn.insert(packed, index, 2);
    fn.store_leaves(packed, n);
    auto leaves = fn.load_leaves(n);
    fn.store(leaves[1], fn.field(n, 1, 0));
    fn.ret(fn.binary(BinOp::Add, leaves[2], fn.load(fn.at(n, {1, 1}))));
    fn.close();
}
void memory() {
    equivalent("memory", emit_memory);
}

// keep_names == false: the context discards local names, the module still verifies.
void discarded_names() {
    const auto& api = llvm_api();
    auto* context = api.LLVMContextCreate();
    LLVMModuleRef built = nullptr;
    {
        IrTypes types;
        LlvmSink sink(api, context, "names", host_target(), false);
        ModuleBuilder module{types, sink};
        FunctionBuilder fn{types, module};
        declare_runtime(types, module);
        emit_memory(types, module, fn);
        built = sink.take();
    }
    char* error = nullptr;
    const bool broken = api.LLVMVerifyModule(built, LLVMReturnStatusAction, &error) != 0;
    const std::string verify = error ? error : "";
    api.LLVMDisposeMessage(error);
    char* printed = api.LLVMPrintModuleToString(built);
    const std::string text = printed;
    api.LLVMDisposeMessage(printed);
    api.LLVMDisposeModule(built);
    api.LLVMContextDispose(context);
    require(!broken, "discarded names: verify: " + verify);
    require(text.find("%v") == std::string::npos && text.find("%arg") == std::string::npos &&
                text.find("%s0") == std::string::npos,
            "discarded names still printed:\n" + text);
}

// The ICE path: a label branched to but never begun makes close() throw; the sink, its module
// and context then go away cleanly (the block is adopted by the function, not leaked), also when
// the sink dies mid-function without close().
void unbegun_label() {
    const auto& api = llvm_api();
    const auto run = [&](bool closes) {
        auto* context = api.LLVMContextCreate();
        std::string thrown;
        LLVMModuleRef built = nullptr;
        {
            IrTypes types;
            LlvmSink sink(api, context, "unbegun", host_target(), true);
            ModuleBuilder module{types, sink};
            declare_runtime(types, module);
            module.declare({"f", types.void_type(), {}, {}, {}});
            sink.define("internal", module.callee("f"), {}, {});
            sink.open("@f", types.void_type());
            sink.br("never");
            if (closes) {
                try {
                    sink.close();
                } catch (const std::logic_error& error) {
                    thrown = error.what();
                }
            }
            // Taken before the sink dies: on the mid-function path its destructor adopts.
            built = sink.take();
        }
        // The never-begun block now belongs to @f (entry + `never`), so disposing the module
        // frees it; a detached block would leak and its branch would dangle.
        auto* f = api.LLVMGetNamedFunction(built, "f");
        const unsigned blocks = f ? api.LLVMCountBasicBlocks(f) : 0;
        api.LLVMDisposeModule(built);
        api.LLVMContextDispose(context);
        require(blocks == 2, std::string("unbegun label not adopted (closes=") +
                                 (closes ? "true" : "false") + ", blocks " +
                                 std::to_string(blocks) + ")");
        return thrown;
    };
    const auto thrown = run(true);
    require(thrown == "internal error: LlvmSink: branch to %never, which never begins",
            "unbegun label: " + thrown);
    require(run(false).empty(), "sink destroyed mid-function");
}

// The f64 constant keeps its exact bits (LLVMConstFPFromBits), a signalling NaN included;
// anything but `0x` + 16 hex digits is an internal error.
void float_bits() {
    equivalent("float_bits", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        m.declare({"bits", t.f64(), {}, {}, {}});
        fn.define("internal", m.callee("bits"), {}, {});
        auto slot = fn.stack_slot("%d", t.f64());
        fn.store(fn.floating_constant(t.f64(), "0x7FF0000000000001"), slot);
        fn.ret(fn.load(slot));
        fn.close();
    });
    const auto& api = llvm_api();
    for (const std::string bad :
         {"0x+FF0000000000001", "0x 7F0000000000001", "0x0x00000000000000"}) {
        auto* context = api.LLVMContextCreate();
        std::string thrown;
        {
            IrTypes types;
            LlvmSink sink(api, context, "bad", host_target(), true);
            try {
                sink.floating(types.f64(), bad);
            } catch (const std::logic_error& error) {
                thrown = error.what();
            }
        }
        api.LLVMContextDispose(context);
        std::string expected = "internal error: LlvmSink: floating constant ";
        expected += bad;
        require(thrown == expected, "bad float bits: " + thrown);
    }
}

// Compares, arithmetic, casts, constants; a folded compare still widens through zext (W1a).
void scalars() {
    equivalent("scalars", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        m.declare({"scalars", t.i64(), {t.i64(), t.f64(), t.f32()}, {}, {}});
        fn.define("internal", m.callee("scalars"), {{{}, "%arg0"}, {{}, "%arg1"}, {{}, "%arg2"}},
                  {});
        auto a = fn.argument("%arg0"), d = fn.argument("%arg1"), f = fn.argument("%arg2");
        auto three = fn.integer(t.i64(), "3");
        auto acc = a;
        for (auto pred : {Pred::Eq, Pred::Ne, Pred::Slt, Pred::Sle, Pred::Sgt, Pred::Sge, Pred::Ult,
                          Pred::Ule, Pred::Ugt, Pred::Uge}) {
            acc = fn.binary(BinOp::Add, acc,
                            fn.cast(CastOp::Zext, fn.icmp(pred, acc, three), t.i64()));
        }
        for (auto pred :
             {FPred::Oeq, FPred::Une, FPred::Olt, FPred::Ole, FPred::Ogt, FPred::Oge, FPred::Uno}) {
            acc = fn.binary(BinOp::Xor, acc, fn.cast(CastOp::Zext, fn.fcmp(pred, d, d), t.i64()));
        }
        for (auto op : {BinOp::Add, BinOp::Sub, BinOp::Mul, BinOp::SDiv, BinOp::UDiv, BinOp::SRem,
                        BinOp::URem, BinOp::Shl, BinOp::AShr, BinOp::LShr, BinOp::And, BinOp::Or,
                        BinOp::Xor}) {
            acc = fn.binary(op, acc, three);
        }
        auto x = fn.floating_constant(t.f64(), "0x3FF8000000000000");
        for (auto op : {BinOp::FAdd, BinOp::FSub, BinOp::FMul, BinOp::FDiv}) {
            d = fn.binary(op, d, x);
        }
        d = fn.fneg(d);
        auto half = fn.floating_constant(t.f32(), "0x3FE0000000000000");
        f = fn.binary(BinOp::FAdd, f, half);
        d = fn.binary(BinOp::FAdd, d, fn.cast(CastOp::FPExt, f, t.f64()));
        auto narrow = fn.cast(CastOp::FPTrunc, d, t.f32());
        acc = fn.binary(BinOp::Add, acc, fn.cast(CastOp::FPToSI, narrow, t.i64()));
        acc = fn.binary(BinOp::Add, acc, fn.cast(CastOp::FPToUI, d, t.i64()));
        d = fn.binary(BinOp::FAdd, fn.cast(CastOp::SIToFP, acc, t.f64()),
                      fn.cast(CastOp::UIToFP, acc, t.f64()));
        acc = fn.binary(BinOp::Add, acc, fn.cast(CastOp::FPToSI, d, t.i64()));
        auto small = fn.cast(CastOp::Trunc, acc, t.i8());
        acc = fn.binary(BinOp::Add, acc, fn.cast(CastOp::Sext, small, t.i64()));
        // A compare of two constants: the IRBuilder folds it, TextSink prints `%vN`; both
        // still widen it with zext (known_bool answers for literals only).
        auto folded = fn.icmp(Pred::Uge, fn.integer(t.i64(), "5"), three);
        require(!fn.known_bool(folded), "a folded compare is not a literal");
        require(fn.known_bool(fn.boolean(true)) == std::optional<bool>(true), "literal true");
        require(fn.known_bool(fn.integer(t.i1(), "0")) == std::optional<bool>(false), "literal 0");
        acc = fn.binary(BinOp::Add, acc, fn.cast(CastOp::Zext, folded, t.i64()));
        acc = fn.binary(BinOp::Add, acc, fn.cast(CastOp::Zext, fn.poison(t.i8()), t.i64()));
        fn.ret(acc);
        fn.close();
    });
}

// Overflow intrinsics, extract / insert.
void aggregates() {
    equivalent("aggregates", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        m.declare({"aggregates", t.i32(), {t.i32()}, {}, {}});
        fn.define("internal", m.callee("aggregates"), {{{}, "%arg0"}}, {});
        auto a = fn.argument("%arg0");
        auto acc = a;
        for (auto op : {Overflow::SAdd, Overflow::UAdd, Overflow::SSub, Overflow::USub,
                        Overflow::SMul, Overflow::UMul}) {
            auto pair = fn.overflow(op, acc, a);
            auto flag = fn.cast(CastOp::Zext, fn.extract(pair, 1), t.i32());
            acc = fn.binary(BinOp::Add, fn.extract(pair, 0), flag);
        }
        auto pair = fn.insert(fn.poison(t.literal({t.i32(), t.i1()}, true)), acc, 0);
        fn.ret(fn.extract(pair, 0));
        fn.close();
    });
}

// Branches, a real switch and a compare chain, phi, guard (crux_panic), a counter loop.
void control() {
    equivalent("control", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        auto message = m.global("@.panic.P0001", "private unnamed_addr constant",
                                t.array(5, t.i8()), Init::bytes("boom"));
        auto source = m.global("@.source.0", "private unnamed_addr constant", t.array(7, t.i8()),
                               Init::bytes("a.cx\\n"));
        m.declare({"control", t.i32(), {t.i32()}, {}, {}});
        fn.define("internal", m.callee("control"), {{{}, "%arg0"}}, {});
        auto a = fn.argument("%arg0");
        fn.guard(fn.icmp(Pred::Slt, a, fn.integer(t.i32(), "0")), message, source, 3, 7);
        std::vector<std::pair<Value, std::string>> many;
        many.reserve(6);
        for (int i = 0; i < 6; ++i) {
            many.emplace_back(fn.integer(t.i32(), std::to_string(i)), fn.label());
        }
        auto otherwise = fn.label(), join = fn.label();
        fn.switch_(a, otherwise, many);
        std::vector<std::pair<Value, std::string>> incoming;
        for (size_t i = 0; i < many.size(); ++i) {
            fn.begin(many[i].second);
            incoming.emplace_back(fn.integer(t.i32(), std::to_string(i * 10)), many[i].second);
            fn.jump(join);
        }
        fn.begin(otherwise);
        auto few_a = fn.label(), few_b = fn.label(), dead = fn.label();
        fn.switch_(a, dead, {{fn.integer(t.i32(), "7"), few_a}, {fn.integer(t.i32(), "8"), few_b}});
        fn.begin(dead);
        fn.unreachable();
        fn.begin(few_a);
        incoming.emplace_back(a, few_a);
        fn.jump(join);
        fn.begin(few_b);
        incoming.emplace_back(fn.integer(t.i32(), "1"), few_b);
        fn.jump(join);
        fn.begin(join);
        auto merged = fn.phi(t.i32(), incoming);
        auto total = fn.stack_slot("%total", t.i64());
        fn.store(fn.integer(t.i64(), "0"), total);
        fn.counter_loop(fn.cast(CastOp::Zext, merged, t.i64()), [&](const Value& i) {
            fn.store(fn.binary(BinOp::Add, fn.load(total), i), total);
        });
        auto yes = fn.label(), no = fn.label();
        fn.br(fn.boolean(true), yes, no);
        fn.begin(no);
        fn.ret(fn.integer(t.i32(), "0"));
        fn.begin(yes);
        fn.ret(fn.cast(CastOp::Trunc, fn.load(total), t.i32()));
        fn.close();
    });
}

// A phi naming the first block: `entry` is a label like any other (walls run: 41 corpus builds
// threw "branch to %entry, which never begins" before LlvmSink::open registered it).
void entry_label() {
    equivalent("entry_label", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        m.declare({"pick", t.i32(), {t.i32()}, {}, {}});
        fn.define("internal", m.callee("pick"), {{{}, "%arg0"}}, {});
        auto a = fn.argument("%arg0");
        auto other = fn.label(), join = fn.label();
        fn.br(fn.icmp(Pred::Eq, a, fn.integer(t.i32(), "0")), join, other);
        fn.begin(other);
        fn.jump(join);
        fn.begin(join);
        fn.ret(fn.phi(t.i32(), {{fn.integer(t.i32(), "5"), "entry"}, {a, other}}));
        fn.close();
    });
}

// Signature attributes (D28): sret, zeroext param and result, Indirect parameter attributes,
// function attributes; calls carry the callee's; a void main entry point.
void calls() {
    equivalent("calls", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        auto pair = t.named("crux_user_P");
        m.define_type(pair, t.literal({t.i64(), t.i64()}, true));
        Callee make{"make", t.void_type(), {t.i8(), t.ptr()}, {{}, pair}, pair};
        make.param_attributes = {{{Attribute::ZeroExt}}, {}};
        m.declare(make);
        Callee test{"test", t.i1(), {t.i64()}, {}, {}};
        test.result_attributes = {{Attribute::ZeroExt}};
        test.param_attributes = {{}};
        m.declare(test);
        m.declare({"user_main", t.void_type(), {}, {}, {}});
        fn.define("internal", m.callee("make"),
                  {{{}, "%arg0"},
                   {{{Attribute::NoAlias, Attribute::ReadOnly, Attribute::CapturesNone}}, "%s0"}},
                  {{Attribute::InlineHint}, {{"probe-stack", "inline-asm"}}});
        auto out = fn.parameter("%ret", pair);
        auto in = fn.parameter("%s0", pair);
        fn.memcpy(out, in);
        auto flag = fn.cast(CastOp::Trunc, fn.argument("%arg0"), t.i1());
        auto field = fn.field(out, 0);
        fn.store(fn.cast(CastOp::Zext, flag, t.i64()), field);
        fn.ret();
        fn.close();
        fn.define("internal", m.callee("test"), {{{}, "%arg0"}}, {{Attribute::NoInline}});
        fn.ret(fn.icmp(Pred::Ne, fn.argument("%arg0"), fn.integer(t.i64(), "0")));
        fn.close();
        fn.define("internal", m.callee("user_main"), {}, {});
        auto result = fn.stack_slot("%r", pair), copy = fn.stack_slot("%c", pair);
        fn.memset0(copy);
        auto ok = *fn.call(m.callee("test"), {fn.integer(t.i64(), "4")});
        Addr sret = result;
        fn.call(m.callee("make"), {fn.cast(CastOp::Zext, ok, t.i8()), Arg(copy, t)}, &sret);
        fn.ret();
        fn.close();
        m.entry_point(m.callee("user_main"));
    });
}

// Every initializer kind and linkage spelling; an i32 main entry point.
void globals() {
    equivalent("globals", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        m.global("@crux_user_k", "internal constant", t.i32(), Init::integer("-42"));
        m.global("@crux_user_big", "internal constant", t.integer(128),
                 Init::integer("170141183460469231731687303715884105727"));
        m.global("@crux_user_d", "internal constant", t.f64(),
                 Init::floating("0x400921FB54442D18"));
        m.global("@crux_user_f", "internal constant", t.f32(),
                 Init::floating("0x3FB99999A0000000"));
        auto s = t.literal({t.i32(), t.f64()}, true);
        m.global("@crux_user_z", "internal global", s, Init::zero());
        m.global("@.str0", "private unnamed_addr constant", t.array(4, t.i8()),
                 Init::bytes(std::string("a\0\"", 3)));
        auto row = t.array(2, t.f64());
        m.global("@crux_user_grid", "internal constant", t.array(2, row),
                 Init::array(row, {Init::array(t.f64(), {Init::floating("0x0000000000000000"),
                                                         Init::floating("0x3FF0000000000000")}),
                                   Init::zero()}));
        m.declare({"user_main", t.i32(), {}, {}, {}});
        fn.define("internal", m.callee("user_main"), {}, {});
        fn.ret(fn.integer(t.i32(), "0"));
        fn.close();
        m.entry_point(m.callee("user_main"));
    });
}

// W1b (capi-audit): a GEP whose base is a global and whose indices are constants is folded by
// the IRBuilder into a DataLayout-free constant expression; an instruction on the text side
// would be folded by instsimplify further (to an `i8` offset under the datalayout). R6a.4f's
// global stdout (std::io out_flush) made lowering address a global's fields: the TextSink now
// spells the same constant expression and the builder counts no instruction for it. Fields,
// a constant element of a field (a GEP on the fold) and a runtime element (an instruction).
void constant_gep_on_global() {
    std::pair<uint64_t, uint64_t> instructions;
    const auto folded = both(
        "w1b",
        [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
            auto s = t.literal({t.i32(), t.i32(), t.array(4, t.i32()), t.i64()}, true);
            auto g = m.global("@crux_user_g", "internal global", s, Init::zero());
            m.declare({"user_main", t.i32(), {}, {}, {}});
            fn.define("internal", m.callee("user_main"), {}, {});
            fn.store(fn.load(fn.field(g, 1)), fn.field(g, 0));
            fn.store(fn.load(fn.element(fn.field(g, 2), fn.integer(t.i64(), "3"), true)),
                     fn.field(g, 1));
            auto at = fn.load(fn.field(g, 3));
            fn.ret(fn.load(fn.element(fn.field(g, 2), at, true)));
            fn.close();
            m.entry_point(m.callee("user_main"));
        },
        &instructions);
    require(folded.empty(), "w1b: " + folded);
    require(instructions.first == instructions.second,
            "w1b counts: text " + std::to_string(instructions.first) + " vs llvm " +
                std::to_string(instructions.second));
    // The driver hook still names the class if a new fold ever splits the sinks again.
    const std::string mismatch =
        "mismatch in @user_main: text '  %v1 = load i32, ptr getelementptr inbounds nuw (i8, ptr "
        "@crux_user_g, i64 4), align 4' vs llvm '  %v1 = load i32, ptr getelementptr ({ i32, i32 "
        "}, ptr @crux_user_g, i32 0, i32 1), align 4'";
    require(known_sink_difference(mismatch) == "W1b (constant GEP on a global)",
            "w1b not classified: " + mismatch);
    // Only the same global on both sides: a GEP on another global is a new class.
    std::string other = mismatch;
    other.replace(other.find("@crux_user_g", other.find("' vs llvm '")), 12, "@crux_user_h");
    require(known_sink_difference(other).empty(), "w1b classified across globals: " + other);
    // A name that only starts with the text side's global is another global (`@g` is not `@g2`).
    std::string prefixed = mismatch;
    prefixed.replace(prefixed.find("@crux_user_g", prefixed.find("' vs llvm '")), 12,
                     "@crux_user_g2");
    require(known_sink_difference(prefixed).empty(), "w1b classified on a prefix: " + prefixed);
}

// D22 normalisation on hand-written modules.
void normalisation() {
    const auto& api = llvm_api();
    const auto check = [&](const std::string& text, const std::string& other) {
        auto* context = api.LLVMContextCreate();
        auto* module = parse(api, context, other);
        auto result = sink_mismatch(api, text, module);
        api.LLVMDisposeModule(module);
        api.LLVMContextDispose(context);
        return result;
    };
    const std::string g = "@a = internal global i32 1\n@b = internal global i32 2\n";
    const std::string f_add = "define internal i32 @f(i32 %x) {\nentry:\n  %v0 = add i32 %x, 1\n"
                              "  ret i32 %v0\n}\n";
    const std::string f_sub = "define internal i32 @f(i32 %x) {\nentry:\n  %v0 = sub i32 %x, 1\n"
                              "  ret i32 %v0\n}\n";
    const std::string h = "define internal void @h() {\nentry:\n  ret void\n}\n";
    require(check(g + f_add + h,
                  h + "@b = internal global i32 2\n" + f_add + "@a = internal global i32 1\n")
                .empty(),
            "entity order swapped");
    require(check("define internal void @p() #0 {\nentry:\n  ret void\n}\n"
                  "define internal void @q() #1 {\nentry:\n  ret void\n}\n"
                  "attributes #0 = { noinline }\nattributes #1 = { inlinehint }\n",
                  "define internal void @p() #1 {\nentry:\n  ret void\n}\n"
                  "define internal void @q() #0 {\nentry:\n  ret void\n}\n"
                  "attributes #0 = { inlinehint }\nattributes #1 = { noinline }\n")
                .empty(),
            "#0 / #1 swapped");
    require(check("define internal i1 @k() {\nentry:\n  %v0 = icmp uge i64 5, 3\n  ret i1 %v0\n}\n",
                  "define internal i1 @k() {\nentry:\n  ret i1 true\n}\n")
                .empty(),
            "icmp folded");
    const auto differs = check(g + f_add, g + f_sub);
    require(differs.find("@f") != std::string::npos && differs.find("add") != std::string::npos &&
                differs.find("sub") != std::string::npos,
            "add vs sub: " + differs);
    require(known_sink_difference(differs).empty(), "add vs sub classified: " + differs);
    require(check(g, "@a = internal global i32 1\n").find("@b") != std::string::npos,
            "missing global is reported");
    // Metadata numbering differences (e.g. from debug module flags) match when bodies match,
    // and differing branch_weights are caught.
    const std::string br_a =
        "define internal void @w(i1 %c) {\nentry:\n  br i1 %c, label %a, label %b, !prof !0\n"
        "a:\n  ret void\nb:\n  ret void\n}\n!0 = !{!\"branch_weights\", i32 1, i32 2000}\n";
    const std::string br_b =
        "define internal void @w(i1 %c) {\nentry:\n  br i1 %c, label %a, label %b, !prof !3\n"
        "a:\n  ret void\nb:\n  ret void\n}\n!3 = !{!\"branch_weights\", i32 1, i32 2000}\n";
    const std::string br_c =
        "define internal void @w(i1 %c) {\nentry:\n  br i1 %c, label %a, label %b, !prof !0\n"
        "a:\n  ret void\nb:\n  ret void\n}\n!0 = !{!\"branch_weights\", i32 5, i32 10}\n";
    require(check(br_a, br_b).empty(), "metadata node ids renumbered");
    require(!check(br_a, br_c).empty(), "branch_weights mismatch caught");
}
} // namespace

// h2-6d debt: a constant GEP from null (memory::without_provenance, pointer offsets of it) stays
// a constant expression on the built side while the text side's instruction folds with the
// datalayout to `inttoptr`. Byte, wider-element and inbounds forms must all compare equal.
void null_pointer_offsets() {
    struct Case {
        const char* name;
        bool wide;
        bool inbounds;
        const char* index;
    };
    const Case cases[] = {{"byte", false, false, "4096"},
                          {"byte_neg", false, false, "-8"},
                          {"wide", true, false, "3"},
                          {"wide_inbounds", true, true, "5"},
                          {"byte_inbounds", false, true, "16"}};
    for (const auto& c : cases) {
        equivalent(std::string("null gep ") + c.name,
                   [&c](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
                       m.declare({"nullgep", t.ptr(), {}, {}, {}});
                       fn.define("internal", m.callee("nullgep"), {}, {});
                       fn.ret(fn.pointer_offset(fn.null_pointer(), c.wide ? t.i32() : t.i8(),
                                                fn.integer(t.i64(), c.index), c.inbounds));
                       fn.close();
                   });
    }
}

// R6a.3 (D982 / D844): startup hooks make the built `main` take (i32, ptr) and call the runtime
// shims first. abi.cpp turns hooks off on Windows, so this is the only host-independent check of
// the real-codegen hook path; the text side is pinned exactly by ir_builder.cpp.
void startup_hooks() {
    for (const bool args : {true, false}) {
        for (const bool status : {false, true}) {
            equivalent(std::string("startup_hooks") + (args ? " args" : "") +
                           (status ? " i32" : ""),
                       [&](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
                           m.declare({"user_main", status ? t.i32() : t.void_type(), {}, {}, {}});
                           fn.define("internal", m.callee("user_main"), {}, {});
                           if (status) {
                               fn.ret(fn.integer(t.i32(), "0"));
                           } else {
                               fn.ret();
                           }
                           fn.close();
                           m.entry_point(m.callee("user_main"), {args, true});
                       });
        }
    }
}

// R10.1 / R10.2: TextSink and LlvmSink parity for new parameter/sret attributes, cold
// crux_panic preamble, and weighted branches.
void r10_attributes_and_weights() {
    equivalent("r10_attrs_weights", [](IrTypes& t, ModuleBuilder& m, FunctionBuilder& fn) {
        auto pair = t.named("crux_user_Pair");
        m.define_type(pair, t.literal({t.i64(), t.i64()}, true));
        auto msg = m.global("@.panic.P0001", "private unnamed_addr constant", t.array(5, t.i8()),
                            Init::bytes("boom"));
        auto source = m.global("@.source.0", "private unnamed_addr constant", t.array(5, t.i8()),
                               Init::bytes("a.cx"));

        Attributes ref_mut{{Attribute::NoAlias, Attribute::NonNull, Attribute::NoUndef}};
        ref_mut.align = 8;
        ref_mut.dereferenceable = 16;

        Attributes ref_shared{
            {Attribute::NoAlias, Attribute::ReadOnly, Attribute::NonNull, Attribute::NoUndef}};
        ref_shared.align = 4;
        ref_shared.dereferenceable = 4;

        Attributes sret_attrs{{Attribute::NonNull, Attribute::NoUndef}};
        sret_attrs.align = 8;
        sret_attrs.dereferenceable = 16;

        Callee helper{"helper", t.void_type(), {t.ptr(), t.ptr()},
                      {{}, {}}, pair,          {ref_mut, ref_shared},
                      {},       sret_attrs};
        m.declare(helper);
        m.declare({"caller", t.i64(), {t.ptr(), t.ptr()}, {{}, {}}, {}});

        fn.define("internal", m.callee("helper"), {{{}, "%arg0"}, {{}, "%arg1"}},
                  {{Attribute::Cold, Attribute::NoUnwind}});
        auto cond =
            fn.icmp(Pred::Eq, fn.load(fn.parameter("%arg1", t.i32())), fn.integer(t.i32(), "0"));
        fn.guard(cond, msg, source, 1, 2);
        auto out = fn.parameter("%ret", pair);
        auto in = fn.parameter("%arg0", pair);
        fn.memcpy(out, in);
        fn.ret();
        fn.close();

        fn.define("internal", m.callee("caller"), {{{}, "%arg0"}, {{}, "%arg1"}}, {});
        auto slot = fn.stack_slot("%out", pair);
        Addr sret = slot;
        fn.call(m.callee("helper"),
                {Arg{fn.parameter("%arg0", pair).value(t)},
                 Arg{fn.parameter("%arg1", t.i32()).value(t)}},
                &sret);
        fn.ret(fn.load(fn.field(slot, 0)));
        fn.close();
    });
}

int main() {
    try {
        normalisation();
        memory();
        discarded_names();
        unbegun_label();
        float_bits();
        scalars();
        aggregates();
        control();
        entry_label();
        calls();
        globals();
        constant_gep_on_global();
        startup_hooks();
        null_pointer_offsets();
        r10_attributes_and_weights();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "llvm-sink: %s\n", error.what());
        return 1;
    }
    std::puts("llvm-sink: ok");
    return 0;
}
