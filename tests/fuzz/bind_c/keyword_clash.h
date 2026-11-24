// expect: E0611
// A Crux keyword escapes to `fn_`, which the header already declares: two C entities, one name.
int fn(void);
int fn_(void);
