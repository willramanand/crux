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
    "sse3",           "ssse3",      "sse4.1",     "sse4.2",     "popcnt",      "avx",
    "avx2",           "fma",        "f16c",       "bmi",        "bmi2",        "lzcnt",
    "movbe",          "xsave",      "avx512f",    "avx512bw",   "avx512cd",    "avx512dq",
    "avx512vl",       "avx512vnni", "aes",        "pclmul",     "sha",         "gfni",
    "vaes",           "vpclmulqdq", "rdrnd",      "rdseed",     "adx",         "cx16",
    "sahf",           "crc32",      "avx512ifma", "avx512vbmi", "avx512vbmi2", "avx512bitalg",
    "avx512fp16",     "avx512bmm",  "avx10.1",    "avx10.2",    "avxvnni",     "avxifma",
    "avxneconvert",   "sha512",     "sm3",        "sm4",        "movrs",       "avx512bf16",
    "avx512vpopcntdq"};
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
    CRUX_CRC32,
    CRUX_AVX512IFMA,
    CRUX_AVX512VBMI,
    CRUX_AVX512VBMI2,
    CRUX_AVX512BITALG,
    CRUX_AVX512FP16,
    CRUX_AVX512BMM,
    CRUX_AVX101,
    CRUX_AVX102,
    CRUX_AVXVNNI,
    CRUX_AVXIFMA,
    CRUX_AVXNECONVERT,
    CRUX_SHA512,
    CRUX_SM3,
    CRUX_SM4,
    CRUX_MOVRS,
    CRUX_AVX512BF16,
    CRUX_AVX512VPOPCNTDQ,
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
    CRUX_SET(ecx1 & (1u << 20), CRUX_CRC32); // LLVM Host.cpp: crc32 = sse4.2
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
#if defined(__APPLE__)
    // Darwin turns AVX-512 state on lazily at the first use, so XCR0 bits 5-7 read clear
    // until then (LLVM Host.cpp getAvailableFeatures trusts the OS here too).
    const int avx512_os = avx_os;
#else
    const int avx512_os = avx_os && (xcr0 & 0xe0) == 0xe0;
#endif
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
        CRUX_SET(avx512_os && (ecx7 & (1u << 14)), CRUX_AVX512VPOPCNTDQ);
        // Bits per clang cpuid.h / LLVM Host.cpp getAvailableFeatures.
        const uint32_t edx7 = r[3];
        const uint32_t max_sub7 = r[0];
        CRUX_SET(avx512_os && (ebx7 & (1u << 21)), CRUX_AVX512IFMA);
        CRUX_SET(avx512_os && (ecx7 & (1u << 1)), CRUX_AVX512VBMI);
        CRUX_SET(avx512_os && (ecx7 & (1u << 6)), CRUX_AVX512VBMI2);
        CRUX_SET(avx512_os && (ecx7 & (1u << 12)), CRUX_AVX512BITALG);
        CRUX_SET(avx512_os && (edx7 & (1u << 23)), CRUX_AVX512FP16);
        if (max_sub7 >= 1) {
            crux_cpuid(7, 1, r);
            const uint32_t eax71 = r[0], edx71 = r[3];
            CRUX_SET(avx_os && (eax71 & (1u << 0)), CRUX_SHA512);
            CRUX_SET(avx_os && (eax71 & (1u << 1)), CRUX_SM3);
            CRUX_SET(avx_os && (eax71 & (1u << 2)), CRUX_SM4);
            CRUX_SET(avx_os && (eax71 & (1u << 4)), CRUX_AVXVNNI);
            CRUX_SET(avx512_os && (eax71 & (1u << 5)), CRUX_AVX512BF16);
            CRUX_SET(avx_os && (eax71 & (1u << 23)), CRUX_AVXIFMA);
            CRUX_SET(eax71 & (1u << 31), CRUX_MOVRS);
            CRUX_SET(avx_os && (edx71 & (1u << 5)), CRUX_AVXNECONVERT);
            // AVX10: 7.1 EDX bit 19, version = leaf 0x24 EBX[7:0].
            if (avx512_os && (edx71 & (1u << 19)) && max_leaf >= 0x24) {
                crux_cpuid(0x24, 0, r);
                const uint32_t version = r[1] & 0xff;
                CRUX_SET(version >= 1, CRUX_AVX101);
                CRUX_SET(version >= 2, CRUX_AVX102);
            }
        }
    }
    crux_cpuid(0x80000000u, 0, r);
    const uint32_t max_ext = r[0];
    if (max_ext >= 0x80000001u) {
        crux_cpuid(0x80000001u, 0, r);
        CRUX_SET(r[2] & (1u << 0), CRUX_SAHF);
        CRUX_SET(r[2] & (1u << 5), CRUX_LZCNT);
    }
    if (max_ext >= 0x80000021u) {
        crux_cpuid(0x80000021u, 0, r);
        CRUX_SET(avx512_os && (r[0] & (1u << 23)), CRUX_AVX512BMM);
    }
#undef CRUX_SET
    return word;
}

