// expect: C errors
// Unbounded self-inclusion by name: clang's include depth limit stops it.
#include "include_self.h"
int ok(void);
