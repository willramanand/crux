// expect: outside the declared include roots
// The runner makes `link` a directory link (junction / symlink) to the parent of the header
// directory: a lexically inside include whose real file is outside every root.
#include "link/secret.h"
int ok(void);
