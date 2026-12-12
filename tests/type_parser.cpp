#include "crux.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <utility>

static_assert(alignof(decltype(crux::Expr::constant)) >= 16,
              "compiler constant storage must retain the alignment of its 128-bit value");

namespace {
using crux::Type;

void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

Type parameter(const std::string& spelling) {
    crux::Source source{"type-test.cx", "module types; fn f(value:" + spelling + "){}", {}};
    auto module = crux::parse(source, crux::lex(source));
    require(source.diagnostics.empty(), "unexpected type parse error");
    return module.functions.at(0).parameters.at(0).type;
}

// Reference: the original scan-from-start definition of Source::position.
std::pair<size_t, size_t> scanned_position(const std::string& text, size_t byte) {
    size_t line = 1, column = 1;
    for (size_t i = 0; i < std::min(byte, text.size()); ++i) {
        auto c = static_cast<unsigned char>(text[i]);
        if (c == '\n') {
            ++line;
            column = 1;
        } else if ((c & 0xc0) != 0x80) {
            ++column;
        }
    }
    return {line, column};
}

void require_scanned(const crux::Source& source, const char* message) {
    // Every byte, including one just after each '\n' and positions past the end.
    for (size_t byte = 0; byte <= source.text.size() + 3; ++byte) {
        require(source.position(byte) == scanned_position(source.text, byte), message);
    }
}

void source_positions() {
    const std::string first = "\n\nmodule caf\xc3\xa9;\r\n// \xe2\x82\xac x\n\nfn f(){}\n";
    crux::Source source{"positions.cx", first, {}};
    require_scanned(source, "unvalidated position must match a scan from the file start");
    source.validate();
    require(source.line_starts.size() == 7, "validate must index every line start");
    require_scanned(source, "indexed position must match a scan from the file start");
    require(source.position(first.size() + 100) == source.position(first.size()),
            "positions past the end must clamp to the end");
    const crux::Source copy = source;
    require_scanned(copy, "a copied source must keep a valid index");
    // Same-size replacement before validation (the entry's text is assigned, then validated):
    // the unindexed scan reads the current text, and re-validation re-indexes it.
    crux::Source swapped{"swap.cx", "ab\ncd\nef", {}};
    require_scanned(swapped, "unvalidated position must scan the current text");
    swapped.text = "a\nbcd\nef";
    require_scanned(swapped, "a same-size replacement must be scanned as it stands");
    swapped.validate();
    swapped.text = "abcd\ne\nf";
    swapped.validate();
    require_scanned(swapped, "re-validation must re-index a same-size replacement");
    // A size change after validation is detected and falls back to the scan.
    source.text = "module x;\nfn g(){}";
    require_scanned(source, "position must not use an index built for other text");
    source.text.clear();
    require(source.position(5) == std::pair<size_t, size_t>{1, 1}, "empty text is line 1 column 1");
}

void declaration_capture_scopes() {
    crux::Source source{"closures.cx",
                        R"(module closures;
                           fn prior(stale: i32) {}
                           test "fresh" { discard fn(): i32 => 1; }
                           fn another(stale: i32) {}
                           bench "fresh" (b: &mut test::Bencher) { discard fn(): i32 => 2; })",
                        {}};
    auto module = crux::parse(source, crux::lex(source));
    require(source.diagnostics.empty(), "unexpected closure parse error");
    const auto& test = module.functions.at(4);
    const auto& bench = module.functions.at(5);
    require(test.closure && test.closure_outer.empty(),
            "test closure inherited a parameter from another declaration");
    require(bench.closure && bench.closure_outer == std::vector<std::string>{"b"},
            "bench closure should see only the benchmark parameter");
}

void sealed_method_closure_scopes() {
    crux::Source source{"sealed.cx",
                        R"(module sealed;
                           fn Slice<T: ops::Eq + ops::Order>.bounded(self: Self) {
                               discard fn(v: T): T => v;
                           }
                           fn SliceMut.generic<U>(self: Self) {
                               discard fn(v: T, other: U): U => other;
                           }
                           fn Option.plain(self: Self) {
                               discard fn(v: T): T => v;
                               discard fn(v: i32): i32 => v;
                           }
                           fn unrelated() { discard fn(v: T): T => v; })",
                        {}};
    auto module = crux::parse(source, crux::lex(source));
    require(source.diagnostics.empty(), "unexpected sealed method parse error");
    const auto& bounded = module.functions.at(4).generics;
    require(bounded.size() == 1 && bounded[0].name == "T" &&
                bounded[0].bounds == std::vector<std::string>{"ops.Eq", "ops.Order"},
            "Slice closure lost the owner's bounds");
    const auto& generic = module.functions.at(5).generics;
    require(generic.size() == 2 && generic[0].name == "T" && generic[1].name == "U",
            "SliceMut closure needs the owner parameter before the method parameter");
    const auto& plain = module.functions.at(6).generics;
    require(plain.size() == 1 && plain[0].name == "T" && plain[0].bounds.empty(),
            "Option closure should inherit only the unbounded element type");
    require(module.functions.at(7).generics.empty() && module.functions.at(8).generics.empty(),
            "owner parameter leaked into a concrete closure or the next declaration");
}

