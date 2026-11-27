"""Vortex shape for scripts/gen_project.py (`--shape vortex`, fast-builds-p2.md a1): the generic-heavy
project every later P2 step measures on.

Base: the classic program model (gen_project.build_model) at ~1500 modules / 12 packages, with the
classic bodies cut to ~212k lines, so the main code lands near 400k lines once each module gains its
vortex layer (~120 lines):
  pub interface Score{k}                          score{k}(self: &Self): u64
  pub struct Unit{k}, Gauge{k} impl Score{k}      plus the first import's Score{j} (cross-module impls)
  pub struct Pair{k}<A, B>, pub enum Slot{k}<T>   generic struct + enum, built and matched in mix{k}
  pub fn slot{k}<T: Copy>(item: T, keep: bool)    generic fn
  pub fn mix{k}<A: Score{k}, ..>(..)              bounded generic fn, 3-6 type args (3 + k % 4)
  struct Steps{k} impl iter::Iterator             custom iterator, `for (v in ..)`
  fn apply{k}<F: Fn(u64): u64>                    closure bound
  pub fn gather{k}                                std ArrayList + closure capture + iterator
  pub fn vortex{k}(value)                         mix{k} at own types, unitj::mix{j} at own types
                                                  (cross-module instances), gather{k}
run{k} adds vortex{k}(total) before it returns, so every vortex fn executes and the Python evaluator
below mirrors it (expected_exit covers the layer).

Tests: ~350k lines of `test` blocks spread over every module (exact asserts on mix / gather / slot /
vortex values the evaluator computes; edits never touch the vortex layer, so every edit op keeps them
true). `crux build` checks every test body (D-P2.7); `crux test` runs the root package's tests (the
app package, `crux test` scope). Edit op `test` (benchmark scenario `test-body`): the first test of a
mid app-package module takes input + salt (its expected value recomputed): one .cx + one _test.cpp.

Twins: Crux + C++20 only (D-P2.10). C++: concepts for the interfaces, templates for the generics,
std::vector + lambdas + an iterator struct; per-module `unit{k}_test.cpp` (twin of its test blocks,
`int run_tests()`); `cpp/tests.rsp` = every module .cpp + the app package's _test.cpp +
`app/tests_main.cpp` (plain runner: exit 0 when every test passes) -> `app_tests`, the twin of
`crux test`. The Rust twin is left out (reference only in the plan, gap recorded).

Output bytes: project.json keeps gen_project FORMAT_VERSION 3 and adds `vortex_format`; bump
VORTEX_FORMAT (and re-pin tests/test_gen_project.py) on any byte change of a vortex tree.
"""
import gen_project as gp

VORTEX_FORMAT = 1
MODULES, PACKAGES = 1500, 12
BASE_LINES = 211_500   # classic bodies; + the vortex layer (~120 lines a module) -> ~400k main lines
TEST_LINES = 350_000   # `test` blocks over all modules
EDITS = gp.EDITS + ("test",)
TYPE_PARAMS = "ABCDEF"
ARG_NAMES = "abcdef"


