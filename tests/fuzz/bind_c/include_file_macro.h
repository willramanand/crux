// expect: did not finish within | the header has C errors
// `#include __FILE__` never finishes in clang 23 on Windows (plain clang -fsyntax-only hangs
// too): the --timeout watchdog (D794) names it and nothing is written. The runner passes
// --timeout 5. The Linux libclang stops at "#include nested too deeply" instead (a C error).
#include __FILE__
int ok(void);
