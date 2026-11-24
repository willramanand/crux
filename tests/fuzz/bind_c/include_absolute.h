// expect: outside the declared include roots
// An absolute include of a file outside every root (the runner substitutes its path).
#include "@SECRET@"
int ok(void);