class Test:
    def __init__(self, layer, index, kind, inputs):
        self.layer, self.index, self.kind, self.inputs = layer, index, kind, dict(inputs)
        self.name = f"{kind}{layer.k} case {index}"

    def value(self, layers):
        k, i = self.layer.k, self.inputs
        if self.kind == "mix":
            objs = [("unit", k, i["seed"]), ("gauge", k, i["level"], i["bias"])]
            return mix(layers, k, objs, i["value"])
        if self.kind == "gather":
            return gather(self.layer, i["value"])
        if self.kind == "slot":
            return i["value"] if i["keep"] else 0
        return vortex(layers, self.layer, i["value"])

    def crux(self, layers):
        k, i, expect = self.layer.k, self.inputs, self.value(layers)
        out = [f'test "{self.name}" {{']
        if self.kind == "mix":
            out += [f"    let u = Unit{k} {{ seed: {i['seed']} }};",
                    f"    let g = Gauge{k} {{ level: {i['level']}, bias: {i['bias']} }};",
                    f"    assert(mix{k}({crux_args(self.layer.arity)}, {i['value']}) == {expect});"]
        elif self.kind == "gather":
            out += [f"    assert(gather{k}({i['value']}) == {expect});"]
        elif self.kind == "slot":
            out += [f"    let held = slot{k}({i['value']} as u64, {'true' if i['keep'] else 'false'});",
                    "    let got: u64 = match held {",
                    "        .empty => 0,",
                    "        .full { item } => item,",
                    "    };",
                    f"    assert(got == {expect});"]
        else:
            out += [f"    assert(vortex{k}({i['value']}) == {expect});"]
        return out + ["}"]

    def cpp(self, layers):
        k, i, expect = self.layer.k, self.inputs, self.value(layers)
        out = [f"static bool test_{self.index}() {{"]
        if self.kind == "mix":
            out += [f"    const Unit{k} u{{.seed = {i['seed']}u}};",
                    f"    const Gauge{k} g{{.level = {i['level']}u, .bias = {i['bias']}u}};",
                    f"    return mix{k}({cpp_args(self.layer.arity)}, {i['value']}u) == {expect}u;"]
        elif self.kind == "gather":
            out += [f"    return gather{k}({i['value']}u) == {expect}u;"]
        elif self.kind == "slot":
            out += [f"    const Slot{k}<std::uint64_t> held = slot{k}<std::uint64_t>({i['value']}u, "
                    f"{'true' if i['keep'] else 'false'});",
                    "    const std::uint64_t got = held.full ? held.item : 0u;",
                    f"    return got == {expect}u;"]
        else:
            out += [f"    return vortex{k}({i['value']}u) == {expect}u;"]
        return out + ["}"]


class Layer:
    """Per-module vortex constants (own RNG stream, drawn after build_model: the base never shifts)."""

    def __init__(self, module, rng):
        self.module, self.k = module, module.index
        self.arity = 3 + self.k % 4
        self.cross = module.imports[0] if module.imports else None
        self.unit_mul, self.unit_add = rng.between(11, 97), rng.between(1, 99)
        self.cross_mul, self.cross_add = rng.between(11, 97), rng.between(1, 99)
        self.gauge_mul, self.cross_gauge = rng.between(3, 31), rng.between(3, 31)
        self.bias = rng.between(0, 9)
        self.pair_mod, self.empty = rng.between(500, 999), rng.between(1, 99)
        self.steps, self.step_mul, self.step_add = rng.between(3, 6), rng.between(3, 9), rng.between(1, 9)
        self.weigh_mod = rng.between(1000, 4093)
        self.tests = []


# ---------------------------------------------------------------------------------------------
# Evaluator twin of the layer. Objects: ("unit", k, seed) / ("gauge", k, level, bias).


def score(layers, obj, m):
    """obj.score{m}(): own interface (m == owner) or the owner's first import's interface."""
    layer = layers[obj[1]]
    own = m == layer.k
    if not own and (layer.cross is None or layer.cross.index != m):
        raise AssertionError(f"unit{layer.k} does not implement Score{m}")
    if obj[0] == "unit":
        mul, add = (layer.unit_mul, layer.unit_add) if own else (layer.cross_mul, layer.cross_add)
        return gp.check(obj[2] * mul + add) % 65521
    if own:
        return gp.check(obj[2] * layer.gauge_mul + obj[3]) % 65521
    return gp.check(obj[2] * layer.cross_gauge + obj[3] * 2) % 65521


def mix(layers, m, objs, seed):
    """mix{m}(u, g, u, g, ..): objs = [u, g], repeated to the callee's arity."""
    callee = layers[m]
    args = [objs[i % 2] for i in range(callee.arity)]
    total = gp.check(score(layers, args[0], m) + seed % callee.pair_mod)
    bonus = score(layers, args[1], m) if seed % 2 == 0 else callee.empty
    total = gp.check(total + bonus + score(layers, args[2], m) * 3)
    for i in range(3, callee.arity):
        total = gp.check(total + score(layers, args[i], m) * (i + 1))
    return total % 65521


def gather(layer, seed):
    left, at, items = layer.steps, seed % 101, []
    while left:
        left -= 1
        at = gp.check(at * layer.step_mul + layer.step_add) % 1009
        items.append(at * 3 % 997)
    offset = seed % 13
    return sum((x + offset) % layer.weigh_mod for x in items)


