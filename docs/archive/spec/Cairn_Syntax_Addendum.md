# Cairn interface ownership and inline addendum

Design addendum 0.3 — 16 November 2026

Apply this addendum alongside Cairn design draft 0.2 and its C interoperability addendum. It replaces the interface implementation syntax in section 11, confirms the existing explicit ownership-transfer rules in sections 5–6, and clarifies the optimization hints in section 13. It does not replace the rest of the language specification or claim that the running compiler already implements these rules.

## 1. Decisions

| Area | Current decision |
| --- | --- |
| Interface conformance | Declare it on the type: `struct Sprite: Drawable` |
| Implementing methods | Ordinary definitions: `fn Sprite.draw(...)` |
| Multiple interfaces | Comma-separated: `struct Sprite: Drawable, Serializable` |
| Rust-style implementation blocks | Not part of the accepted source syntax |
| Ownership transfers | Keep explicit `move` for existing noncopyable values |
| Newly produced owned temporaries | Transfer directly, without an extra keyword |
| Implicit moves everywhere | A possible future experiment, not an adopted change |
| `inline` / `noinline` | Optional optimization hints; neither is required for ordinary functions |

## 2. Interface declaration and implementation

```c
interface Drawable {
    fn draw(self: &Self, canvas: &mut Canvas);
}

struct Sprite: Drawable {
    texture: Handle<Texture>;
    position: Vec2;
}

fn Sprite.draw(self: &Sprite, canvas: &mut Canvas) {
    canvas.draw_texture(self.texture, self.position);
}
```

`Self` means the concrete implementing type within an interface requirement. `Sprite: Drawable` explicitly promises the required methods. Method bodies remain ordinary receiver-qualified function definitions, not a second implementation-block language.

The compiler MUST verify conformance before allowing the type to satisfy an interface constraint or form an interface reference. Merely having methods with matching names does not establish conformance.

An implementation must match the requirement's receiver capability, parameter types and ownership modes, return type, error type, async behavior, and unsafe obligations after substituting the implementing type for `Self`. Parameter names do not affect type identity. No implicit cloning, ownership conversion, error conversion, or capability strengthening is inserted to make a signature fit.

Conformance is declared in the type's defining module, and the methods satisfying it are defined in that module. Reopening a foreign type, attaching conformance through a transparent alias, or searching unrelated packages for matching extension methods is not supported. A program can introduce a local adapter struct around a foreign type instead.

For an externally exposed public type implementing a public interface, required implementing methods must be public. Module-local types/interfaces may use private methods. Conformance must not silently change a method's visibility.

### Multiple interfaces

```c
struct Sprite: Drawable, Serializable {
    // Fields.
}
```

One ordinary method may satisfy the same compatible requirement from multiple interfaces. If interfaces require the same method name with incompatible signatures, conformance is rejected; Cairn does not choose an implementation by declaration order or add overload resolution. Use distinct methods/interfaces or adapter types. Listing the same interface twice is an error.

This colon introduces interface conformance, not inheritance of fields or method bodies. There are no interface default bodies or class inheritance introduced by this addendum. The existing restriction of one named interface per generic type parameter remains unchanged; multiple conformances on a struct do not introduce complex generic-constraint expressions.

### Dispatch, layout, and borrowing

```c
fn draw_one<T: Drawable>(value: &T, canvas: &mut Canvas) {
    value.draw(canvas);
}

fn draw_dynamic(value: &Drawable, canvas: &mut Canvas) {
    value.draw(canvas);
}
```

The first form uses static interface-constrained dispatch; the second explicitly uses a dynamic interface reference. At a typed borrowing boundary, a reference to a verified conforming concrete type may form the corresponding interface reference. This is a compiler-defined borrow-preserving conversion, not implicit allocation or a user-defined conversion.

Exclusive access cannot be created from a read-only reference. Interface references retain the original loan and obey the same no-escape restrictions as other references. An interface cannot bypass the ban on user-returned borrowed references or borrowed fields. Object-safety restrictions from the base specification still apply.

