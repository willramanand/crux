# Coval module qualification and visibility update

Continue the existing Coval implementation. Preserve completed work, approved language semantics, and the separation between the `covalc` compiler and the provisional `coval` project tool.

Adopt `::` for module qualification and retain `.` for type/value members. Also incorporate the user's visibility decision: declarations are module-private by default, and exposure outside the defining module uses `pub`, replacing the earlier `public` spelling.

This update supersedes earlier dotted-module examples and `public` declarations. It does not introduce Rust-style implementation blocks, new ownership behavior, or additional generic syntax.

## 1. Canonical forms

| Purpose | Syntax |
| --- | --- |
| Module declaration | `module vortex::assets;` |
| Import | `import std::io;` |
| Import alias | `import std::io as console;` |
| Function through imported module | `io::print(...)` |
| Function through alias | `console::print(...)` |
| Fully qualified module function | `std::io::print(...)` |
| Module-qualified type | `graphics::Texture` |
| Member field | `texture.width` |
| Instance method | `texture.resize(...)` |
| Type-associated factory | `Texture.create(...)` |
| Factory on a module-qualified type | `graphics::Texture.create(...)` |
| Receiver-qualified definition | `pub fn Texture.resize(self: &mut Texture, ...)` |

Qualified calls and types obey existing dependency resolution, import availability, and visibility rules. Full qualification is not an escape hatch for private declarations or undeclared dependencies, and it must not trigger package fetching inside the compiler.

```c
module vortex::tools;

import std::io;
import graphics;

fn main() {
    let texture = graphics::Texture.create(64, 64);
    io::print("Width: {}", texture.width);
}
```

This is a syntax illustration, not a requirement to implement unavailable graphics or formatting APIs before testing module paths. Use small numeric fixtures for executable tests when the standard library is incomplete.

## 2. Keep namespace and member access distinct

`::` connects module path segments and selects a declaration from a module. `.` selects a field or method from a value, or an associated member from a type.

In `graphics::Texture.create(...)`, resolve `graphics::Texture` as the type, then `.create` as its factory. In `fn Texture.resize(...)`, the dot remains the method-definition separator. Do not migrate either form to `Texture::create` or `fn Texture::resize`.

Use `::` consistently in module declarations, imports, qualified expressions, qualified types, interface names, and generic constraints that reference another module. The single `:` remains the separator in `name: Type` and `struct Type: Interface`. These are separate parser roles.

Do not introduce a leading global `::`, Rust-style `::<...>` invocation, associated-type projection syntax, or alternative generic mechanisms as part of this change. `::` has the one narrow module-qualification role. Reject old module-member expressions such as `io.print(...)` with a useful migration diagnostic rather than silently treating modules as ordinary objects.

## 3. Visibility uses pub

```c
module graphics;

pub struct Texture {
    handle: u64;
    pub width: u32;
}

fn validate_width(value: u32): bool {
    return value > 0;
}

pub fn Texture.get_handle(self: &Texture): u64 {
    return self.handle;
}
```

All code in the defining module may access its module-private declarations and fields. Code in other modules may access only declarations exposed with `pub`, subject to accessible containing types and the existing public-interface rules. Merely sharing a path prefix does not make two modules the same defining module.

Use `pub` consistently on supported public functions, methods, fields, types, interfaces, aliases, and constants. Method/type members are module-private by default rather than class-private. Public interface conformance retains its visibility requirements, now spelled with `pub`. Do not infer publicness from a matching method name or full module path.

`pub` controls Coval visibility. `export C` controls the foreign ABI and exported symbol contract. A `pub fn` alone is not a C export. Preserve the established C import/export, layout, pointer, and callback rules; module punctuation must not appear accidentally in C symbol names or alter an existing foreign ABI.

## 4. Implementation and migration

Inspect the actual lexer, parser, resolver, formatter, templates, diagnostics, semantic queries, language-server support, and package import maps. Update the authoritative specification and implemented surfaces together.

The path grammar is:

```ebnf
module_path = identifier { "::" identifier } ;
module_decl = "module" module_path ";" ;
import_decl = "import" module_path [ "as" identifier ] ";" ;
```

Build qualified-expression/type paths from this form while preserving ordinary postfix member access. Tokenize `::` separately from `:`. Keep existing precedence and method-resolution rules; test chained forms rather than doing a textual replacement in the parser.

Migrate project-owned source/examples/tests with syntax-aware or carefully scoped edits. Do not replace periods in decimal literals, filenames, filesystem paths, URLs, strings, field accesses, or method definitions. Do not rewrite third-party C/C++ source or system headers. Update fixture paths, spans, and content hashes when bytes actually change.

The formatter emits only canonical `::` module paths and `pub` visibility. Diagnostic text can recognize the old forms and explain the replacement. Any temporary compatibility acceptance must be explicitly documented; do not leave two undocumented source dialects enabled indefinitely. Preserve existing stable diagnostic codes where their meaning remains valid; register any newly needed codes in the current diagnostics catalog.

Module logical identity remains based on resolved path segments and package identity, not separator spelling. Preserve filesystem layout conventions and locked dependency identities. Invalidate actual affected source/interface artifacts without clearing unrelated caches or re-resolving the entire dependency graph solely for punctuation.

## 5. Acceptance and completion

Add focused tests for:

1. Multi-segment module declarations/imports, aliases, and qualified function/type lookup.
2. `graphics::Texture.create(...)`, `texture.width`, and `fn Texture.resize(...)` retaining their distinct roles.
3. Calls across modules to `pub` functions/methods and rejection of private functions/fields, including fully qualified access attempts.
4. Same-module access to private members, and public-type/public-interface visibility requirements.
5. Old `public`, dotted-module access, and invalid type-member `::` forms receiving helpful diagnostics.
6. Formatting idempotence, parse recovery, source spans, symbol/API queries, and unchanged literal/path text during migration.
7. Existing ownership/error/C ABI tests affected by source edits; no weakening of explicit `move` or release safety checks.

Compile and run the smallest available multi-module program through the real driver when supported. Report unsupported features or unavailable target hosts honestly. Complete a working migration rather than just updating documentation or help text, and state the exact commands/tests run, compatibility behavior retained, and remaining gaps.