def vortex(layers, layer, value):
    k = layer.k
    objs = [("unit", k, value % 10007), ("gauge", k, value % 811, layer.bias)]
    total = mix(layers, k, objs, value)
    if layer.cross is not None:
        total = gp.check(total + mix(layers, layer.cross.index, objs, value))
    total = gp.check(total + gather(layer, value))
    return total % gp.MOD


def run_module(module, value, ctx, layers):
    """gen_project.run_module plus the vortex{k} call run{k} makes before it returns."""
    gp.tick(ctx)
    total = value
    for fn in module.fns:
        record = dict(gp.run_record(fn), alpha=total % 1000)
        result = gp.call(fn, total, record, gp.run_adjustment(fn) if fn.biased else None, ctx)
        total = gp.check(total + result) % gp.MOD
    for child in module.children:
        total = gp.check(total + run_module(child, total, ctx, layers)) % gp.MOD
    return gp.check(total + vortex(layers, layers[module.index], total)) % gp.MOD


def evaluate(model, layers):
    ctx = gp.Ctx(model)
    total = model["main"]
    for m in gp.roots(model):
        total = gp.check(total + run_module(m, total, ctx, layers)) % gp.MOD
    return total % 200, total, ctx.calls, len(ctx.reached)


# ---------------------------------------------------------------------------------------------
# Crux emission.


def crux_args(arity):
    return ", ".join("&u" if i % 2 == 0 else "&g" for i in range(arity))


def cpp_args(arity):
    return ", ".join("u" if i % 2 == 0 else "g" for i in range(arity))


def crux_impls(layer):
    impls = [f"Score{layer.k}"]
    if layer.cross is not None:
        impls.append(f"{layer.cross.name}::Score{layer.cross.index}")
    return ", ".join(impls)


def crux_layer(layer):
    k, cross = layer.k, layer.cross
    out = [f"pub interface Score{k} {{", f"    fn score{k}(self: &Self): u64;", "}", "",
           f"pub struct Unit{k} impl {crux_impls(layer)} {{", "    pub seed: u64;", "}", "",
           f"pub fn Unit{k}.score{k}(self: &Unit{k}): u64 {{",
           f"    return (self.seed * {layer.unit_mul} + {layer.unit_add}) % 65521;", "}", ""]
    if cross is not None:
        out += [f"pub fn Unit{k}.score{cross.index}(self: &Unit{k}): u64 {{",
                f"    return (self.seed * {layer.cross_mul} + {layer.cross_add}) % 65521;", "}", ""]
    out += [f"pub struct Gauge{k} impl {crux_impls(layer)} {{", "    pub level: u64;", "    pub bias: u32;", "}", "",
            f"pub fn Gauge{k}.score{k}(self: &Gauge{k}): u64 {{",
            f"    return (self.level * {layer.gauge_mul} + (self.bias as u64)) % 65521;", "}", ""]
    if cross is not None:
        out += [f"pub fn Gauge{k}.score{cross.index}(self: &Gauge{k}): u64 {{",
                f"    return (self.level * {layer.cross_gauge} + (self.bias as u64) * 2) % 65521;", "}", ""]
    params = ", ".join(f"{TYPE_PARAMS[i]}: Score{k}" for i in range(layer.arity))
    args = ", ".join(f"{ARG_NAMES[i]}: &{TYPE_PARAMS[i]}" for i in range(layer.arity))
    out += [f"pub struct Pair{k}<A: Copy, B: Copy> {{", "    pub left: A;", "    pub right: B;", "}", "",
            f"pub enum Slot{k}<T: Copy> {{", "    empty,", "    full { pub item: T },", "}", "",
            f"pub fn slot{k}<T: Copy>(item: T, keep: bool): Slot{k}<T> {{",
            "    if (keep) {", f"        return Slot{k}<T>.full {{ item: item }};", "    }",
            f"    return Slot{k}<T>.empty;", "}", "",
            *mix_head(k, params, args, layer.arity),
            f"    let pair = Pair{k}<u64, u64> {{ left: a.score{k}(), right: seed % {layer.pair_mod} }};",
            "    var total: u64 = pair.left + pair.right;",
            f"    let held = slot{k}(b.score{k}(), seed % 2 == 0);",
            "    let bonus: u64 = match held {",
            f"        .empty => {layer.empty},",
            "        .full { item } => item,",
            "    };",
            f"    total = total + bonus + c.score{k}() * 3;"]
    out += [f"    total = total + {ARG_NAMES[i]}.score{k}() * {i + 1};" for i in range(3, layer.arity)]
    out += ["    return total % 65521;", "}", "",
            f"struct Steps{k} impl iter::Iterator {{", "    left: u64;", "    at: u64;", "}", "",
            f"type Steps{k}.Item = u64;", "",
            f"fn Steps{k}.next(self: &mut Steps{k}): u64? {{",
            "    if (self.left == 0) {", "        return null;", "    }",
            "    self.left -= 1;",
            f"    self.at = (self.at * {layer.step_mul} + {layer.step_add}) % 1009;",
            "    return self.at;", "}", "",
            f"fn apply{k}<F: Fn(u64): u64>(f: F, x: u64): u64 {{", "    return f(x);", "}", "",
            f"pub fn gather{k}(seed: u64): u64 {{",
            "    var items = ArrayList<u64>.new();",
            f"    for (v in Steps{k} {{ left: {layer.steps}, at: seed % 101 }}) {{",
            "        items.push(v * 3 % 997);", "    }",
            "    let offset: u64 = seed % 13;",
            f"    let weigh = fn(x: u64): u64 => (x + offset) % {layer.weigh_mod};",
            "    var sum: u64 = 0;",
            "    for (var i: usize = 0; i < items.len(); i += 1) {",
            f"        sum += apply{k}(weigh, items[i]);", "    }",
            "    return sum;", "}", "",
            f"pub fn vortex{k}(value: u64): u64 {{",
            f"    let u = Unit{k} {{ seed: value % 10007 }};",
            f"    let g = Gauge{k} {{ level: value % 811, bias: {layer.bias} }};",
            f"    var total: u64 = mix{k}({crux_args(layer.arity)}, value);"]
    if cross is not None:
        out += [f"    total = total + {cross.name}::mix{cross.index}({crux_args(layers_arity(cross))}, value);"]
    out += [f"    total = total + gather{k}(value);", "    return total % 1000003;", "}"]
    return out


