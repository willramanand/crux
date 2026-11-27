// H7.4 (simd.md, spec 15 SIMD rule 8, D-H7.6): run-time CPU feature detection behind
// `std::arch::has_feature`. Included by panic.c; each function and the word sit in their own
// section, so a program that never calls has_feature links none of it. No constructor: the
// first check calls crux_cpu_detect, which fills `crux_cpu_features` (bit 63 = filled); every
// later check is one atomic load of the word in the caller (lowering/expressions.cpp).
//
// Bit i = crux_cpu_feature_names[i], the order of src/target.cpp runtime_feature_bit.
// `CRUX_CPU_FEATURES=-avx2,-fma` (hosted, read once at the first detection) removes features
// for dispatch tests; it can never add one.

#define CRUX_CPU_FILLED (UINT64_C(1) << 63)

uint64_t crux_cpu_features;

#if defined(__x86_64__) || defined(_M_X64)
static const char* const crux_cpu_feature_names[] = {
    "sse3",     "ssse3",      "sse4.1",   "sse4.2",     "popcnt", "avx",    "avx2",    "fma",
    "f16c",     "bmi",        "bmi2",     "lzcnt",      "movbe",  "xsave",  "avx512f", "avx512bw",
    "avx512cd", "avx512dq",   "avx512vl", "avx512vnni", "aes",    "pclmul", "sha",     "gfni",
    "vaes",     "vpclmulqdq", "rdrnd",    "rdseed",     "adx",    "cx16",   "sahf"};
enum {
    CRUX_SSE3,
    CRUX_SSSE3,
    CRUX_SSE41,
    CRUX_SSE42,
    CRUX_POPCNT,
    CRUX_AVX,
    CRUX_AVX2,
    CRUX_FMA,
    CRUX_F16C,
    CRUX_BMI,
    CRUX_BMI2,
    CRUX_LZCNT,
    CRUX_MOVBE,
    CRUX_XSAVE,
    CRUX_AVX512F,
    CRUX_AVX512BW,
    CRUX_AVX512CD,
    CRUX_AVX512DQ,
    CRUX_AVX512VL,
    CRUX_AVX512VNNI,
    CRUX_AES,
    CRUX_PCLMUL,
    CRUX_SHA,
    CRUX_GFNI,
    CRUX_VAES,
    CRUX_VPCLMULQDQ,
    CRUX_RDRND,
    CRUX_RDSEED,
    CRUX_ADX,
    CRUX_CX16,
    CRUX_SAHF,
    CRUX_FEATURE_COUNT
};

static void crux_cpuid(uint32_t leaf, uint32_t sub, uint32_t out[4]) {
    __asm__ volatile("cpuid"
                     : "=a"(out[0]), "=b"(out[1]), "=c"(out[2]), "=d"(out[3])
                     : "a"(leaf), "c"(sub));
}

