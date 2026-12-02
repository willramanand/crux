// Unit tests for the typed IR builder (src/lowering/builder.cpp): every operation prints the
// text lowering printed by hand (goldens taken from IR snapshots), and every mismatch class throws
// the type-mismatch internal error.
#include "lowering/sink.hpp"

#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>

using namespace crux::lowering;

namespace {
void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

// A module with one open function `@f` returning `result`, and the crux_panic signature.
struct Fixture {
    IrTypes types;
    TextSink sink{types};
    ModuleBuilder module{types, sink};
    FunctionBuilder fn{types, module};
    explicit Fixture(bool void_result = false) {
        auto ptr = types.ptr(), i32 = types.i32();
        module.declare(
            {"crux_panic", types.void_type(), {ptr, ptr, i32, i32}, {{}, {}, {}, {}}, {}});
        fn.open("f", void_result ? types.void_type() : i32);
    }
    // The body text emitted so far (the function is closed).
    std::string body() {
        fn.close();
        auto text = sink.take_code();
        return text;
    }
};

void expect_text(const std::function<void(Fixture&)>& emit, const std::string& golden,
                 const std::string& what) {
    Fixture f;
    emit(f);
    auto text = f.body();
    require(text == golden, what + ": got\n" + text + "expected\n" + golden);
}

void expect_mismatch(const std::function<void(Fixture&)>& emit, const std::string& fragment,
                     const std::string& what) {
    Fixture f;
    try {
        emit(f);
    } catch (const std::logic_error& error) {
        std::string message = error.what();
        require(message.rfind("internal error: IR type mismatch: ", 0) == 0,
                what + ": wrong message " + message);
        require(message.find(fragment) != std::string::npos,
                what + ": message lacks '" + fragment + "': " + message);
        return;
    }
    throw std::runtime_error(what + ": no mismatch reported");
}

void types() {
    IrTypes t;
    require(t.integer(32) == t.i32(), "integers interned");
    auto p = t.named("crux_user_P");
    require(p.text() == "%crux_user_P", "named spelling");
    require(t.fields(p) == nullptr, "no body before set_body");
    t.set_body(p, {t.i32(), t.i64()});
    require(t.fields(p) && t.fields(p)->size() == 2, "body registered");
    auto result = t.literal({t.i32(), t.literal({t.i32()}, false), t.literal({p}, false)}, true);
    require(result.text() == "{ i32, {i32}, {%crux_user_P} }", "Result spelling " + result.text());
    require(t.literal({}, false).text() == "{}", "empty literal");
    require(t.literal({t.i1(), t.i32()}, true).text() == "{ i1, i32 }", "optional spelling");
    require(t.literal({t.i1(), t.i32()}, false) != t.literal({t.i1(), t.i32()}, true),
            "spaced and tight literals differ");
    require(t.array(4, t.i8()).text() == "[4 x i8]", "array spelling");
    require(t.literal({t.ptr(), t.i64()}, true).text() == "{ ptr, i64 }", "slice spelling");
    bool threw = false;
    try {
        t.set_body(p, {t.i32()});
    } catch (const std::logic_error&) {
        threw = true;
    }
    require(threw, "a different second body throws");
    // Layout (checked against llc on the suite corpus, fast-builds.md step 6 notes).
    require(t.alloc_size(p) == 16 && t.alignment(p) == 8, "named struct layout");
    require(t.alloc_size(t.literal({t.i1(), p}, true)) == 24, "optional layout");
    require(t.alloc_size(result) == 24, "result layout");
    require(t.alloc_size(t.literal({}, false)) == 0, "empty struct layout");
    require(t.alloc_size(t.literal({t.i32(), t.i8()}, false)) == 8, "tail padding");
    require(t.alloc_size(t.array(3, t.literal({t.i64(), t.i1()}, false))) == 48, "array stride");
    require(t.alloc_size(t.integer(128)) == 16 && t.alignment(t.integer(128)) == 16, "i128");
    require(t.alloc_size(t.literal({t.i8(), t.integer(16), t.f32(), t.f64(), t.ptr()}, false)) ==
                24,
            "mixed scalars");
    threw = false;
    try {
        t.alloc_size(t.named("crux_user_Opaque"));
    } catch (const std::logic_error&) {
        threw = true;
    }
    require(threw, "no layout without a body");
}

void goldens() {
    const std::string head = "entry:\n";
    expect_text(
        [](Fixture& f) {
            auto slot = f.fn.stack_slot("%s0", f.types.i32());
            f.fn.store(f.fn.integer(f.types.i32(), "42"), slot);
            auto v = f.fn.load(slot);
            f.fn.ret(v);
        },
        head + "  %s0 = alloca i32\n  store i32 42, ptr %s0\n  %v0 = load i32, ptr %s0\n  ret i32 "
               "%v0\n}\n\n",
        "alloca/store/load/ret");
    expect_text(
        [](Fixture& f) {
            auto& t = f.types;
            auto p = t.named("crux_user_P");
            t.set_body(p, {t.i32(), t.literal({t.i64(), t.i1()}, false)});
            auto a = f.fn.stack_slot("%agg0", p);
            auto b = f.fn.stack_slot("%agg1", p);
            f.fn.memcpy(a, b);
            f.fn.memset0(b);
            auto inner = f.fn.field(a, 1, 0);
            require(inner.pointee == t.i64() && f.sink.text(inner.root) == "%agg0",
                    "field type and root");
            f.fn.unreachable();
        },
        head + "  %agg0 = alloca %crux_user_P\n  %agg1 = alloca %crux_user_P\n"
               "  call void @llvm.memcpy.p0.p0.i64(ptr %agg0, ptr %agg1, i64 24, i1 false)\n"
               "  call void @llvm.memset.p0.i64(ptr %agg1, i8 0, i64 24, i1 false)\n"
               "  %v0 = getelementptr inbounds %crux_user_P, ptr %agg0, i32 0, i32 1, i32 0\n  "
               "unreachable\n}\n\n",
        "memcpy/memset/field");
    expect_text(
        [](Fixture& f) {
            auto& t = f.types;
            auto arr = f.fn.stack_slot("%s1", t.array(3, t.i8()));
            auto e = f.fn.element(arr, f.fn.integer(t.i64(), "2"), true);
            auto o = f.fn.offset(e, f.fn.integer(t.i64(), "1"));
            require(o.pointee == t.i8(), "offset keeps the element type");
            f.fn.unreachable();
        },
        head + "  %s1 = alloca [3 x i8]\n  %v0 = getelementptr inbounds [3 x i8], ptr %s1, i64 0, "
               "i64 2\n"
               "  %v1 = getelementptr inbounds i8, ptr %v0, i64 1\n  unreachable\n}\n\n",
        "element/offset");
    expect_text(
        [](Fixture& f) {
            auto& t = f.types;
            auto a = f.fn.integer(t.i32(), "1"), b = f.fn.integer(t.i32(), "2");
            auto pair = f.fn.overflow(Overflow::SAdd, a, b);
            auto value = f.fn.extract(pair, 0);
            auto flag = f.fn.extract(pair, 1);
            const auto msg = f.sink.named("@.msg0"), source = f.sink.named("@.source.0");
            f.fn.guard(flag, Addr{msg, t.array(1, t.i8()), msg},
                       Addr{source, t.array(1, t.i8()), source}, 3, 7);
            auto lt = f.fn.icmp(Pred::Slt, value, b);
            auto x = f.fn.binary(BinOp::Xor, lt, f.fn.boolean(true));
            auto w = f.fn.cast(CastOp::Zext, x, t.i32());
            f.fn.ret(w);
        },
        head + "  %v0 = call { i32, i1 } @llvm.sadd.with.overflow.i32(i32 1, i32 2)\n"
               "  %v1 = extractvalue { i32, i1 } %v0, 0\n  %v2 = extractvalue { i32, i1 } %v0, 1\n"
               "  br i1 %v2, label %b0, label %b1, !prof !0\nb0:\n"
               "  call void @crux_panic(ptr @.msg0, ptr @.source.0, i32 3, i32 7)\n  "
               "unreachable\nb1:\n"
               "  %v3 = icmp slt i32 %v1, 2\n  %v4 = xor i1 %v3, true\n  %v5 = zext i1 %v4 to i32\n"
               "  ret i32 %v5\n}\n\n",
        "overflow/extract/guard/icmp/xor/zext");
    expect_text(
        [](Fixture& f) {
            auto& t = f.types;
            auto d = f.fn.floating_constant(t.f64(), "0x4045000000000000");
            auto n = f.fn.fneg(d);
            auto c = f.fn.fcmp(FPred::Uno, n, n);
            auto s = f.fn.cast(CastOp::FPToSI, n, t.i32());
            auto end = f.fn.label(), other = f.fn.label();
            f.fn.br(c, end, other);
            f.fn.begin(other);
            f.fn.jump(end);
            f.fn.begin(end);
            auto p = f.fn.phi(t.i32(), {{s, "entry"}, {f.fn.integer(t.i32(), "0"), other}});
            f.fn.switch_(p, end,
                         {{f.fn.integer(t.i32(), "0"), other}, {f.fn.integer(t.i32(), "1"), end}});
        },
        head + "  %v0 = fneg double 0x4045000000000000\n  %v1 = fcmp uno double %v0, %v0\n"
               "  %v2 = fptosi double %v0 to i32\n  br i1 %v1, label %b0, label %b1\nb1:\n  br "
               "label %b0\nb0:\n"
               "  %v3 = phi i32 [ %v2, %entry ], [ 0, %b1 ]\n"
               "  %v4 = icmp eq i32 %v3, 0\n  br i1 %v4, label %b1, label %b2\nb2:\n"
               "  %v5 = icmp eq i32 %v3, 1\n  br i1 %v5, label %b0, label %b0\n}\n\n",
        "fneg/fcmp/cast/br/jump/phi/switch chain");
    expect_text(
        [](Fixture& f) {
            auto& t = f.types;
            auto v = f.fn.integer(t.i32(), "7");
            std::vector<std::pair<Value, std::string>> cases;
            cases.reserve(5);
            for (int i = 0; i < 5; ++i) {
                cases.emplace_back(f.fn.integer(t.i32(), std::to_string(i)), "entry");
            }
            f.fn.switch_(v, "entry", cases);
        },
        head + "  switch i32 7, label %entry [ i32 0, label %entry i32 1, label %entry i32 2, "
               "label %entry i32 3, label %entry i32 4, label %entry ]\n}\n\n",
        "switch above the chain limit");
    expect_text(
        [](Fixture& f) {
            auto& t = f.types;
            auto slice = t.literal({t.ptr(), t.i64()}, true);
            auto v = f.fn.insert(f.fn.poison(slice), Value{t.ptr(), f.sink.named("%p")}, 0);
            auto w = f.fn.insert(v, f.fn.integer(t.i64(), "3"), 1);
            auto big = t.named("crux_user_Big");
            t.set_body(big, {t.array(4096, t.i8())});
            f.module.declare({"g", t.void_type(), {slice, t.ptr()}, {{}, big}, big});
            auto ret = f.fn.stack_slot("%agg0", big), copy = f.fn.stack_slot("%agg1", big);
            f.fn.call(f.module.callee("g"), {w, Arg(copy, t)}, &ret);
            f.fn.unreachable();
        },
        head +
            "  %agg0 = alloca %crux_user_Big\n  %agg1 = alloca %crux_user_Big\n"
            "  %v0 = insertvalue { ptr, i64 } poison, ptr %p, 0\n  %v1 = insertvalue { ptr, i64 } "
            "%v0, i64 3, 1\n"
            "  call void @g(ptr noalias sret(%crux_user_Big) %agg0, { ptr, i64 } %v1, ptr %agg1)\n"
            "  unreachable\n}\n\n",
        "insert/call sret");
    expect_text(
        [](Fixture& f) {
            auto& t = f.types;
            f.fn.counter_loop(f.fn.integer(t.i64(), "8"),
                              [&](const Value& i) { f.fn.binary(BinOp::Mul, i, i); });
            f.fn.unreachable();
        },
        head + "  %counter0 = alloca i64\n  store i64 0, ptr %counter0\n  br label %b0\nb0:\n"
               "  %v0 = load i64, ptr %counter0\n  %v1 = icmp ult i64 %v0, 8\n  br i1 %v1, label "
               "%b1, label %b2\nb1:\n"
               "  %v2 = mul i64 %v0, %v0\n  %v3 = add i64 %v0, 1\n  store i64 %v3, ptr %counter0\n "
               " br label %b0\nb2:\n"
               "  unreachable\n}\n\n",
        "counter_loop");
    // Declarations: an intrinsic is declared once, at first use.
    Fixture f;
    auto a = f.fn.integer(f.types.i64(), "1");
    f.fn.overflow(Overflow::UAdd, a, a);
    f.fn.overflow(Overflow::UAdd, a, a);
    require(f.sink.declarations_text() ==
                "declare { i64, i1 } @llvm.uadd.with.overflow.i64(i64, i64)\n",
            "intrinsic declared once: " + f.sink.declarations_text());
    auto g = f.module.global("@.msg0", "private unnamed_addr constant",
                             f.types.array(2, f.types.i8()), Init::bytes("a"));
    require(f.sink.globals_text() ==
                "@.msg0 = private unnamed_addr constant [2 x i8] c\"\\61\\00\"\n",
            "global text " + f.sink.globals_text());
    require(g.pointee == f.types.array(2, f.types.i8()) && f.sink.text(g.root) == "@.msg0",
            "global address");
    // One global per initializer kind: the exact text, bytes escaped with the NUL appended.
    Fixture k;
    auto& kt = k.types;
    k.module.global("@c0", "internal constant", kt.i32(), Init::integer("-5"));
    k.module.global("@c1", "internal constant", kt.f64(), Init::floating("0x3FF0000000000000"));
    k.module.global("@c2", "private unnamed_addr constant", kt.array(4, kt.i32()), Init::zero());
    k.module.global("@c3", "private unnamed_addr constant", kt.array(4, kt.i8()),
                    Init::bytes(std::string("a\"\n", 3)));
    k.module.global("@c4", "private unnamed_addr constant", kt.array(2, kt.i32()),
                    Init::array(kt.i32(), {Init::integer("1"), Init::integer("2")}));
    k.module.global("@c5", "private unnamed_addr constant", kt.array(2, kt.array(1, kt.i8())),
                    Init::array(kt.array(1, kt.i8()),
                                {Init::zero(), Init::array(kt.i8(), {Init::integer("7")})}));
    require(k.sink.globals_text() ==
                "@c0 = internal constant i32 -5\n"
                "@c1 = internal constant double 0x3FF0000000000000\n"
                "@c2 = private unnamed_addr constant [4 x i32] zeroinitializer\n"
                "@c3 = private unnamed_addr constant [4 x i8] c\"\\61\\22\\0a\\00\"\n"
                "@c4 = private unnamed_addr constant [2 x i32] [i32 1, i32 2]\n"
                "@c5 = private unnamed_addr constant [2 x [1 x i8]] [[1 x i8] zeroinitializer, "
                "[1 x i8] [i8 7]]\n",
            "initializer kinds: " + k.sink.globals_text());
    // An initializer that does not fit its type is a mismatch.
    expect_mismatch(
        [](Fixture& m) {
            m.module.global("@bad", "internal constant", m.types.array(3, m.types.i8()),
                            Init::bytes("a"));
        },
        "initializer: expected [2 x i8], got [3 x i8]", "bytes length");
    expect_mismatch(
        [](Fixture& m) {
            m.module.global("@bad", "internal constant", m.types.array(1, m.types.i64()),
                            Init::array(m.types.i32(), {Init::integer("1")}));
        },
        "initializer: expected [1 x i32], got [1 x i64]", "array element type");
    expect_mismatch(
        [](Fixture& m) {
            m.module.global("@bad", "internal constant", m.types.array(3, m.types.i32()),
                            Init::array(m.types.i32(), {Init::integer("1"), Init::integer("2")}));
        },
        "initializer: expected [2 x i32], got [3 x i32]", "array length");
    expect_mismatch(
        [](Fixture& m) {
            m.module.global("@bad", "internal constant", m.types.i32(), Init::bytes("a"));
        },
        "initializer: expected [2 x i8], got i32", "bytes on a scalar");
    expect_mismatch(
        [](Fixture& m) {
            m.module.global("@bad", "internal constant", m.types.f64(), Init::integer("1"));
        },
        "initializer: expected an integer type, got double", "integer on a float");
    expect_mismatch(
        [](Fixture& m) {
            m.module.global("@bad", "internal constant", m.types.i32(),
                            Init::floating("0x3FF0000000000000"));
        },
        "initializer: expected float or double, got i32", "floating on an integer");
    expect_mismatch(
        [](Fixture& m) {
            m.module.global("@bad", "internal constant", m.types.void_type(), Init::zero());
        },
        "initializer: expected a sized type, got void", "zero on void");
    // Type definitions: an enum body is spaced, a struct body tight.
    Fixture d;
    auto& t = d.types;
    auto e = t.named("crux_user_E"), s = t.named("crux_user_S");
    d.module.define_type(
        e, t.literal({t.i32(), t.literal({t.i64(), t.i1()}, false), t.literal({}, false)}, true));
    d.module.define_type(s, t.literal({}, false));
    require(d.sink.declarations_text() ==
                "%crux_user_E = type { i32, {i64, i1}, {} }\n%crux_user_S = type {}\n",
            "type definitions: " + d.sink.declarations_text());
    require(t.fields(e) && t.fields(e)->size() == 3 && t.fields(s) && t.fields(s)->empty(),
            "definitions register the bodies");
    // Definitions: the header comes from the registered signature; sret first.
    Fixture h;
    auto& ht = h.types;
    h.sink.take_code();
    const Callee big{"big", ht.void_type(), {ht.ptr(), ht.i64()}, {s, {}}, s};
    h.module.declare(big);
    h.fn.define("internal", h.module.callee("big"),
                {{{{Attribute::NoAlias, Attribute::ReadOnly, Attribute::CapturesNone}}, "%s0"},
                 {{}, "%arg1"}},
                {{Attribute::InlineHint}, {{"probe-stack", "inline-asm"}}});
    h.fn.ret();
    h.fn.close();
    const Callee entry{"user_main", ht.i32(), {}, {}, {}};
    h.module.declare(entry);
    h.module.entry_point(h.module.callee("user_main"));
    auto code = h.sink.take_code();
    require(code == "define internal void @big(ptr noalias sret(%crux_user_S) %ret, ptr noalias "
                    "readonly captures(none) %s0, i64 %arg1) inlinehint "
                    "\"probe-stack\"=\"inline-asm\" {\nentry:\n  ret void\n}\n\n"
                    "define i32 @main() {\nentry:\n  %status = call i32 @user_main()\n"
                    "  ret i32 %status\n}\n",
            "definition header + entry point: " + code);
    // R6a.3 (D982 / D844): startup hooks make the shim take (argc, argv) and call the runtime
    // first; none keeps `main()` (above).
    for (const bool args : {true, false}) {
        Fixture hooked;
        const Callee user{"user_main", hooked.types.void_type(), {}, {}, {}};
        hooked.module.declare(user);
        hooked.sink.take_code();
        hooked.module.entry_point(hooked.module.callee("user_main"), {args, true});
        const auto shim = hooked.sink.take_code();
        const std::string set_args =
            args ? "  call void @crux_rt_set_args(i32 %argc, ptr %argv)\n" : "";
        require(shim == "define i32 @main(i32 %argc, ptr %argv) {\nentry:\n" + set_args +
                            "  call void @crux_rt_ignore_sigpipe()\n"
                            "  call void @user_main()\n  ret i32 0\n}\n",
                "entry point with hooks: " + shim);
        const auto declared = hooked.sink.declarations_text();
        require((declared.find("declare void @crux_rt_set_args(i32, ptr)") != std::string::npos) ==
                        args &&
                    declared.find("declare void @crux_rt_ignore_sigpipe()") != std::string::npos,
                "hook declarations: " + declared);
    }
}

void mismatches() {
    expect_mismatch(
        [](Fixture& f) { f.module.define_type(f.types.named("crux_user_X"), f.types.i32()); },
        "body of %crux_user_X: expected a literal struct, got i32", "type body not a struct");
    expect_mismatch(
        [](Fixture& f) {
            auto slot = f.fn.stack_slot("%s0", f.types.i64());
            f.fn.store(f.fn.integer(f.types.i32(), "1"), slot);
        },
        "store: expected i64, got i32 in @f", "store width");
    expect_mismatch(
        [](Fixture& f) {
            f.fn.icmp(Pred::Eq, f.fn.integer(f.types.i32(), "1"), f.fn.integer(f.types.i64(), "1"));
        },
        "icmp: expected i32, got i64", "icmp mixed");
    expect_mismatch(
        [](Fixture& f) {
            f.fn.icmp(Pred::Eq, f.fn.floating_constant(f.types.f64(), "0.0"),
                      f.fn.floating_constant(f.types.f64(), "0.0"));
        },
        "icmp: expected an integer or ptr, got double", "icmp on floats");
    expect_mismatch(
        [](Fixture& f) {
            f.fn.phi(f.types.i32(),
                     {{f.fn.integer(f.types.i32(), "1"), "a"}, {f.fn.boolean(true), "b"}});
        },
        "phi: expected i32, got i1", "phi incoming");
    expect_mismatch(
        [](Fixture& f) {
            f.fn.call(f.module.callee("crux_panic"), {f.fn.integer(f.types.i32(), "1")});
        },
        "call @crux_panic: expected 4 arguments, got 1", "call arity");
    expect_mismatch(
        [](Fixture& f) {
            auto& t = f.types;
            f.fn.call(f.module.callee("crux_panic"),
                      {Value{t.ptr(), f.sink.named("@a")}, Value{t.ptr(), f.sink.named("@b")},
                       f.fn.integer(t.i64(), "1"), f.fn.integer(t.i32(), "1")});
        },
        "call @crux_panic argument 2: expected i32, got i64", "call argument");
    expect_mismatch(
        [](Fixture& f) {
            auto& t = f.types;
            auto big = t.named("crux_user_Big");
            t.set_body(big, {t.array(4096, t.i8())});
            f.module.declare({"g", t.void_type(), {}, {}, big});
            auto wrong = f.fn.stack_slot("%agg0", t.array(4096, t.i8()));
            f.fn.call(f.module.callee("g"), {}, &wrong);
        },
        "call @g sret: expected %crux_user_Big, got [4096 x i8]", "call sret");
    expect_mismatch(
        [](Fixture& f) {
            auto& t = f.types;
            auto big = t.named("crux_user_Big");
            t.set_body(big, {t.i64()});
            f.module.declare({"h", t.void_type(), {t.ptr()}, {big}, {}});
            auto wrong = f.fn.stack_slot("%agg0", t.i64());
            f.fn.call(f.module.callee("h"), {Arg(wrong, t)});
        },
        "call @h argument 0: expected %crux_user_Big, got i64", "call argument pointee");
    expect_mismatch(
        [](Fixture& f) {
            auto& t = f.types;
            auto p = t.named("crux_user_P");
            t.set_body(p, {t.i32()});
            f.fn.field(f.fn.stack_slot("%s0", p), 1);
        },
        "field 1: expected a struct with at least 2 fields, got %crux_user_P", "gep range");
    expect_mismatch(
        [](Fixture& f) {
            f.fn.element(f.fn.stack_slot("%s0", f.types.i32()), f.fn.integer(f.types.i64(), "0"),
                         true);
        },
        "element: expected an array, got i32", "element on a non-array");
    expect_mismatch(
        [](Fixture& f) {
            f.fn.element(f.fn.stack_slot("%s0", f.types.array(4, f.types.i8())),
                         f.fn.integer(f.types.i32(), "0"), true);
        },
        "element index: expected i64, got i32", "element index width");
    expect_mismatch(
        [](Fixture& f) {
            auto& t = f.types;
            auto slice = t.literal({t.ptr(), t.i64()}, true);
            f.fn.insert(f.fn.poison(slice), f.fn.integer(t.i32(), "4"), 1);
        },
        "insertvalue: expected i64, got i32", "insert value type");
    expect_mismatch(
        [](Fixture& f) {
            f.fn.switch_(f.fn.integer(f.types.i32(), "0"), "other",
                         {{f.fn.integer(f.types.i64(), "1"), "one"}});
        },
        "switch case: expected i32, got i64", "switch case type");
    // A chained case past the first is entered from a chain block, not the switch block.
    expect_mismatch(
        [](Fixture& f) {
            auto& t = f.types;
            f.fn.switch_(
                f.fn.integer(t.i32(), "0"), "other",
                {{f.fn.integer(t.i32(), "1"), "one"}, {f.fn.integer(t.i32(), "2"), "two"}});
            f.fn.begin("two");
            f.fn.phi(t.i32(), {{f.fn.integer(t.i32(), "5"), "entry"}});
        },
        "phi in %two names %entry, whose switch was lowered as a compare chain",
        "phi after a compare chain");
    expect_text(
        [](Fixture& f) {
            auto& t = f.types;
            f.fn.switch_(f.fn.integer(t.i32(), "0"), "other",
                         {{f.fn.integer(t.i32(), "1"), "one"}});
            f.fn.begin("other");
            f.fn.phi(t.i32(), {{f.fn.integer(t.i32(), "5"), "entry"}});
            f.fn.unreachable();
        },
        std::string("entry:\n") +
            "  %v0 = icmp eq i32 0, 1\n  br i1 %v0, label %one, label %other\nother:\n"
            "  %v1 = phi i32 [ 5, %entry ]\n  unreachable\n}\n\n",
        "phi naming a one-case chain's block");
    expect_mismatch(
        [](Fixture& f) {
            auto& t = f.types;
            auto big = t.named("crux_user_Big");
            t.set_body(big, {t.i64()});
            f.module.declare({"k", t.void_type(), {}, {}, big});
            f.fn.call(f.module.callee("k"), {});
        },
        "call @k sret: expected %crux_user_Big, got nothing", "missing sret");
    expect_mismatch(
        [](Fixture& f) {
            f.fn.field(f.fn.stack_slot("%s0", f.types.named("crux_user_Opaque")), 0);
        },
        "field: expected a struct with a body, got %crux_user_Opaque", "field on bodyless struct");
    expect_mismatch([](Fixture& f) { f.fn.ret(f.fn.integer(f.types.i64(), "0")); },
                    "ret: expected i32, got i64", "ret type");
    expect_mismatch([](Fixture& f) { f.fn.ret(); }, "ret: expected i32, got void",
                    "ret void in i32 function");
    expect_mismatch([](Fixture& f) { f.fn.br(f.fn.integer(f.types.i32(), "1"), "a", "b"); },
                    "br: expected i1, got i32", "br non-i1");
    expect_mismatch(
        [](Fixture& f) {
            f.fn.cast(CastOp::Sext, f.fn.integer(f.types.i64(), "1"), f.types.i32());
        },
        "sext to i32: expected a convertible type, got i64", "cast direction");
    expect_mismatch(
        [](Fixture& f) {
            f.fn.memcpy(f.fn.stack_slot("%a", f.types.i32()), f.fn.stack_slot("%b", f.types.i64()));
        },
        "memcpy: expected i32, got i64", "memcpy pointees");
    expect_mismatch([](Fixture& f) { f.fn.extract(f.fn.integer(f.types.i32(), "1"), 0); },
                    "extractvalue 0: expected a struct with that field, got i32",
                    "extract from scalar");
    expect_mismatch(
        [](Fixture& f) {
            f.fn.binary(BinOp::Add, f.fn.integer(f.types.i32(), "1"),
                        f.fn.integer(f.types.i8(), "1"));
        },
        "add: expected i32, got i8", "binary mixed");
    expect_mismatch(
        [](Fixture& f) { f.module.declare({"crux_panic", f.types.void_type(), {}, {}, {}}); },
        "two signatures for @crux_panic", "conflicting signature");
    expect_mismatch(
        [](Fixture& f) {
            f.module.declare({"two", f.types.void_type(), {f.types.i64(), f.types.i64()}, {}, {}});
            f.fn.define("internal", f.module.callee("two"), {{{}, "%arg0"}}, {});
        },
        "define @two: expected 2 parameters, got 1", "define arity");
    expect_mismatch(
        [](Fixture& f) {
            const Callee other{"one", f.types.void_type(), {f.types.i64()}, {}, {}};
            f.module.declare({"one", f.types.void_type(), {f.types.i32()}, {}, {}});
            f.fn.define("internal", other, {{{}, "%arg0"}}, {});
        },
        "define @one: expected its registered signature", "define signature");
    expect_mismatch(
        [](Fixture& f) {
            f.module.declare({"wide", f.types.f64(), {}, {}, {}});
            f.module.entry_point(f.module.callee("wide"));
        },
        "entry point @wide: expected () -> void or an integer, got double", "entry point result");
    expect_mismatch([](Fixture& f) { f.module.callee("missing"); }, "undeclared @missing",
                    "undeclared callee");
    // A default Addr/Value carries a null type: an internal error, not a crash.
    expect_mismatch(
        [](Fixture& f) { f.fn.element(Addr{}, f.fn.integer(f.types.i64(), "0"), true); },
        "use of a null IR type", "element on a default Addr");
    expect_mismatch([](Fixture& f) { f.fn.icmp(Pred::Eq, Value{}, Value{}); },
                    "use of a null IR type", "icmp on a default Value");
    expect_mismatch(
        [](Fixture& f) {
            f.module.declare({"one", f.types.void_type(), {f.types.i64()}, {}, {}});
            f.fn.define("internal", f.module.callee("one"), {{{}, "%arg0"}}, {});
            f.fn.argument("%arg1");
        },
        "argument: expected a parameter of @one, got %arg1", "argument not in the signature");
}

// argument() is typed by the signature; known_bool() reads constant i1 values only; a default
// Addr / Value is false.
void arguments() {
    Fixture f;
    auto& t = f.types;
    f.module.declare({"two", t.void_type(), {t.i8(), t.i64()}, {}, {}});
    f.fn.define("internal", f.module.callee("two"),
                {{{{Attribute::ZeroExt}}, "%arg0"}, {{}, "%arg1"}}, {});
    const auto narrow = f.fn.argument("%arg0"), wide = f.fn.argument("%arg1");
    require(narrow.type == t.i8() && f.sink.text(narrow.ref) == "%arg0", "argument i8");
    require(wide.type == t.i64() && f.sink.text(wide.ref) == "%arg1", "argument i64");
    require(f.fn.known_bool(f.fn.boolean(true)) == std::optional<bool>(true), "known true");
    require(f.fn.known_bool(f.fn.boolean(false)) == std::optional<bool>(false), "known false");
    require(f.fn.known_bool(f.fn.integer(t.i1(), "1")) == std::optional<bool>(true), "known 1");
    require(f.fn.known_bool(f.fn.integer(t.i1(), "0")) == std::optional<bool>(false), "known 0");
    require(!f.fn.known_bool(f.fn.integer(t.i8(), "1")), "an i8 constant is not a bool");
    require(!f.fn.known_bool(f.fn.poison(t.i1())), "poison is not known");
    require(!f.fn.known_bool(Value{}), "no value is not known");
    require(!Addr{} && !Value{}, "default Addr / Value are false");
    require(static_cast<bool>(f.fn.stack_slot("%s0", t.i32())) && static_cast<bool>(wide),
            "a slot and a typed value are true");
}
// P1c 12a (D34): linkage spellings, comdat for linkonce_odr, cross-CGU `declare hidden` on a
// callee miss through ModuleBuilder::resolve, quoted names, and per-function label ids.
void cgu_linkage() {
    IrTypes t;
    TextSink sink{t};
    ModuleBuilder module{t, sink};
    FunctionBuilder fn{t, module};
    const Callee other{"crux_fn_a$b", t.i32(), {t.i8()}, {{}}, {}, {{{Attribute::ZeroExt}}}};
    int resolved = 0;
    module.resolve = [&](const std::string& name) -> std::optional<Callee> {
        ++resolved;
        return name == other.name ? std::optional<Callee>(other) : std::nullopt;
    };
    require(module.callee(other.name) == other && module.callee(other.name) == other &&
                resolved == 1,
            "a miss resolves once");
    bool threw = false;
    try {
        module.callee("missing");
    } catch (const std::logic_error&) {
        threw = true;
    }
    require(threw, "an unresolved callee is an internal error");
    const Callee helper{"crux_drop$a.T", t.void_type(), {t.ptr()}, {IrType{}}, {}};
    const Callee spaced{"odd \"name\"", t.void_type(), {}, {}, {}};
    module.declare(helper);
    module.declare(spaced);
    for (const auto* callee : {&helper, &spaced}) {
        fn.define(callee == &helper ? "linkonce_odr hidden" : "hidden", *callee,
                  callee == &helper ? std::vector<Parameter>{{{}, "%object"}}
                                    : std::vector<Parameter>{},
                  {});
        const auto next = fn.label();
        fn.jump(next);
        fn.begin(next);
        fn.ret();
        fn.close();
    }
    require(sink.declarations_text() == "declare hidden i32 @crux_fn_a$b(i8 zeroext)\n"
                                        "$crux_drop$a.T = comdat any\n",
            "declarations: " + sink.declarations_text());
    const auto code = sink.take_code();
    require(code == "define linkonce_odr hidden void @crux_drop$a.T(ptr %object) comdat {\nentry:\n"
                    "  br label %b0\nb0:\n  ret void\n}\n\n"
                    "define hidden void @\"odd \\22name\\22\"() {\nentry:\n  br label %b0\nb0:\n"
                    "  ret void\n}\n\n",
            "definitions: " + code);
    // HX1.5 nit (5d14cea9): Mach-O has no COMDATs, so the same linkonce_odr definition carries
    // none there and no `$name = comdat any` line is declared.
    IrTypes mach_types;
    TextSink mach{mach_types, {}, "arm64-apple-darwin"};
    ModuleBuilder mach_module{mach_types, mach};
    FunctionBuilder mach_fn{mach_types, mach_module};
    const Callee mach_helper{
        "crux_drop$a.T", mach_types.void_type(), {mach_types.ptr()}, {IrType{}}, {}};
    mach_module.declare(mach_helper);
    mach_fn.define("linkonce_odr hidden", mach_helper, {{{}, "%object"}}, {});
    mach_fn.ret();
    mach_fn.close();
    require(mach.declarations_text().empty(), "Mach-O declarations: " + mach.declarations_text());
    const auto mach_code = mach.take_code();
    require(mach_code == "define linkonce_odr hidden void @crux_drop$a.T(ptr %object) {\nentry:\n"
                         "  ret void\n}\n\n",
            "Mach-O definition: " + mach_code);
}

// R10.1 / R10.2: parameter/sret attributes, cold crux_panic preamble, and branch_weights metadata.
void attributes_and_branch_weights() {
    IrTypes t;
    TextSink sink{t};
    ModuleBuilder module{t, sink};
    FunctionBuilder fn{t, module};
    auto ptr = t.ptr(), i32 = t.i32();
    auto s = t.named("crux_user_Big");
    module.define_type(s, t.literal({t.i64(), t.i64()}, true));
    module.declare({"crux_panic", t.void_type(), {ptr, ptr, i32, i32}, {{}, {}, {}, {}}, {}});

    Attributes ref_mut;
    ref_mut.kinds = {Attribute::NoAlias, Attribute::NonNull, Attribute::NoUndef};
    ref_mut.align = 8;
    ref_mut.dereferenceable = 16;

    Attributes ref_shared;
    ref_shared.kinds = {Attribute::NoAlias, Attribute::ReadOnly, Attribute::NonNull,
                        Attribute::NoUndef};
    ref_shared.align = 4;
    ref_shared.dereferenceable = 4;

    Attributes sret_attrs;
    sret_attrs.kinds = {Attribute::NonNull, Attribute::NoUndef};
    sret_attrs.align = 8;
    sret_attrs.dereferenceable = 16;

    Callee callee{"work", t.void_type(),         {ptr, ptr}, {{}, {}},
                  s,      {ref_mut, ref_shared}, {},         sret_attrs};
    module.declare(callee);
    fn.define("internal", module.callee("work"), {{{}, "%arg0"}, {{}, "%arg1"}},
              {{Attribute::Cold, Attribute::NoUnwind}});
    const auto msg = sink.named("@.msg0"), source = sink.named("@.source.0");
    auto cond = fn.icmp(Pred::Eq, fn.load(fn.parameter("%arg1", i32)), fn.integer(i32, "0"));
    fn.guard(cond, Addr{msg, t.array(1, t.i8()), msg}, Addr{source, t.array(1, t.i8()), source}, 1,
             2);
    auto alt = fn.label(), done = fn.label();
    fn.br_weighted(cond, alt, done, 7, 13);
    fn.begin(alt);
    fn.ret();
    fn.begin(done);
    fn.ret();
    fn.close();

    const auto full = sink.finish();
    require(full.find("declare void @crux_panic(ptr, ptr, i32, i32) cold nounwind noreturn\n") !=
                std::string::npos,
            "cold crux_panic preamble:\n" + full);
    require(
        full.find(
            "define internal void @work("
            "ptr noalias sret(%crux_user_Big) nonnull noundef align 8 dereferenceable(16) %ret, "
            "ptr noalias nonnull noundef align 8 dereferenceable(16) %arg0, "
            "ptr noalias readonly nonnull noundef align 4 dereferenceable(4) %arg1) "
            "cold nounwind {\n") != std::string::npos,
        "work header:\n" + full);
    require(full.find("!prof !0") != std::string::npos &&
                full.find("!prof !1") != std::string::npos,
            "weighted branches:\n" + full);
    require(full.find("!0 = !{!\"branch_weights\", i32 1, i32 2000}\n"
                      "!1 = !{!\"branch_weights\", i32 7, i32 13}\n") != std::string::npos,
            "branch_weights metadata:\n" + full);
}
} // namespace

int main() {
    try {
        types();
        goldens();
        mismatches();
        arguments();
        cgu_linkage();
        attributes_and_branch_weights();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "ir-builder: %s\n", error.what());
        return 1;
    }
    std::puts("ir-builder: ok");
    return 0;
}