def mix_head(k, params, args, arity):
    """`crux fmt` layout: one line up to 100 columns, else one parameter per line."""
    head = f"pub fn mix{k}<{params}>({args}, seed: u64): u64 {{"
    if len(head) <= 100:
        return [head]
    return ([f"pub fn mix{k}<{params}>("] + [f"    {ARG_NAMES[i]}: &{TYPE_PARAMS[i]}," for i in range(arity)] +
            ["    seed: u64", "): u64 {"])


def layers_arity(module):
    return 3 + module.index % 4  # Layer.arity of that module


RUN_TAIL = "    return total;\n}\n"


def crux_module(layer, layers):
    k = layer.k
    text = gp.crux_module(layer.module)
    head = f"module {layer.module.name};\n\n"
    assert text.startswith(head) and text.endswith(RUN_TAIL)
    text = (head + "import std::collection::ArrayList;\nimport std::iter;\n\n" + text[len(head):-len(RUN_TAIL)] +
            f"    total = (total + vortex{k}(total)) % 1000003;\n" + RUN_TAIL)
    out = [""] + crux_layer(layer)
    for test in layer.tests:
        out += [""] + test.crux(layers)
    return text + "\n".join(out) + "\n"


# ---------------------------------------------------------------------------------------------
# C++ emission.