void run() {
    declaration_capture_scopes();
    sealed_method_closure_scopes();
    source_positions();
    crux::Source preserved{
        "syntax-layout.cx",
        "\xef\xbb\xbfmodule syntax; // café\r\n/* keep\n * text */\nfn "
        "f(x:Result<i32,Result<i32,i32>>){var y:Result<i32,i32>=ok(x);discard y;}\n",
        {}};
    std::vector<crux::Trivia> trivia;
    auto original_tokens = crux::lex(preserved, &trivia);
    std::vector<crux::Span> pieces;
    for (const auto& token : original_tokens) {
        if (token.kind != crux::Token::End) {
            pieces.push_back(token.span);
        }
    }
    for (const auto& part : trivia) {
        pieces.push_back(part.span);
    }
    std::sort(pieces.begin(), pieces.end(),
              [](auto left, auto right) { return left.start < right.start; });
    size_t position = 0;
    for (auto part : pieces) {
        require(part.start == position && part.end > part.start,
                "tokens and trivia must partition every original byte exactly once");
        position = part.end;
    }
    require(position == preserved.text.size(),
            "lossless token stream must include trailing trivia");
    crux::SyntaxLayout layout;
    crux::parse(preserved, original_tokens, &layout);
    require(preserved.diagnostics.empty(), "layout collection must preserve parser acceptance");
    size_t previous = 0;
    for (const auto& token : layout.tokens) {
        require(token.span.start >= previous && token.span.end > token.span.start,
                "logical syntax tokens must occur once in source order");
        require(preserved.text.substr(token.span.start, token.span.end - token.span.start) ==
                    token.text,
                "logical tokens must retain exact source spans");
        previous = token.span.end;
    }
    require(std::count_if(layout.tokens.begin(), layout.tokens.end(),
                          [](const auto& token) { return token.text == ">"; }) == 3,
            "generic closers must expose parser token splits");
    struct PaddedConstant {
        char prefix = 0;
        crux::WideConstant constant;
    };
    static_assert(offsetof(PaddedConstant, constant) % 16 == 0);
    static_assert(sizeof(PaddedConstant) % 16 == 0);
    std::vector<PaddedConstant> constants(32);
    const auto large = crux::Wide{1} << 100;
    for (size_t i = 0; i < constants.size(); ++i) {
        constants[i].constant = i % 2 ? large : -large;
    }
    for (size_t i = 0; i < constants.size(); ++i) {
        require(static_cast<bool>(constants[i].constant) &&
                    *constants[i].constant == (i % 2 ? large : -large),
                "wide constants must survive aligned aggregate/array storage");
        constants[i].constant.reset();
        require(!constants[i].constant, "wide constant reset must clear presence");
    }
    // D44: the host integer holds far past u128 (fold intermediates), both signs.
    for (const auto huge : {crux::Wide{1} << 200, -(crux::Wide{1} << 254) * 2}) {
        constants[0].constant = huge;
        require(*constants[0].constant == huge && (huge > 0 ? huge >> 200 == 1 : huge >> 255 == -1),
                "wide constants must keep 2^200 and -2^255");
    }
    auto resource = Type{"Resource"};
    resource.traits = std::make_shared<crux::TypeTraits>();
    resource.traits->copyable = false;
    resource.traits->cleanup = true;
    auto unwrapped = Type::compose(Type::Owner, resource);
    unwrapped = *unwrapped.element;
    require(unwrapped == resource && !unwrapped.copyable() && unwrapped.needs_cleanup(),
            "assigning from an owned child must preserve its lifetime and traits");
    auto optional_reference = parameter("&Enemy?");
    require(optional_reference.form == Type::Optional &&
                optional_reference.element->form == Type::SharedReference &&
                optional_reference.element->element->name == "Enemy",
            "&T? must be an optional reference");
    require(optional_reference == parameter("(&Enemy)?"), "parenthesized reference identity");
    auto reference_to_optional = parameter("&(Enemy?)");
    require(reference_to_optional.form == Type::SharedReference &&
                reference_to_optional.element->form == Type::Optional,
            "&(T?) must borrow optional storage");
    require(reference_to_optional != optional_reference,
            "reference/optional grouping is nominally distinct");
    auto mutable_reference = parameter("&mut Enemy?");
    require(mutable_reference.form == Type::Optional &&
                mutable_reference.element->form == Type::MutableReference,
            "&mut T? must be an optional exclusive reference");
    auto mutable_optional = parameter("&mut (Enemy?)");
    require(mutable_optional.form == Type::MutableReference &&
                mutable_optional.element->form == Type::Optional,
            "&mut (T?) must borrow optional storage exclusively");
    auto optional_owner = parameter("own Image?");
    require(optional_owner.form == Type::Optional && optional_owner.element->form == Type::Owner,
            "own T? must be an optional owner");
    require(optional_owner == parameter("(own Image)?"), "optional owner identity");
    auto owner_of_optional = parameter("own (Image?)");
    require(owner_of_optional.form == Type::Owner &&
                owner_of_optional.element->form == Type::Optional,
            "own (T?) must own optional storage");
    require(owner_of_optional != optional_owner, "owner/optional grouping differs");
    require(parameter("(((i32)))") == Type{"i32"}, "grouping must preserve scalar identity");
    require(parameter("(game::Value)?") == parameter("game::Value?"),
            "qualified optional identity");
    auto nested = parameter("(i32?)?");
    require(nested.form == Type::Optional && nested.element->form == Type::Optional,
            "explicit grouping preserves nested optional layers");
    require(parameter(nested.name) == nested, "rendered nested type must preserve grouping");
    auto result = parameter("Result<i32, Error>");
    require(result.form == Type::Result && *result.element == Type{"i32"} &&
                *result.error == Type{"Error"},
            "Result preserves distinct success and error types");
    require(parameter(result.name) == result, "rendered result must preserve type identity");
    require(parameter("Result<Result<void,E>,E>").element->element->name == "void",
            "adjacent closing angles must parse nested result types");
    auto owned_result = Type::result(resource, Type{"i32"});
    require(!owned_result.copyable() && owned_result.needs_cleanup(),
            "Result propagates payload resource traits");
    require(Type::result(Type{"i32"}, resource).needs_cleanup(),
            "Result error payload also participates in cleanup");
    auto nested_result = Type::result(Type::result(resource, Type{"i32"}), Type{"bool"});
    require(!nested_result.copyable() && nested_result.needs_cleanup(),
            "nested results propagate resource traits through success and error layers");
    require(Type::compose(Type::Optional, nested_result).contains_result(),
            "optional result storage retains handling obligations");
    auto container = Type{"Container"};
    container.traits = std::make_shared<crux::TypeTraits>();
    auto reference = Type::compose(Type::SharedReference, container);
    auto owner = Type::compose(Type::Owner, container);
    container.traits->results = true;
    // R4a.7 (D148): an owner carries its payload's obligations, a reference carries none.
    require(container.contains_result() && !reference.contains_result() && owner.contains_result(),
            "forward nominal traits must expose result storage through owners, not references");
    auto error_child = Type::result(Type{"i32"}, resource);
    error_child = *error_child.error;
    require(error_child == resource && error_child.needs_cleanup(),
            "assignment from result error child retains descendant lifetime");
    require(Type::result(Type::compose(Type::SharedReference, Type{"i32"}), Type{"Error"})
                .contains_borrow(),
            "Result exposes borrowed payload storage to escape checking");
    for (const auto& spelling : {"i32??", "i32? ?", "(i32?)??"}) {
        crux::Source source{
            "type-test.cx", "module types; fn f(value:" + std::string(spelling) + "){}", {}};
        auto module = crux::parse(source, crux::lex(source));
        require(!source.diagnostics.empty() && source.diagnostics[0].code == "E0003",
                "repeated optional suffixes must be diagnosed");
    }
    // Interning lives for one compilation: a reset drops the table, and types built before it
    // stay valid (they own their names) and compare equal to the same type built after it.
    auto kept = Type::array(Type::result(Type{"i32"}, Type{"Error"}), 4);
    require(crux::interned_type_name_bytes() > 0, "composites are interned");
    crux::reset_type_interning();
    require(crux::interned_type_name_bytes() == 0, "reset drops every interned name");
    auto rebuilt = Type::array(Type::result(Type{"i32"}, Type{"Error"}), 4);
    require(kept == rebuilt && kept.name.str() == rebuilt.name.str(),
            "types built before a reset stay valid and equal to rebuilt ones");
}
// D237: the entry package differs per plan (the editor makes the open file's package the entry),
// so package spellings are bound per plan and never leak between plans or scopes.
std::unique_ptr<crux::SourcePlan> spelling_plan(const std::string& entry) {
    auto plan = std::make_unique<crux::SourcePlan>();
    plan->entry_package = entry;
    for (const auto& [id, name] : {std::pair{"p_app", "app"}, std::pair{"p_lib", "lib"}}) {
        crux::CompilerPackage package;
        package.name = package.label = name;
        plan->packages.emplace(id, package);
    }
    return plan;
}
void package_spellings_follow_their_plan() {
    const auto app_entry = spelling_plan("p_app");
    const auto lib_entry = spelling_plan("p_lib");
    const auto app_spellings = crux::package_spellings(*app_entry);
    const auto lib_spellings = crux::package_spellings(*lib_entry);
    const auto message = std::string("expected p_lib.lib.Point, found p_app.main.Mine");
    // No plan bound and none registered: identities pass through untouched.
    require(crux::display_name("p_lib.lib.Point") == "p_lib::lib::Point",
            "unbound names stay as is");
    {
        const crux::PackageSpellingScope scope(app_spellings);
        require(crux::display_name("p_lib.lib.Point") == "lib::lib::Point",
                "dependency spells by label");
        require(crux::display_name("p_app.main.Mine") == "main::Mine", "entry package spells bare");
        require(crux::user_text(message) == "expected lib::lib.Point, found main.Mine",
                "diagnostic text uses the bound plan");
        {
            // Another plan is bound for its own work, then the first binding is back.
            const crux::PackageSpellingScope inner(lib_spellings);
            require(crux::display_name("p_lib.lib.Point") == "lib::Point",
                    "inner scope: lib is the entry");
            require(crux::display_name("p_app.main.Mine") == "app::main::Mine",
                    "inner scope: app is a dependency");
            require(crux::user_text(message) == "expected lib.Point, found app::main.Mine",
                    "inner scope diagnostic text");
        }
        require(crux::display_name("p_lib.lib.Point") == "lib::lib::Point",
                "scope restores the outer plan");
        crux::set_package_spellings(lib_spellings); // a request re-binds after re-analysis
        require(crux::display_name("p_lib.lib.Point") == "lib::Point",
                "set_package_spellings rebinds");
    }
    require(crux::display_name("p_lib.lib.Point") == "p_lib::lib::Point",
            "leaving a scope unbinds");
    // The process default (CLI) applies only while nothing is bound, and a scope beats it.
    crux::register_package_names(*lib_entry);
    require(crux::display_name("p_app.main.Mine") == "app::main::Mine",
            "default spells the CLI plan");
    {
        const crux::PackageSpellingScope scope(app_spellings);
        require(crux::display_name("p_app.main.Mine") == "main::Mine",
                "a bound plan beats the default");
    }
    require(crux::display_name("p_app.main.Mine") == "app::main::Mine",
            "default is back after the scope");
}
// HX1.5 (alias-perf nit): a multi-unit pass moves each unit's new diagnostics to the root
// source on success and on Stop alike (instance placement used to merge on Stop only).
void merged_diagnostics_on_both_paths() {
    struct Unit {
        crux::Source* source;
    };
    crux::Source root{"root.cx", "module root;", {}};
    crux::Source other{"other.cx", "module other;", {}};
    std::vector<std::unique_ptr<Unit>> units;
    units.push_back(std::make_unique<Unit>(Unit{&root}));
    units.push_back(std::make_unique<Unit>(Unit{&other}));
    other.diagnostics.push_back({"E0100", "before the pass", {}, {}});
    crux::with_merged_diagnostics(root, units, [&] {
        crux::Diagnostic recorded{"E0102", "recorded, no stop", {}, {}};
        recorded.sequence = 1;
        other.diagnostics.push_back(recorded);
    });
    require(root.diagnostics.size() == 1 && root.diagnostics[0].message == "recorded, no stop",
            "a diagnostic recorded without a Stop must reach the root source");
    bool stopped = false;
    try {
        crux::with_merged_diagnostics(root, units,
                                      [&] { other.fail("E0103", "stopped", crux::Span{}); });
    } catch (const crux::Stop&) {
        stopped = true;
    }
    require(stopped, "a Stop must be rethrown after the merge");
    require(root.diagnostics.size() == 2 && root.diagnostics[1].message == "stopped",
            "a diagnostic that stops the pass must reach the root source");
}
} // namespace

int main() {
    try {
        run();
        package_spellings_follow_their_plan();
        merged_diagnostics_on_both_paths();
        std::puts("Type and compiler-storage tests passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Type grouping test failed: %s\n", error.what());
        return 1;
    }
}