// A feature whose prerequisite is gone is gone too (src/target.cpp feature_rows implies), so
// `-avx` also clears avx2 / fma / .. and a guard never proves an impossible CPU.
static const uint8_t crux_cpu_requires[][2] = {{CRUX_SSSE3, CRUX_SSE3},
                                               {CRUX_SSE41, CRUX_SSSE3},
                                               {CRUX_SSE42, CRUX_SSE41},
                                               {CRUX_AVX, CRUX_SSE42},
                                               {CRUX_AVX, CRUX_XSAVE},
                                               {CRUX_SSE42, CRUX_POPCNT},
                                               {CRUX_AVX2, CRUX_AVX},
                                               {CRUX_FMA, CRUX_AVX},
                                               {CRUX_F16C, CRUX_AVX},
                                               {CRUX_AVX512F, CRUX_AVX2},
                                               {CRUX_AVX512F, CRUX_FMA},
                                               {CRUX_AVX512F, CRUX_F16C},
                                               {CRUX_AVX512BW, CRUX_AVX512F},
                                               {CRUX_AVX512CD, CRUX_AVX512F},
                                               {CRUX_AVX512DQ, CRUX_AVX512F},
                                               {CRUX_AVX512VL, CRUX_AVX512F},
                                               {CRUX_AVX512VNNI, CRUX_AVX512F},
                                               {CRUX_VAES, CRUX_AVX2},
                                               {CRUX_VAES, CRUX_AES},
                                               {CRUX_VPCLMULQDQ, CRUX_AVX},
                                               {CRUX_VPCLMULQDQ, CRUX_PCLMUL},
                                               {CRUX_SSE42, CRUX_CRC32},
                                               {CRUX_AVX512IFMA, CRUX_AVX512F},
                                               {CRUX_AVX512VBMI, CRUX_AVX512BW},
                                               {CRUX_AVX512VBMI2, CRUX_AVX512BW},
                                               {CRUX_AVX512BITALG, CRUX_AVX512BW},
                                               {CRUX_AVX512FP16, CRUX_AVX512BW},
                                               {CRUX_AVX512BMM, CRUX_AVX512BW},
                                               {CRUX_AVX101, CRUX_AVX512CD},
                                               {CRUX_AVX101, CRUX_AVX512VBMI},
                                               {CRUX_AVX101, CRUX_AVX512IFMA},
                                               {CRUX_AVX101, CRUX_AVX512VNNI},
                                               {CRUX_AVX101, CRUX_AVX512VBMI2},
                                               {CRUX_AVX101, CRUX_AVX512BITALG},
                                               {CRUX_AVX101, CRUX_AVX512FP16},
                                               {CRUX_AVX101, CRUX_AVX512VL},
                                               {CRUX_AVX101, CRUX_AVX512DQ},
                                               {CRUX_AVX101, CRUX_AVX512BF16},
                                               {CRUX_AVX101, CRUX_AVX512VPOPCNTDQ},
                                               {CRUX_AVX512BF16, CRUX_AVX512BW},
                                               {CRUX_AVX512VPOPCNTDQ, CRUX_AVX512F},
                                               {CRUX_AVX102, CRUX_AVX101},
                                               {CRUX_AVXVNNI, CRUX_AVX2},
                                               {CRUX_AVXIFMA, CRUX_AVX2},
                                               {CRUX_AVXNECONVERT, CRUX_AVX2},
                                               {CRUX_SHA512, CRUX_AVX2},
                                               {CRUX_SM3, CRUX_AVX},
                                               {CRUX_SM4, CRUX_AVX2}};
#define CRUX_CPU_DETECTS 1

#elif defined(__aarch64__) || defined(_M_ARM64)
// H7.4 slice 2: Linux getauxval(AT_HWCAP), Apple sysctlbyname, Windows
// IsProcessorFeaturePresent. Freestanding: no target yet (hardening-debt H7.4 slice 2).
#if defined(__linux__)
#include <sys/auxv.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif
static const char* const crux_cpu_feature_names[] = {
    "fp-armv8", "neon", "crc", "aes", "sha2", "lse", "rdm", "dotprod", "fullfp16", "rcpc"};
enum {
    CRUX_FP,
    CRUX_NEON,
    CRUX_CRC,
    CRUX_AES,
    CRUX_SHA2,
    CRUX_LSE,
    CRUX_RDM,
    CRUX_DOTPROD,
    CRUX_FULLFP16,
    CRUX_RCPC,
    CRUX_FEATURE_COUNT
};

#if defined(__APPLE__)
static int crux_sysctl_flag(const char* name) {
    int value = 0;
    size_t size = sizeof value;
    return sysctlbyname(name, &value, &size, NULL, 0) == 0 && value != 0;
}
#endif