def cpp_header_layer(layer):
    k, cross = layer.k, layer.cross
    members = [f"    [[nodiscard]] std::uint64_t score{k}() const {{ return (seed * {layer.unit_mul}u + "
               f"{layer.unit_add}u) % 65521u; }}"]
    gauges = [f"    [[nodiscard]] std::uint64_t score{k}() const {{ return (level * {layer.gauge_mul}u + bias) % "
              "65521u; }"]
    if cross is not None:
        j = cross.index
        members.append(f"    [[nodiscard]] std::uint64_t score{j}() const {{ return (seed * {layer.cross_mul}u + "
                       f"{layer.cross_add}u) % 65521u; }}")
        gauges.append(f"    [[nodiscard]] std::uint64_t score{j}() const {{ return (level * {layer.cross_gauge}u + "
                      "std::uint64_t{bias} * 2u) % 65521u; }")
    params = ", ".join(f"Score{k} {TYPE_PARAMS[i]}" for i in range(layer.arity))
    args = ", ".join(f"const {TYPE_PARAMS[i]}& {ARG_NAMES[i]}" for i in range(layer.arity))
    out = ["template <typename T>",
           f"concept Score{k} = requires(const T& t) {{",
           f"    {{ t.score{k}() }} -> std::same_as<std::uint64_t>;", "};", "",
           f"struct Unit{k} {{", "    std::uint64_t seed;"] + members + ["};", "",
           f"struct Gauge{k} {{", "    std::uint64_t level;", "    std::uint32_t bias;"] + gauges + ["};", "",
           "template <typename A, typename B>", f"struct Pair{k} {{", "    A left;", "    B right;", "};", "",
           "template <typename T>", f"struct Slot{k} {{", "    bool full;", "    T item;", "};", "",
           "template <typename T>", f"Slot{k}<T> slot{k}(T item, bool keep) {{",
           "    if (keep) {", f"        return Slot{k}<T>{{true, item}};", "    }",
           f"    return Slot{k}<T>{{false, T{{}}}};", "}", "",
           f"template <{params}>", f"std::uint64_t mix{k}({args}, std::uint64_t seed) {{",
           f"    const Pair{k}<std::uint64_t, std::uint64_t> pair{{a.score{k}(), seed % {layer.pair_mod}u}};",
           "    std::uint64_t total = pair.left + pair.right;",
           f"    const Slot{k}<std::uint64_t> held = slot{k}(b.score{k}(), seed % 2u == 0u);",
           f"    const std::uint64_t bonus = held.full ? held.item : {layer.empty}u;",
           f"    total = total + bonus + c.score{k}() * 3u;"]
    out += [f"    total = total + {ARG_NAMES[i]}.score{k}() * {i + 1}u;" for i in range(3, layer.arity)]
    out += ["    return total % 65521u;", "}", "",
            f"std::uint64_t gather{k}(std::uint64_t seed);",
            f"std::uint64_t vortex{k}(std::uint64_t value);", ""]
    return out


def cpp_body_layer(layer):
    k, cross = layer.k, layer.cross
    out = [f"struct Steps{k} {{", "    std::uint64_t left;", "    std::uint64_t at;", "",
           "    std::optional<std::uint64_t> next() {", "        if (left == 0u) {", "            return std::nullopt;",
           "        }", "        left -= 1u;", f"        at = (at * {layer.step_mul}u + {layer.step_add}u) % 1009u;",
           "        return at;", "    }", "};", "",
           f"template <std::invocable<std::uint64_t> F>", f"static std::uint64_t apply{k}(F f, std::uint64_t x) {{",
           "    return f(x);", "}", "",
           f"std::uint64_t gather{k}(std::uint64_t seed) {{",
           "    std::vector<std::uint64_t> items;",
           f"    Steps{k} steps{{{layer.steps}u, seed % 101u}};",
           "    while (const std::optional<std::uint64_t> v = steps.next()) {",
           "        items.push_back(*v * 3u % 997u);", "    }",
           "    const std::uint64_t offset = seed % 13u;",
           f"    const auto weigh = [offset](std::uint64_t x) {{ return (x + offset) % {layer.weigh_mod}u; }};",
           "    std::uint64_t sum = 0;",
           "    for (const std::uint64_t item : items) {", f"        sum += apply{k}(weigh, item);", "    }",
           "    return sum;", "}", "",
           f"std::uint64_t vortex{k}(std::uint64_t value) {{",
           f"    const Unit{k} u{{.seed = value % 10007u}};",
           f"    const Gauge{k} g{{.level = value % 811u, .bias = {layer.bias}u}};",
           f"    std::uint64_t total = mix{k}({cpp_args(layer.arity)}, value);"]
    if cross is not None:
        out += [f"    total = total + {cross.name}::mix{cross.index}({cpp_args(layers_arity(cross))}, value);"]
    out += [f"    total = total + gather{k}(value);", "    return total % 1000003u;", "}", ""]
    return out


def replace_once(text, old, new):
    assert text.count(old) >= 1, old
    return text.replace(old, new, 1)