Declaring conformance adds no hidden fields or mandatory per-instance vtable pointer. It does not change a struct's copyability, ownership, destructor behavior, or C layout. A `c struct` may conform under the same rules without changing its foreign representation; native interface references still cannot cross a C ABI directly. Scalar/alias conformance syntax and retroactive external conformance are not introduced.

### Parser and compiler migration

The canonical declaration form is:

```ebnf
struct_decl = [ "public" ] [ "c" | "reflect" ] "struct" identifier
              [ generic_params ] [ ":" interface_name { "," interface_name } ]
              "{" { field } "}" ;
```

Interface names resolve through normal module paths. Generic structs use this same declaration site. Recursive conformance constraints and interface inheritance remain outside this change.

Replace older examples of `impl Drawable for Sprite { ... }` by adding `: Drawable` to `Sprite` and placing its method definitions at module scope. Do not keep both syntaxes as undocumented alternatives. The compiler may retain an internal conformance/implementation table; internal representation does not dictate source syntax.

## 3. Explicit ownership transfers remain the current rule

```c
struct Image {
    pixels: Array<u8>;
}

fn inspect(image: &Image);
fn resize(image: &mut Image);
fn upload(image: Image);

fn example() {
    var image = Image { pixels: Array<u8>.filled(64, 0) };

    inspect(&image);
    resize(&mut image);
    upload(move image);

    // inspect(&image); // Error: ownership was transferred.
}
```

`upload` takes an owning value; `inspect` and `resize` borrow it. The transfer remains visible at the call site. The compiler does not silently turn `upload(image)` into a move or a clone.

The same rule applies to other consuming positions:

```c
let destination = move source;
let wrapper: Wrapper = { image: move image };
return move result;
return ok(move result);
```

These are independent syntax examples. A named noncopyable value needs `move` when assigned, passed by value, inserted into an owning aggregate, returned, or captured by ownership. A use after transfer remains an error. Existing borrow conflicts and destructor-transfer behavior are unchanged.

### Avoiding unnecessary repetition

An owned value produced directly by an expression has no existing binding whose ownership must be marked as leaving:

```c
upload(Image { pixels: Array<u8>.filled(64, 0) });
return Image { pixels: Array<u8>.filled(64, 0) };
return ok(Image { pixels: Array<u8>.filled(64, 0) });
```

Likewise a factory call returning an owner can initialize a local or be forwarded directly. No `move` is required around the fresh temporary. Copyable scalars and eligible aggregates still copy normally. Compiler-defined temporary reborrowing of an existing `&mut T` for a call remains permitted; this does not transfer ownership of the referent or duplicate its exclusive access.

Closure ownership captures retain the explicit `move name` form from the base specification. This addendum does not introduce silent capture-by-ownership or make escaping borrowed closures valid. Task argument/capture transfers follow the same existing rules when concurrency is implemented.

### Implicit-move experiment

Removing explicit `move` is not part of this revision. A separate future experiment may compare representative programs for reading clarity, accidental consuming calls, diagnostic quality, and annotation burden. It must keep the same safety model and measure usability rather than assume fewer keywords means clearer code.

Do not add a partially implicit default, a new ownership-transfer symbol, or an unadvertised compiler flag during this update. Any future adoption requires a deliberate specification/test change. In particular, a required explicit move must not be automatically inserted as a machine-applicable fix merely because it makes the program compile; it can invalidate subsequent uses or change intended resource ownership. A diagnostic can explain both consuming and borrowing alternatives for review.

## 4. Inline functions without headers

```c
inline fn square(value: f32): f32 {
    return value * value;
}
```

In Cairn, `inline` asks the optimizer to consider substituting a function's body at a call site instead of making an ordinary call. It is unrelated to header inclusion, multiple-definition permission, syntax macros, or whether a function is visible to another module. Those language/linkage rules remain independent.

The compiler may inline ordinary functions without an annotation. It may decline an `inline` request, especially in development builds prioritizing compilation speed and debugging. `noinline` expresses the opposite preference; neither spelling establishes a correctness guarantee. There is no force-inline feature in this revision.

