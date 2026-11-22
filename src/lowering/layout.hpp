#pragma once

// One Type -> IrType walker (D668), shared by lowering (ir_type / define_named) and the
// checker's folded layout queries (memory::size_of / align_of / offset_of), so a folded
// constant is the IR layout lowering emits by construction.
#include "crux.hpp"
#include "lowering/builder.hpp"

#include <functional>
#include <optional>
#include <string_view>

namespace crux::lowering {
// Answers a named type that is no builtin (a user struct / enum, `void`); nullopt stops the walk.
using NamedShape = std::function<std::optional<IrType>(const Type&)>;
// The IR shape of `t`; user names go to `named`. `sized_only`: an unsized array is nullopt.
std::optional<IrType> ir_shape(IrTypes& types, const Type& t, const NamedShape& named,
                               bool sized_only = false);
// The literal body of struct / enum `name` (enum = {i32 tag, one record per variant}), each
// field shaped by `field`; nullopt when `name` is neither or a field has no shape.
// H3.1b3: a `c union` body is `{iA, [S - A x i8]}` (A = its alignment up to 16, S = its size,
// plus an align marker above 16): every byte copied by value, LLVM size / align = the
// engine's. `union_members` (when given) receives the members' shapes for field access.
std::optional<IrType> named_body(IrTypes& types, const Program& program, std::string_view name,
                                 const NamedShape& field,
                                 std::vector<IrType>* union_members = nullptr);
// The byte offset of the field reached by `indices` (one struct field index per level) inside
// the laid-out struct `shape` (offset_of, D669).
uint64_t field_offset(IrTypes& types, IrType shape, const std::vector<size_t>& indices);
} // namespace crux::lowering