def cpp_header(layer):
    text = gp.cpp_header(layer.module)
    text = replace_once(text, "#include <cstdint>\n", "#include <concepts>\n#include <cstdint>\n")
    tail = f"}}  // namespace {layer.module.name}\n\n#endif\n"
    assert text.endswith(tail)
    return text[:-len(tail)] + "\n".join(cpp_header_layer(layer)) + "\n" + tail


def cpp_module(layer):
    k, name = layer.k, layer.module.name
    text = gp.cpp_module(layer.module)
    text = replace_once(text, "#include <cstdint>\n#include <span>\n",
                        "#include <concepts>\n#include <cstdint>\n#include <optional>\n#include <span>\n"
                        "#include <vector>\n")
    text = replace_once(text, f"namespace {name} {{\n\n", f"namespace {name} {{\n\n" +
                        "\n".join(cpp_body_layer(layer)) + "\n")
    tail = f"    return total;\n}}\n\n}}  // namespace {name}\n"
    assert text.endswith(tail)
    return text[:-len(tail)] + f"    total = (total + vortex{k}(total)) % 1000003u;\n" + tail


def cpp_tests(layer, layers):
    name = layer.module.name
    out = [f'#include "{name}.hpp"', "", "#include <cstdint>", "", f"namespace {name} {{", ""]
    for test in layer.tests:
        out += test.cpp(layers) + [""]
    out += ["int run_tests() {", "    int failed = 0;"]
    out += [f"    failed += test_{t.index}() ? 0 : 1;" for t in layer.tests]
    out += ["    return failed;", "}", "", f"}}  // namespace {name}"]
    return "\n".join(out) + "\n"


def cpp_tests_main(app):
    out = ["#include <cstdio>", ""]
    for module in app.modules:
        out += [f"namespace {module.name} {{", "int run_tests();", "}"]
    out += ["", "int main() {", "    int failed = 0;"]
    out += [f"    failed += {m.name}::run_tests();" for m in app.modules]
    out += ['    std::printf("%d failed\\n", failed);', "    return failed == 0 ? 0 : 1;", "}"]
    return "\n".join(out) + "\n"


# ---------------------------------------------------------------------------------------------
# Model, tests, edit, emission, project.json.

TEST_KINDS = ("mix", "mix", "gather", "slot", "vortex")
TEST_LINES_OF = {"mix": 5, "gather": 3, "slot": 8, "vortex": 3}  # + 1 blank line each


def add_tests(layers, rng, per_module):
    for layer in layers:
        used = 0
        while used < per_module:
            kind = rng.pick(TEST_KINDS)
            if kind == "mix":
                inputs = {"seed": rng.between(0, 9999), "level": rng.between(0, 810), "bias": rng.between(0, 9),
                          "value": rng.between(1, 99999)}
            elif kind == "slot":
                inputs = {"value": rng.between(1, 99999), "keep": rng.below(2) == 0}
            else:
                inputs = {"value": rng.between(1, 99999)}
            layer.tests.append(Test(layer, len(layer.tests), kind, inputs))
            used += TEST_LINES_OF[kind] + 1


