# Variadic calls in the x86-64 Linux backend

The fast backend used to send an entire code generation unit to LLVM when it encountered a
variadic call. A cold Linux build of the standard library exercises this path even for integer-only
calls such as `fcntl`. The phase 6A regression requires a build with no LLVM units.

## Design

The [System V AMD64 ABI, section 3.2.3](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex)
allows an upper bound from zero through eight in `al` at a variadic call. Use the exact number
of XMM argument registers assigned by the call plan. Count both fixed and trailing arguments
and exclude stack arguments. The C lowering code already supplies the complete signature of
each call, including its promoted scalar arguments. Keep that as the only source of types.

In `src/codegen/fast_x64.cpp`, record the count while assigning registers. Set it just before
the direct or indirect call, after the argument loaders have finished using `rax` as scratch.
The indirect target stays in `r11`. Retain the fallback for variadic definitions and for
Windows calls, where floating-point arguments would also need copies in integer registers.
Regular calls keep their existing instruction sequence.

## Verification

Extend `tests/interop_twins/test_c_variadics.py` to require fast code generation on Linux x86-64.
Check the incoming register count before a callee prologue can change it. Exercise direct calls,
a function pointer, zero and several floating-point arguments, a fixed floating-point parameter,
and a call with more than eight doubles. Compare the actual variadic argument values with the
existing C twin. Retain the six-target IR comparisons. Run the cold phase 6A test and Windows
interop tests as well.

## Results

On Linux x86-64, `--explain-cache` reported two variadic call fallbacks among 73 units in
the cold phase 6A build on `c8f442d79`. The new twin and register-count checks also found
fallbacks. With the change, all 73 units used the fast backend and LLVM stayed unloaded.
The entry probe observed counts of 0, 3, 2, 0, 2, 8 and 1. Both the debug and optimized
programs produced the same 199 bytes as the C twin.

On Windows and Linux x86-64, Release builds passed phase 6A, the variadic import checks,
`c-variadic-twins` and `c-variadic-ir`. The IR test matched all 12 calls on each of six targets.