Within a module, the backend can already inspect function bodies. Across modules, the compiler can make selected typed bodies/IR available through explicit optimization metadata; this does not require source headers. Body availability and inlining are separate choices. A declaration alone, including a plain imported C function signature, does not supply an inlineable implementation.

If a caller actually depends on another module's body for inlining or specialization, that body hash becomes a build-cache dependency. Changing it may rebuild affected callers. Unrelated non-inlined callers should retain the normal interface-only dependency behavior. Cross-module optimization is not a reason to parse every dependency's source on every edit.

Inlining MUST NOT change argument evaluation count/order, ownership transfer, borrowing restrictions, cleanup, error propagation, panic semantics, or the asynchronous execution model. Required runtime checks remain unless proven unnecessary. A function is checked under its own declared signature; an optimizer that can see one caller does not legalize an invalid function body.

`const fn` governs eligibility for compile-time evaluation and is separate from `inline`. Constant folding may occur without either annotation when semantics permit. Taking a function address or exporting a C symbol still requires the appropriate callable implementation/symbol regardless of which internal calls are inlined. Ordinary `inline fn` does not emit its body into a generated C header or change its ABI.

The default guidance is to omit `inline` from application code unless profiling/build measurements justify a hint. Use optimization reports to explain actual decisions; do not write tests requiring one exact assembly expansion as a language guarantee. Benchmark call overhead, code size, and compilation/rebuild cost together.

## 5. Diagnostics and acceptance cases

Retain existing E0201–E0205 ownership diagnostics. Add these interface diagnostics once the corresponding syntax/semantic capability is advertised:

| Code | Meaning |
| --- | --- |
| E0701 | Legacy implementation-block syntax is not accepted |
| E0702 | A declared interface requirement has no implementation |
| E0703 | Implementing method has an incompatible signature or effects |
| E0704 | Type has not explicitly declared the required conformance |
| E0705 | Conformance method is being attached outside the defining module |
| E0706 | Same-named interface requirements have incompatible signatures |
| E0707 | Public conformance has an insufficiently visible method |
| E0708 | Interface conformance is listed more than once |

Related spans should point to the type's conformance list, the interface requirement, and the conflicting/missing method as appropriate. Implicit-move alternatives must not appear as currently supported capability hints. Existing schema-versioned JSON output remains applicable; no schema change is required by these additional codes.

`syntax_adjustment_cases.json` supplements the existing 26 core and 35 C-interop seed cases. It contains designed examples, not executed compiler results. The coding agent should migrate earlier interface fixtures to the new declaration form and preserve their expected behaviors. Ownership cases must continue rejecting omitted transfers and use-after-move. Inline tests check behavior and safety in both build modes, not mandatory expansion.

## 6. Focused update for the active coding agent

Continue the current Cairn implementation and apply this addendum alongside the existing draft 0.2 specification and C addendum. Do not restart completed work.

1. Replace `impl Interface for Type` source syntax with `struct Type: Interface` and ordinary `fn Type.method(...)` implementations. Support comma-separated conformances and verify exact requirements in the defining module. Update parser/formatter, resolver, capability/API queries, examples, and relevant tests together.
2. Keep explicit `move` for existing noncopyable values in every consuming position. Preserve fresh-temporary transfer and short reborrowing rules. Do not implement the earlier conversational implicit-move proposal as the default.
3. Treat `inline`/`noinline` as optional backend hints. Automatic inlining does not need source headers or explicit annotations. Preserve exported symbols, safety checks, and interface/body cache dependencies. Clarify help text rather than redesigning module linkage.
4. Add the supplied acceptance cases when the relevant milestone exists. Report unsupported capabilities as unsupported, not passed. Do not weaken original safety tests to accept implicit transfers.
5. Keep the implementation status honest: this addendum changes an interface declaration form, confirms ownership rules, and clarifies optimization behavior. It does not authorize extra inheritance, unchecked release modes, hidden allocation, or unrestricted reflection/macros.

The surrounding LLVM, C ABI, text, error, cleanup, concurrency, and cross-platform contracts remain in force.