static uint64_t crux_cpu_probe(void) {
    uint64_t word = 0;
#define CRUX_SET(cond, bit) word |= (cond) ? (UINT64_C(1) << (bit)) : 0
#if defined(__linux__)
    // arch/arm64/include/uapi/asm/hwcap.h
    const unsigned long hw = getauxval(AT_HWCAP);
    CRUX_SET(hw & (1ul << 0), CRUX_FP);
    CRUX_SET(hw & (1ul << 1), CRUX_NEON);
    CRUX_SET((hw & (1ul << 3)) && (hw & (1ul << 4)), CRUX_AES);  // AES + PMULL
    CRUX_SET((hw & (1ul << 5)) && (hw & (1ul << 6)), CRUX_SHA2); // SHA1 + SHA2
    CRUX_SET(hw & (1ul << 7), CRUX_CRC);
    CRUX_SET(hw & (1ul << 8), CRUX_LSE);
    CRUX_SET((hw & (1ul << 9)) && (hw & (1ul << 10)), CRUX_FULLFP16); // FPHP + ASIMDHP
    CRUX_SET(hw & (1ul << 12), CRUX_RDM);
    CRUX_SET(hw & (1ul << 15), CRUX_RCPC);
    CRUX_SET(hw & (1ul << 20), CRUX_DOTPROD);
#elif defined(__APPLE__)
    CRUX_SET(1, CRUX_FP); // every Apple arm64 CPU has FP + AdvSIMD
    CRUX_SET(1, CRUX_NEON);
    CRUX_SET(crux_sysctl_flag("hw.optional.arm.FEAT_AES") &&
                 crux_sysctl_flag("hw.optional.arm.FEAT_PMULL"),
             CRUX_AES);
    CRUX_SET(crux_sysctl_flag("hw.optional.arm.FEAT_SHA1") &&
                 crux_sysctl_flag("hw.optional.arm.FEAT_SHA256"),
             CRUX_SHA2);
    CRUX_SET(crux_sysctl_flag("hw.optional.armv8_crc32"), CRUX_CRC);
    CRUX_SET(crux_sysctl_flag("hw.optional.arm.FEAT_LSE"), CRUX_LSE);
    CRUX_SET(crux_sysctl_flag("hw.optional.arm.FEAT_RDM"), CRUX_RDM);
    CRUX_SET(crux_sysctl_flag("hw.optional.arm.FEAT_DotProd"), CRUX_DOTPROD);
    CRUX_SET(crux_sysctl_flag("hw.optional.arm.FEAT_FP16"), CRUX_FULLFP16);
    CRUX_SET(crux_sysctl_flag("hw.optional.arm.FEAT_LRCPC"), CRUX_RCPC);
#elif defined(_WIN32)
    // winnt.h PF_ARM_* numbers; Windows on Arm requires FP + AdvSIMD. No PF_ value names
    // RDM / FP16 yet: they stay undetected (false), never guessed.
    CRUX_SET(1, CRUX_FP);
    CRUX_SET(1, CRUX_NEON);
    CRUX_SET(IsProcessorFeaturePresent(30), CRUX_AES);     // PF_ARM_V8_CRYPTO_INSTRUCTIONS
    CRUX_SET(IsProcessorFeaturePresent(30), CRUX_SHA2);    // (AES, PMULL, SHA1, SHA2)
    CRUX_SET(IsProcessorFeaturePresent(31), CRUX_CRC);     // PF_ARM_V8_CRC32_INSTRUCTIONS
    CRUX_SET(IsProcessorFeaturePresent(34), CRUX_LSE);     // PF_ARM_V81_ATOMIC_INSTRUCTIONS
    CRUX_SET(IsProcessorFeaturePresent(43), CRUX_DOTPROD); // PF_ARM_V82_DP_INSTRUCTIONS
    CRUX_SET(IsProcessorFeaturePresent(45), CRUX_RCPC);    // PF_ARM_V83_LRCPC_INSTRUCTIONS
#endif
#undef CRUX_SET
    return word;
}

static const uint8_t crux_cpu_requires[][2] = {{CRUX_NEON, CRUX_FP},      {CRUX_AES, CRUX_NEON},
                                               {CRUX_SHA2, CRUX_NEON},    {CRUX_RDM, CRUX_NEON},
                                               {CRUX_DOTPROD, CRUX_NEON}, {CRUX_FULLFP16, CRUX_FP}};
#define CRUX_CPU_DETECTS 1
#endif

#ifdef CRUX_CPU_DETECTS
// D-H7.6: `-name` entries of CRUX_CPU_FEATURES clear their bit; anything else is ignored.
// Then every feature missing a prerequisite is cleared (to a fixed point).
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
    for (int changed = 1; changed;) {
        changed = 0;
        for (size_t i = 0; i < sizeof crux_cpu_requires / sizeof crux_cpu_requires[0]; ++i) {
            const uint64_t bit = UINT64_C(1) << crux_cpu_requires[i][0];
            if ((word & bit) && !(word & (UINT64_C(1) << crux_cpu_requires[i][1]))) {
                word &= ~bit;
                changed = 1;
            }
        }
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
#ifdef CRUX_CPU_DETECTS
    word = crux_cpu_override(crux_cpu_probe());
#endif
    word |= CRUX_CPU_FILLED;
    __atomic_store_n(&crux_cpu_features, word, __ATOMIC_RELEASE);
    return word;
}