def pick_edit(model, layers, op, salt):
    if op != "test":
        return gp.pick_edit(model, op, salt)
    app = model["packages"][-1]
    module = app.modules[len(app.modules) // 2]
    test = layers[module.index].tests[0]
    test.inputs["value"] += salt
    return {"module": module.name, "test": test.name, "package": "app"}


def emit(model, layers):
    files = {}
    rsp, test_rsp = [], []
    app = model["packages"][-1]
    for package in model["packages"]:
        root = f"crux/{gp.package_dir(package)}"
        files[f"{root}/crux.toml"] = gp.manifest(package)
        files[f"{root}/.gitignore"] = "/.crux/\n"
        if package.app:
            files[f"{root}/src/main.cx"] = gp.crux_main(model)
        else:
            files[f"{root}/src/lib.cx"] = (f"module lib;\n\npub fn package_index(): u64 {{\n"
                                           f"    return {package.index};\n}}\n")
        for module in package.modules:
            layer = layers[module.index]
            files[f"{root}/src/{module.name}.cx"] = crux_module(layer, layers)
            files[f"cpp/{package.alias}/{module.name}.hpp"] = cpp_header(layer)
            files[f"cpp/{package.alias}/{module.name}.cpp"] = cpp_module(layer)
            files[f"cpp/{package.alias}/{module.name}_test.cpp"] = cpp_tests(layer, layers)
            rsp.append(f"{package.alias}/{module.name}.cpp")
            if package.app:
                test_rsp.append(f"{package.alias}/{module.name}_test.cpp")
    files[f"cpp/{app.alias}/main.cpp"] = gp.cpp_main(model)
    files[f"cpp/{app.alias}/tests_main.cpp"] = cpp_tests_main(app)
    files["cpp/sources.rsp"] = "\n".join(rsp + [f"{app.alias}/main.cpp"]) + "\n"
    files["cpp/tests.rsp"] = "\n".join(rsp + test_rsp + [f"{app.alias}/tests_main.cpp"]) + "\n"
    return {path: text.encode() for path, text in files.items()}


TWINS = {
    "crux": {"directory": "crux", "manifest": "crux/app/crux.toml", "tests": "crux test"},
    "cpp": {"directory": "cpp", "response_file": "sources.rsp", "tests_response_file": "tests.rsp",
            "tests_binary": "app_tests", "std": "c++20"},
}


def generate(seed, edit="none", salt=1, modules=None, packages=None, lines=None, test_lines=None):
    modules = MODULES if modules is None else modules
    packages = PACKAGES if packages is None else packages
    lines = BASE_LINES * modules // MODULES if lines is None else lines
    test_lines = TEST_LINES * modules // MODULES if test_lines is None else test_lines
    if not (lines >= 1 and 1 <= packages <= modules):
        raise ValueError("need lines >= 1 and 1 <= packages <= modules")
    if edit not in EDITS:
        raise ValueError(f"vortex edit must be one of {', '.join(EDITS)}")
    if salt < 1 or (salt != 1 and edit not in gp.SALTED + ("test",)):
        raise ValueError(f"--salt must be >= 1 and only differs from 1 for {', '.join(gp.SALTED)}, test")
    model = gp.build_model(seed, lines, modules, packages)
    rng = gp.Rng(seed * 0x5DEECE66D + 0xB)  # vortex stream: independent of the base model's draws
    layers = [Layer(m, rng) for m in model["modules"]]
    add_tests(layers, rng, test_lines // modules)
    edit_info = pick_edit(model, layers, edit, salt)
    files = emit(model, layers)
    exit_code, final_total, calls, reached = evaluate(model, layers)
    crux_files = [data for path, data in files.items() if path.endswith(".cx")]
    crux_bytes = sum(len(data) for data in crux_files)
    crux_lines = sum(data.count(b"\n") for data in crux_files)
    test_count = sum(len(layer.tests) for layer in layers)
    test_lines_out = sum(len(t.crux(layers)) + 1 for layer in layers for t in layer.tests)
    app = model["packages"][-1]
    importers = sorted(len(m.importers) for m in model["modules"])
    info = {
        "format_version": gp.FORMAT_VERSION,
        "vortex_format": VORTEX_FORMAT,
        "generator": "scripts/gen_project.py --shape vortex",
        "seed": seed,
        "size": "vortex",
        "edit": edit,
        "edit_salt": salt,
        "edit_target": edit_info,
        "shape": {"lines_target": lines, "test_lines_target": test_lines, "modules": modules,
                  "packages": packages, "depth": model["depth"],
                  "imports": sum(len(m.imports) for m in model["modules"]),
                  "max_fan_in": importers[-1], "median_fan_in": importers[len(importers) // 2],
                  "functions": sum(len(m.fns) for m in model["modules"])},
        "crux": {"manifest": "crux/app/crux.toml", "files": len(crux_files), "lines": crux_lines,
                 "test_lines": test_lines_out, "main_lines": crux_lines - test_lines_out,
                 "bytes": crux_bytes, "bytes_per_line": round(crux_bytes / crux_lines, 2)},
        "twins": TWINS,
        "expected_exit": exit_code,
        "expected_total": final_total,
        "expected_test_exit": 0,
        "tests": test_count,
        "app_tests": sum(len(layers[m.index].tests) for m in app.modules),
        "dynamic_calls": calls,
        "functions_reached": reached,
    }
    files["project.json"] = (gp.json.dumps(info, indent=2, sort_keys=True) + "\n").encode()
    return files, info