static uint64_t crux_cpu_probe(void) {
    uint64_t word = 0;
    uint32_t r[4];
    crux_cpuid(0, 0, r);
    const uint32_t max_leaf = r[0];
    crux_cpuid(1, 0, r);
    const uint32_t ecx1 = r[2];
#define CRUX_SET(cond, bit) word |= (cond) ? (UINT64_C(1) << (bit)) : 0
    CRUX_SET(ecx1 & (1u << 0), CRUX_SSE3);
    CRUX_SET(ecx1 & (1u << 1), CRUX_PCLMUL);
    CRUX_SET(ecx1 & (1u << 9), CRUX_SSSE3);
    CRUX_SET(ecx1 & (1u << 13), CRUX_CX16);
    CRUX_SET(ecx1 & (1u << 19), CRUX_SSE41);
    CRUX_SET(ecx1 & (1u << 20), CRUX_SSE42);
    CRUX_SET(ecx1 & (1u << 22), CRUX_MOVBE);
    CRUX_SET(ecx1 & (1u << 23), CRUX_POPCNT);
    CRUX_SET(ecx1 & (1u << 25), CRUX_AES);
    CRUX_SET(ecx1 & (1u << 26), CRUX_XSAVE);
    CRUX_SET(ecx1 & (1u << 30), CRUX_RDRND);
    // AVX state needs OS support: OSXSAVE + XCR0 bits 1 (SSE) and 2 (AVX); AVX-512 also needs
    // bits 5-7 (opmask, ZMM0-15 upper, ZMM16-31).
    uint64_t xcr0 = 0;
    if (ecx1 & (1u << 27)) {
        uint32_t lo, hi;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        xcr0 = ((uint64_t)hi << 32) | lo;
    }
    const int avx_os = (xcr0 & 0x6) == 0x6;
    const int avx512_os = avx_os && (xcr0 & 0xe0) == 0xe0;
    CRUX_SET(avx_os && (ecx1 & (1u << 28)), CRUX_AVX);
    CRUX_SET(avx_os && (ecx1 & (1u << 12)), CRUX_FMA);
    CRUX_SET(avx_os && (ecx1 & (1u << 29)), CRUX_F16C);
    if (max_leaf >= 7) {
        crux_cpuid(7, 0, r);
        const uint32_t ebx7 = r[1], ecx7 = r[2];
        CRUX_SET(ebx7 & (1u << 3), CRUX_BMI);
        CRUX_SET(avx_os && (ebx7 & (1u << 5)), CRUX_AVX2);
        CRUX_SET(ebx7 & (1u << 8), CRUX_BMI2);
        CRUX_SET(avx512_os && (ebx7 & (1u << 16)), CRUX_AVX512F);
        CRUX_SET(avx512_os && (ebx7 & (1u << 17)), CRUX_AVX512DQ);
        CRUX_SET(ebx7 & (1u << 18), CRUX_RDSEED);
        CRUX_SET(ebx7 & (1u << 19), CRUX_ADX);
        CRUX_SET(avx512_os && (ebx7 & (1u << 28)), CRUX_AVX512CD);
        CRUX_SET(ebx7 & (1u << 29), CRUX_SHA);
        CRUX_SET(avx512_os && (ebx7 & (1u << 30)), CRUX_AVX512BW);
        CRUX_SET(avx512_os && (ebx7 & (1u << 31)), CRUX_AVX512VL);
        CRUX_SET(ecx7 & (1u << 8), CRUX_GFNI);
        CRUX_SET(avx_os && (ecx7 & (1u << 9)), CRUX_VAES);
        CRUX_SET(avx_os && (ecx7 & (1u << 10)), CRUX_VPCLMULQDQ);
        CRUX_SET(avx512_os && (ecx7 & (1u << 11)), CRUX_AVX512VNNI);
    }
    crux_cpuid(0x80000000u, 0, r);
    if (r[0] >= 0x80000001u) {
        crux_cpuid(0x80000001u, 0, r);
        CRUX_SET(r[2] & (1u << 0), CRUX_SAHF);
        CRUX_SET(r[2] & (1u << 5), CRUX_LZCNT);
    }
#undef CRUX_SET
    return word;
}

// D-H7.6: `-name` entries of CRUX_CPU_FEATURES clear their bit; anything else is ignored.
static uint64_t crux_cpu_override(uint64_t word) {
    char text[1024];
    const char* env = NULL;
#ifdef _WIN32
    const DWORD n = GetEnvironmentVariableA("CRUX_CPU_FEATURES", text, sizeof text);
    if (n > 0 && n < sizeof text) {
        env = text;
    }
#else
    env = getenv("CRUX_CPU_FEATURES");
    (void)text;
#endif
    while (env && *env) {
        const char* end = env;
        while (*end && *end != ',') {
            ++end;
        }
        if (*env == '-') {
            const size_t len = (size_t)(end - env - 1);
            for (int i = 0; i < CRUX_FEATURE_COUNT; ++i) {
                if (strlen(crux_cpu_feature_names[i]) == len &&
                    memcmp(crux_cpu_feature_names[i], env + 1, len) == 0) {
                    word &= ~(UINT64_C(1) << i);
                }
            }
        }
        env = *end ? end + 1 : end;
    }
    return word;
}
#endif

// Fills the word once per race (every racer stores the same value) and returns it.
uint64_t crux_cpu_detect(void) {
    uint64_t word = __atomic_load_n(&crux_cpu_features, __ATOMIC_ACQUIRE);
    if (word != 0) {
        return word;
    }
#if defined(__x86_64__) || defined(_M_X64)
    word = crux_cpu_override(crux_cpu_probe());
#endif
    word |= CRUX_CPU_FILLED;
    __atomic_store_n(&crux_cpu_features, word, __ATOMIC_RELEASE);
    return word;
}
