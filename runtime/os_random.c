// VG5 (pay for what you use): the OS CSPRNG behind std::random::os::fill and the default
// std::collection::Map key. Its own member of builtins.a, so the linker pulls it (and, on
// Windows, the bcrypt import library its directive names) only when a program references
// crux_rt_os_random: a program with no hash map default key and no std::random::os links
// neither. Declarations are spelled out: the member builds without C library headers.
//
// Returns 0 once `len` bytes at `out` hold OS random bytes, -1 when the OS source failed or
// the target has none (the Crux caller panics; never hands back unfilled bytes as random).

#include <stddef.h>

#if defined(_WIN32)
#pragma comment(lib, "bcrypt")
__declspec(dllimport) long __stdcall BCryptGenRandom(void* algorithm, unsigned char* buffer,
                                                     unsigned long count, unsigned long flags);
#define CRUX_BCRYPT_USE_SYSTEM_PREFERRED_RNG 0x00000002UL
#elif defined(__linux__)
long getrandom(void* buffer, size_t length, unsigned int flags);
int* __errno_location(void);
#define CRUX_EINTR 4
#elif defined(__APPLE__)
void arc4random_buf(void* buffer, size_t length);
#endif

int crux_rt_os_random(unsigned char* out, size_t len) {
#if defined(_WIN32)
    size_t offset = 0;
    while (offset < len) {
        size_t chunk = len - offset;
        if (chunk > 0x7FFFFFFFU) {
            chunk = 0x7FFFFFFFU;
        }
        if (BCryptGenRandom(NULL, out + offset, (unsigned long)chunk,
                            CRUX_BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
            return -1;
        }
        offset += chunk;
    }
    return 0;
#elif defined(__linux__)
    size_t offset = 0;
    while (offset < len) {
        const long got = getrandom(out + offset, len - offset, 0);
        if (got > 0) {
            offset += (size_t)got;
            continue;
        }
        if (got < 0 && *__errno_location() == CRUX_EINTR) {
            continue;
        }
        return -1;
    }
    return 0;
#elif defined(__APPLE__)
    if (len > 0) {
        arc4random_buf(out, len);
    }
    return 0;
#else
    (void)out;
    return len == 0 ? 0 : -1;
#endif
}
