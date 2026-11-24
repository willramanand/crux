// expect: C errors
// A header that refuses to compile: nothing may be written.
#error hostile header
int ok(void);
