#include "mtgrep.h"
#include "glob.h"
#include "simd.h"
#include "mt_regex.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t rng_state = 0x123456789abcdef0ull;
static uint64_t rnd(void) {
    rng_state ^= rng_state >> 12;
    rng_state ^= rng_state << 25;
    rng_state ^= rng_state >> 27;
    return rng_state * 2685821657736338717ull;
}

static bool naive_contains(const char *hay, size_t hl, const char *needle,
                           size_t nl) {
    if (nl == 0)
        return true;
    if (nl > hl)
        return false;
    for (size_t i = 0; i + nl <= hl; i++)
        if (memcmp(hay + i, needle, nl) == 0)
            return true;
    return false;
}

static bool naive_contains_ci(const char *hay, size_t hl, const char *needle,
                              size_t nl) {
    if (nl == 0)
        return true;
    if (nl > hl)
        return false;
    for (size_t i = 0; i + nl <= hl; i++) {
        size_t j = 0;
        while (j < nl) {
            unsigned char a = (unsigned char)hay[i + j];
            unsigned char b = (unsigned char)needle[j];
            if (a >= 'A' && a <= 'Z')
                a = (unsigned char)(a + 32);
            if (b >= 'A' && b <= 'Z')
                b = (unsigned char)(b + 32);
            if (a != b)
                break;
            j++;
        }
        if (j == nl)
            return true;
    }
    return false;
}

int main(void) {
    char hay[512] = {0};
    char needle[16] = {0};
    /* SIMD/scalar literal search equivalence */
    for (int iter = 0; iter < 20000; iter++) {
        size_t hl = rnd() % sizeof(hay);
        for (size_t i = 0; i < hl; i++)
            hay[i] = (char)(' ' + (rnd() % 95));
        size_t nl = rnd() % sizeof(needle);
        for (size_t i = 0; i < nl; i++)
            needle[i] = (char)(' ' + (rnd() % 95));
        bool a = simd_contains(hay, hl, needle, nl);
        bool b = naive_contains(hay, hl, needle, nl);
        if (a != b) {
            fprintf(stderr, "fuzz mismatch at iter %d\n", iter);
            return 1;
        }
        bool ac = simd_contains_ci(hay, hl, needle, nl);
        bool bc = naive_contains_ci(hay, hl, needle, nl);
        if (ac != bc) {
            fprintf(stderr, "fuzz ci mismatch at iter %d\n", iter);
            return 1;
        }
        /* glob smoke: must not crash */
        char pat[32];
        size_t pl = rnd() % 16;
        for (size_t i = 0; i < pl; i++) {
            const char *alpha = "abc*?[]!\\";
            pat[i] = alpha[rnd() % 9];
        }
        pat[pl] = '\0';
        char subject[32];
        size_t sl = rnd() % 16;
        for (size_t i = 0; i < sl; i++)
            subject[i] = (char)('a' + (rnd() % 4));
        subject[sl] = '\0';
        (void)glob_match_raw(pat, subject, (rnd() & 1) != 0, (rnd() & 1) != 0);
    }
    /* Regex compile/match smoke against a naive literal check where exact */
    const char *pats[] = {"a", "abc", "needle", "", "x y", "\\"};
    for (size_t pi = 0; pi < sizeof(pats) / sizeof(pats[0]); pi++) {
        struct options o;
        options_init_defaults(&o);
        o.mode = MT_MODE_RIPGREP;
        o.syntax = MT_SYN_RUST;
        o.fixed_strings = true;
        strvec_push(&o.patterns, pats[pi]);
        struct pattern_set ps;
        char *err = NULL;
        int rc = pattern_set_compile(&ps, &o, &err);
        if (rc != 0) {
            free(err);
            options_free(&o);
            continue;
        }
        struct regex_thread th;
        regex_thread_init(&th);
        for (int iter = 0; iter < 500; iter++) {
            char buf[64] = {0};
            size_t len = rnd() % sizeof(buf);
            for (size_t i = 0; i < len; i++)
                buf[i] = (char)('a' + (rnd() % 4));
            bool got = line_has_match(&ps, &th, buf, len);
            bool want = naive_contains(buf, len, pats[pi], strlen(pats[pi]));
            if (got != want) {
                fprintf(stderr, "regex fuzz mismatch pat=%s iter=%d\n",
                        pats[pi], iter);
                return 1;
            }
        }
        regex_thread_free(&th);
        pattern_set_free(&ps);
        options_free(&o);
    }
    printf("fuzz smoke passed\n");
    return 0;
}
