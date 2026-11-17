# Coval roadmap

Dependency order, not a promise of simultaneous work. Authority: `docs/Coval_Language_Spec_v0.md` + addenda +
`docs/design_extensions_manifest.json`. Status detail: `docs/IMPLEMENTATION.md`. Current step: `STATE.md`.
Checkbox = verified (build + tests + rejection tests; user-visible = live run). Sign-off lists name manual parts.

## R0 Baseline (done before 2026-11-16)

- [x] Frontend, modules/imports/`pub`, structs, owners, loans, returned borrows (`from`), cleanup/defer, enums,
      optionals, results/`try` (subset; see IMPLEMENTATION.md "Not implemented")
- [x] `coval` project CLI (local packages, locks), `coval fmt`, `@target` selection, compiler UTF-8 codec (0.3.7)

## R1 Fixed arrays + borrowed slices (compiler) — design: `docs/architecture/arrays-slices.md`

- [ ] `T[N]` types, `[a, b, c]` literals with expected type, bounds-checked `a[i]` read/write, `.len()`
- [ ] `Slice<T>` shared view (internal `&T[]`): from `&array` at expected `Slice<T>`, index, `.len()`, loans
- [ ] Rejections: OOB constant index, count mismatch, slice escape of local, mutation during live slice
- [ ] Windows + Linux, O0 + O2 execution; formatter + grammars accept syntax

## R2 Bounded text slice (allocation-free)

- [ ] String literal -> static `StringView` (no allocation), `.bytes(): Slice<u8>`, `.byte_len()`
- [ ] `stdlib/` package (`std`), `std::string::utf8` in Coval: validate, decode-next, encode, scalar count
- [ ] Shared oracle vectors -> generated Coval fixtures, O0/O2, Windows + Linux
- [ ] Owned `String` NOT in R2 (needs allocator policy + checked bytes->text retype design, R5)

## R3 Editor tooling E0/E1 (LSP + Zed + VS Code) — main focus after R2

- [ ] E1a grammars: Tree-sitter + Zed extension, TextMate + VS Code extension
- [ ] Source-provider/overlay boundary in frontend (unsaved buffers, no disk reads for open docs)
- [ ] `coval lsp`: bounded framing/JSON, lifecycle, versions, cancellation, UTF-16/UTF-8 position mapping
- [ ] Diagnostics, document symbols, hover, go-to-definition, formatting (shared formatter)
- [ ] Multi-diagnostic recovery (frontend currently stops at first semantic error)
- [ ] Sign-off: user edits a representative `stdlib/` module comfortably in Zed and VS Code
- [ ] E2 completion/signature help; E3 references/rename/semantic tokens (later, incremental)

## R4 Compiler foundations for library growth

- [ ] General generics (monomorphized structs/functions), needed by `Array<T>`, `Map`, `Slice<T>` APIs
- [ ] Remaining M2: optional matching, partial moves, result obligations through owners/refs
- [ ] `unsafe` boundary + raw pointers `T*` (spec section on unsafe), needed for audited primitives
- [ ] Mutable slices (spelling open: see design doc)

## R5 Allocation + collections + owned text

- [ ] Allocator interface, `Array<T>` growable, owned `String` (`String.from`), checked `from_utf8`
- [ ] Map/Set, formatting into writers, binary primitives

## R6 OS layer (C interop M3a-c first)

- [ ] C ABI imports/exports (M3), `std::io` errors, `std::fs::file_size_utf8` + conformance + fault injection
- [ ] Path/PathView, files, buffered I/O, env, args, time

## R7 Applications

- [ ] JSON, hashing, compression; Vortex asset packer with independent archive verification
- [ ] More collections, native integration, small Rhift exercise

## R8 Concurrency

- [ ] Threads, synchronization, structured tasks, networking

## Open design questions (do not invent; ask user / amend spec)

- Mutable slice spelling (`SliceMut<T>`? `&mut T[]`?) and subslice operation surface
- Checked bytes->text retype primitive (`StringView` from validated `Slice<u8>`) needs unsafe/contract design
- Default-prelude availability of `String`/`StringView` vs explicit import
- `type Name = Type;` alias (stash prototype) has no spec authority
