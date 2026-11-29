#pragma once
// L-7 slice 3: the `const fn` interpreter (docs/architecture/rhift-language-needs.md `## L-7`).
// Walks a const fn's checked body (Expr / Stmt trees after the checker typed them) over
// integer and bool scalars: locals, arithmetic, comparisons, `if` / `while` / `break` /
// `continue` / `return`, calls to other checked const fns. Fixed budget (D1055): 1M steps and
// call depth 256 per top-level evaluation; going over is an error, never a hang.
#include "crux.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace crux::const_eval {

constexpr uint64_t step_budget = 1'000'000;
constexpr int depth_budget = 256;

// The checked const fn a Call names (by its resolved callee), or nullptr when the callee is
// no const fn whose body is ready to run.
using Resolve = std::function<const Function*(const Expr& call)>;

// L-7 slice 6: a generic const fn runs per call with its type arguments. The checker
// substitutes them into a type that mentions the fn's parameters and lays out the concrete
// result of `memory::size_of` / `align_of` (an unfolded layout query in a generic body).
struct Generics {
    std::function<Type(const Function& generic, const std::vector<Type>& args, const Type& t)>
        substitute;
    std::function<std::optional<Wide>(const std::string& query, const Type& t)> layout;
    const Program* program = nullptr;
    std::string site_module = {};
};

// L-7 slice 4b: a Machine value. A scalar is `bits` (a float = its f64 bit pattern); a struct
// is `parts` in field-index order, an array its elements, a `StringView` literal `text` (the
// static type says which).
struct Value {
    Wide bits = 0;
    std::vector<Value> parts;
    std::optional<std::string> text = std::nullopt;
    Value() = default;
    Value(Wide b) : bits(b) {} // NOLINT(google-explicit-constructor): scalars read as values
};

struct Outcome {
    std::optional<Wide> value;
    // The whole result (an aggregate's parts too); set whenever `value` is.
    std::optional<Value> full;
    // Set when evaluation started but failed (budget, overflow, division by zero): the
    // reason, reported by the caller as a diagnostic naming its constant context.
    std::string error;
    Span at = {};
};

// L-7 slice 4: a float-typed Outcome value is the f64 bit pattern; this decodes it.
double float_value(Wide bits);

// Evaluates a checked expression with no locals (a const initializer, a static_assert
// condition): folded constants, operators, calls to const fns.
// Without `generics`, a generic const fn call fails evaluation (E0835 at the caller).
Outcome expression(const Expr& e, const Resolve& resolve, const Generics* generics = nullptr);
// UA2: `e` from the body of generic `instance_of` (a default interface body, a generic fn),
// evaluated as that body's instance for `type_args` (a deferred block `static_assert` over
// `meta::has_hidden<Self>()`).
Outcome expression_in(const Expr& e, const Resolve& resolve, const Generics& generics,
                      const Function& instance_of, std::vector<Type> type_args);
// Calls `f` with already folded argument values; a generic `f` runs as the instance for
// `type_args` through `generics` (an array length `u8[stride_of<T>()]`).
Outcome call(const Function& f, const std::vector<Wide>& args, const Resolve& resolve,
             const Generics* generics = nullptr, std::vector<Type> type_args = {});

// The first construct of a checked const fn body outside the v1 subset (E0901 names it), as
// (span, what); nullopt when the whole body can run at compile time.
std::optional<std::pair<Span, std::string>>
refused_construct(const Function& f, const Resolve& resolve, const Program* program = nullptr);

} // namespace crux::const_eval
