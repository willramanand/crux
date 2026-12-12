// Interpose on the fixture's handle wait only. The reactor always passes alertable=0.
extern unsigned __stdcall WaitForMultipleObjects(unsigned, const void *const *, int, unsigned);
extern void inject_wake(void);

unsigned __stdcall WaitForMultipleObjectsEx(unsigned count, const void *const *handles, int all,
                                            unsigned millis, int alertable) {
    unsigned result = WaitForMultipleObjects(count, handles, all, millis);
    if (count == 2 && millis == 0 && !alertable && result == 258 /* WAIT_TIMEOUT */) {
        inject_wake();
    }
    return result;
}
