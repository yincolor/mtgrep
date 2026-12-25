#include "simd.h"
#include "mt_thread.h"
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include "platform/mt_atomic.h"

/* Adapted from fnd src/fastscan.c (AGPL-3.0). Runtime AVX2 dispatch with a
   scalar fallback; MTGREP_SIMD=0 forces scalar for differential testing. */
#if defined(__x86_64__) && defined(MTGREP_ENABLE_SIMD) && \
    (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define MT_X86_AVX2 1
#else
#define MT_X86_AVX2 0
#endif

#define SIMD_AUTO (-1)
#define SIMD_SCALAR 0
#define SIMD_AVX2 1

static atomic_int g_simd_mode = ATOMIC_VAR_INIT(SIMD_AUTO);
static mt_once_t g_simd_once = MT_ONCE_INIT;

static inline unsigned char fold(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

static void simd_init(void) {
    int mode = SIMD_SCALAR;
    const char *env = getenv("MTGREP_SIMD");
    bool off = env && (strcmp(env, "0") == 0 || strcmp(env, "scalar") == 0);
#if MT_X86_AVX2
    if (!off) {
        __builtin_cpu_init();
        if (__builtin_cpu_supports("avx2"))
            mode = SIMD_AVX2;
    }
#else
    (void)off;
#endif
    atomic_store_explicit(&g_simd_mode, mode, memory_order_release);
}

#if defined(__GNUC__) || defined(__clang__)
#define MT_LIKELY(x) __builtin_expect(!!(x), 1)
#else
#define MT_LIKELY(x) (x)
#endif

static inline int simd_mode(void) {
    int m = (int)atomic_load_explicit(&g_simd_mode, memory_order_acquire);
    if (MT_LIKELY(m != SIMD_AUTO))
        return m;
    mt_once_call(&g_simd_once, simd_init);
    return (int)atomic_load_explicit(&g_simd_mode, memory_order_acquire);
}

const char *simd_simd_name(void) {
    return simd_mode() == SIMD_AVX2 ? "avx2" : "scalar";
}

static inline const char *find_ci_scalar(const char *hay, size_t hlen,
                                         const char *needle, size_t nlen) {
    if (nlen == 0)
        return hay;
    if (nlen > hlen)
        return NULL;
    unsigned char first = fold((unsigned char)needle[0]);
    size_t last = hlen - nlen;
    for (size_t i = 0; i <= last; i++) {
        if (fold((unsigned char)hay[i]) != first)
            continue;
        size_t j = 1;
        while (j < nlen &&
               fold((unsigned char)hay[i + j]) ==
                   fold((unsigned char)needle[j]))
            j++;
        if (j == nlen)
            return hay + i;
    }
    return NULL;
}

static inline bool eq_ci_scalar(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (fold((unsigned char)a[i]) != fold((unsigned char)b[i]))
            return false;
    }
    return true;
}

#if MT_X86_AVX2
__attribute__((target("avx2")))
static inline __m256i avx2_fold(__m256i v) {
    const __m256i lo = _mm256_set1_epi8('A' - 1);
    const __m256i hi = _mm256_set1_epi8('Z' + 1);
    __m256i is_upper = _mm256_and_si256(_mm256_cmpgt_epi8(v, lo),
                                         _mm256_cmpgt_epi8(hi, v));
    return _mm256_or_si256(v, _mm256_and_si256(is_upper,
                                               _mm256_set1_epi8(0x20)));
}

__attribute__((target("avx2")))
static bool eq_ci_avx2(const char *a, const char *b, size_t n) {
    size_t i = 0;
    while (i + 32 <= n) {
        __m256i va = avx2_fold(_mm256_loadu_si256(
            (const __m256i *)(const void *)(a + i)));
        __m256i vb = avx2_fold(_mm256_loadu_si256(
            (const __m256i *)(const void *)(b + i)));
        __m256i diff = _mm256_xor_si256(va, vb);
        if (!_mm256_testz_si256(diff, diff))
            return false;
        i += 32;
    }
    for (; i < n; i++)
        if (fold((unsigned char)a[i]) != fold((unsigned char)b[i]))
            return false;
    return true;
}

__attribute__((target("avx2")))
static const char *find_lit_avx2(const char *hay, size_t hlen,
                                 const char *needle, size_t nlen) {
    if (nlen == 0)
        return hay;
    if (nlen > hlen)
        return NULL;
    size_t last = hlen - nlen;
    __m256i v0 = _mm256_set1_epi8(needle[0]);
    size_t i = 0;
    while (i + 64 <= hlen) {
        __m256i a = _mm256_loadu_si256(
            (const __m256i *)(const void *)(hay + i));
        __m256i b = _mm256_loadu_si256(
            (const __m256i *)(const void *)(hay + i + 32));
        uint32_t ma = (uint32_t)_mm256_movemask_epi8(
            _mm256_cmpeq_epi8(a, v0));
        uint32_t mb = (uint32_t)_mm256_movemask_epi8(
            _mm256_cmpeq_epi8(b, v0));
        while (ma) {
            unsigned bit = (unsigned)__builtin_ctz(ma);
            size_t pos = i + bit;
            if (pos > last)
                return NULL;
            if (memcmp(hay + pos + 1, needle + 1, nlen - 1) == 0)
                return hay + pos;
            ma &= ma - 1;
        }
        while (mb) {
            unsigned bit = (unsigned)__builtin_ctz(mb);
            size_t pos = i + 32 + bit;
            if (pos > last)
                return NULL;
            if (memcmp(hay + pos + 1, needle + 1, nlen - 1) == 0)
                return hay + pos;
            mb &= mb - 1;
        }
        i += 64;
    }
    while (i + 32 <= hlen) {
        __m256i a = _mm256_loadu_si256(
            (const __m256i *)(const void *)(hay + i));
        uint32_t ma = (uint32_t)_mm256_movemask_epi8(
            _mm256_cmpeq_epi8(a, v0));
        while (ma) {
            unsigned bit = (unsigned)__builtin_ctz(ma);
            size_t pos = i + bit;
            if (pos > last)
                return NULL;
            if (memcmp(hay + pos + 1, needle + 1, nlen - 1) == 0)
                return hay + pos;
            ma &= ma - 1;
        }
        i += 32;
    }
    for (; i <= last; i++)
        if ((unsigned char)hay[i] == (unsigned char)needle[0] &&
            (memcmp(hay + i + 1, needle + 1, nlen - 1) == 0))
            return hay + i;
    return NULL;
}

__attribute__((target("avx2")))
static size_t count_byte_avx2(const char *p, size_t n, unsigned char byte) {
    __m256i v = _mm256_set1_epi8((char)byte);
    size_t i = 0, cnt = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i x = _mm256_loadu_si256(
            (const __m256i *)(const void *)(p + i));
        uint32_t mask = (uint32_t)_mm256_movemask_epi8(
            _mm256_cmpeq_epi8(x, v));
        cnt += (size_t)__builtin_popcount(mask);
    }
    for (; i < n; i++)
        cnt += ((unsigned char)p[i] == byte);
    return cnt;
}

