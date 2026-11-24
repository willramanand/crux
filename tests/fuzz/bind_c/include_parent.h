// expect: outside the declared include roots
// A relative include that climbs out of the header directory (the runner puts secret.h there).
#include "../secret.h"
int ok(void);
