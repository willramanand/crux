// expect: did not finish within
// `#include __FILE__` never finishes in clang 23 (plain clang -fsyntax-only hangs too): the
// --timeout watchdog (D794) names it and nothing is written. The runner passes --timeout 5.
#include __FILE__
int ok(void);