__attribute__((target("avx2")))
static const char *find_ci_avx2(const char *hay, size_t hlen,
                                const char *needle, size_t nlen) {
    if (nlen == 0)
        return hay;
    if (nlen > hlen)
        return NULL;
    unsigned char first = fold((unsigned char)needle[0]);
    __m256i vfirst = _mm256_set1_epi8((char)first);
    size_t last = hlen - nlen;
    size_t i = 0;
    while (i + 32 <= hlen) {
        __m256i hv = avx2_fold(_mm256_loadu_si256(
            (const __m256i *)(const void *)(hay + i)));
        __m256i eq = _mm256_cmpeq_epi8(hv, vfirst);
        uint32_t mask = (uint32_t)_mm256_movemask_epi8(eq);
        while (mask) {
            unsigned bit = (unsigned)__builtin_ctz(mask);
            size_t pos = i + bit;
            if (pos > last)
                return NULL;
            if (nlen == 1)
                return hay + pos;
            if (eq_ci_scalar(hay + pos, needle, nlen))
                return hay + pos;
            mask &= mask - 1;
        }
        i += 32;
    }
    for (; i <= last; i++) {
        if (fold((unsigned char)hay[i]) != first)
            continue;
        if (nlen == 1 || eq_ci_scalar(hay + i, needle, nlen))
            return hay + i;
    }
    return NULL;
}
#endif

bool simd_contains(const char *hay, size_t hlen,
                   const char *needle, size_t nlen) {
    return simd_find(hay, hlen, needle, nlen, false) != NULL;
}

bool simd_contains_ci(const char *hay, size_t hlen,
                      const char *needle, size_t nlen) {
    return simd_find(hay, hlen, needle, nlen, true) != NULL;
}

const char *simd_find(const char *hay, size_t hlen,
                      const char *needle, size_t nlen, bool ci) {
    if (nlen == 0)
        return hay;
    if (nlen > hlen)
        return NULL;
    if (!ci) {
        if (nlen == 1)
            return memchr(hay, needle[0], hlen);
#if MT_X86_AVX2
        if (simd_mode() == SIMD_AVX2 && hlen >= 64)
            return find_lit_avx2(hay, hlen, needle, nlen);
#endif
        size_t last = hlen - nlen;
        const char *p = hay;
        const char *end = hay + last;
        while (p <= end) {
            const char *f = memchr(p, needle[0], (size_t)(end - p) + 1);
            if (!f)
                return NULL;
            if (memcmp(f + 1, needle + 1, nlen - 1) == 0)
                return f;
            p = f + 1;
        }
        return NULL;
    }
#if MT_X86_AVX2
    if (simd_mode() == SIMD_AVX2 && hlen >= 32)
        return find_ci_avx2(hay, hlen, needle, nlen);
#endif
    return find_ci_scalar(hay, hlen, needle, nlen);
}

size_t simd_count_byte(const char *p, size_t n, unsigned char byte) {
#if MT_X86_AVX2
    if (simd_mode() == SIMD_AVX2 && n >= 32)
        return count_byte_avx2(p, n, byte);
#endif
    size_t cnt = 0;
    for (size_t i = 0; i < n; i++)
        cnt += ((unsigned char)p[i] == byte);
    return cnt;
}

bool simd_eq_ci(const char *a, const char *b, size_t n) {
    if (n <= 16)
        return eq_ci_scalar(a, b, n);
#if MT_X86_AVX2
    if (simd_mode() == SIMD_AVX2)
        return eq_ci_avx2(a, b, n);
#endif
    return eq_ci_scalar(a, b, n);
}
