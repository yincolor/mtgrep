#include "glob.h"
#include "mtgrep.h"
#include "simd.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>

/* Adapted from fnd src/glob.c (AGPL-3.0). */

static bool has_meta(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '*' || c == '?' || c == '[' || c == '\\')
            return true;
    }
    return false;
}

static unsigned char lc(unsigned char c, bool ci) {
    return ci ? (unsigned char)tolower(c) : c;
}

void glob_init(struct glob_pat *g, const char *pattern, bool ci, bool path_mode) {
    memset(g, 0, sizeof(*g));
    g->poly = xstrdup(pattern ? pattern : "");
    g->ci = ci;
    g->path_mode = path_mode;
    g->valid = true;
    const char *p = g->poly;
    size_t len = strlen(p);
    if (!has_meta(p, len)) {
        g->kind = GLOB_EXACT;
        g->lit = xstrdup(p);
        g->lit_len = len;
        return;
    }
    if (g->path_mode) {
        g->kind = GLOB_GENERAL;
        g->lit = xstrdup(p);
        g->lit_len = len;
        return;
    }
    if (len >= 1 && p[0] == '*' && !has_meta(p + 1, len - 1)) {
        g->kind = GLOB_SUFFIX;
        g->lit = xstrdup(p + 1);
        g->lit_len = len - 1;
        return;
    }
    if (len >= 1 && p[len - 1] == '*' && !has_meta(p, len - 1)) {
        g->kind = GLOB_PREFIX;
        g->lit = xstrndup(p, len - 1);
        g->lit_len = len - 1;
        return;
    }
    if (len >= 2 && p[0] == '*' && p[len - 1] == '*' &&
        !has_meta(p + 1, len - 2)) {
        g->kind = GLOB_CONTAINS;
        g->lit = xstrndup(p + 1, len - 2);
        g->lit_len = len - 2;
        return;
    }
    g->kind = GLOB_GENERAL;
    g->lit = xstrdup(p);
    g->lit_len = len;
}

void glob_free(struct glob_pat *g) {
    free(g->poly);
    free(g->lit);
    memset(g, 0, sizeof(*g));
}

static bool bytes_eq(const char *a, const char *b, size_t n, bool ci) {
    if (n == 0)
        return true;
    if (!ci)
        return n == 1 ? a[0] == b[0] : memcmp(a, b, n) == 0;
    return simd_eq_ci(a, b, n);
}

static bool contains_bytes(const char *hay, size_t hlen,
                           const char *needle, size_t nlen, bool ci) {
    if (!ci)
        return simd_contains(hay, hlen, needle, nlen);
    return simd_contains_ci(hay, hlen, needle, nlen);
}

static bool match_class(const char **pp, unsigned char c, bool ci) {
    const char *p = *pp + 1;
    bool neg = false;
    if (*p == '!' || *p == '^') {
        neg = true;
        p++;
    }
    bool matched = false;
    bool first = true;
    while (*p && (*p != ']' || first)) {
        first = false;
        unsigned char start;
        if (*p == '[' && p[1] == ':') {
            const char *q = strstr(p + 2, ":]");
            if (q) {
                size_t nl = (size_t)(q - (p + 2));
                const char *nm = p + 2;
                bool m = false;
                if (nl == 5 && strncmp(nm, "alpha", 5) == 0)
                    m = isalpha(c) != 0;
                else if (nl == 5 && strncmp(nm, "digit", 5) == 0)
                    m = isdigit(c) != 0;
                else if (nl == 5 && strncmp(nm, "alnum", 5) == 0)
                    m = isalnum(c) != 0;
                else if (nl == 5 && strncmp(nm, "space", 5) == 0)
                    m = isspace(c) != 0;
                else if (nl == 5 && strncmp(nm, "upper", 5) == 0)
                    m = isupper(c) != 0;
                else if (nl == 5 && strncmp(nm, "lower", 5) == 0)
                    m = islower(c) != 0;
                else if (nl == 6 && strncmp(nm, "xdigit", 6) == 0)
                    m = isxdigit(c) != 0;
                else if (nl == 5 && strncmp(nm, "blank", 5) == 0)
                    m = isblank(c) != 0;
                else if (nl == 5 && strncmp(nm, "punct", 5) == 0)
                    m = ispunct(c) != 0;
                else if (nl == 5 && strncmp(nm, "cntrl", 5) == 0)
                    m = iscntrl(c) != 0;
                else if (nl == 5 && strncmp(nm, "graph", 5) == 0)
                    m = isgraph(c) != 0;
                else if (nl == 5 && strncmp(nm, "print", 5) == 0)
                    m = isprint(c) != 0;
                if (m)
                    matched = true;
                p = q + 2;
                continue;
            }
        }
        if (*p == '\\' && p[1]) {
            p++;
            start = (unsigned char)*p++;
        } else {
            start = (unsigned char)*p++;
        }
        if (*p == '-' && p[1] && p[1] != ']') {
            p++;
            unsigned char end;
            if (*p == '\\' && p[1]) {
                p++;
                end = (unsigned char)*p++;
            } else {
                end = (unsigned char)*p++;
            }
            if (start > end) {
                unsigned char t = start;
                start = end;
                end = t;
            }
            unsigned char cc = lc(c, ci);
            unsigned char lo = lc(start, ci);
            unsigned char hi = lc(end, ci);
            if (lo > hi) {
                unsigned char t = lo;
                lo = hi;
                hi = t;
            }
            if (cc >= lo && cc <= hi)
                matched = true;
        } else {
            if (lc(c, ci) == lc(start, ci))
                matched = true;
        }
    }
    if (*p == ']')
        p++;
    *pp = p;
    return neg ? !matched : matched;
}

static bool glob_rec_n(const char *p, const char *s, size_t slen,
                       bool ci, bool path_mode) {
    size_t si = 0;
    while (*p) {
        if (*p == '*') {
            int stars = 0;
            while (*p == '*') {
                stars++;
                p++;
            }
            bool dbl = stars >= 2;
            if (path_mode && dbl && *p == '/') {
                if (glob_rec_n(p + 1, s + si, slen - si, ci, path_mode))
                    return true;
                for (size_t q = si; q < slen; q++) {
                    if (s[q] == '/' &&
                        glob_rec_n(p + 1, s + q + 1, slen - q - 1, ci, path_mode))
                        return true;
                }
                return false;
            }
            if (!path_mode || dbl) {
                for (size_t q = si;; q++) {
                    if (glob_rec_n(p, s + q, slen - q, ci, path_mode))
                        return true;
                    if (q == slen)
                        return false;
                }
            } else {
                for (size_t q = si;; q++) {
                    if (glob_rec_n(p, s + q, slen - q, ci, path_mode))
                        return true;
                    if (q == slen || s[q] == '/')
                        return false;
                }
            }
        } else if (*p == '?') {
            if (si >= slen || (path_mode && s[si] == '/'))
                return false;
            p++;
            si++;
        } else if (*p == '[') {
            if (si >= slen || (path_mode && s[si] == '/'))
                return false;
            const char *pp = p;
            bool m = match_class(&pp, (unsigned char)s[si], ci);
            p = pp;
            if (!m)
                return false;
            si++;
        } else if (*p == '\\') {
            p++;
            if (!*p)
                return si == slen;
            if (si >= slen ||
                lc((unsigned char)*p, ci) != lc((unsigned char)s[si], ci))
                return false;
            p++;
            si++;
        } else {
            if (si >= slen ||
                lc((unsigned char)*p, ci) != lc((unsigned char)s[si], ci))
                return false;
            p++;
            si++;
        }
    }
    return si == slen;
}

bool glob_match_raw(const char *pattern, const char *str, bool ci, bool path_mode) {
    return glob_rec_n(pattern, str, strlen(str), ci, path_mode);
}

bool glob_match_n(const struct glob_pat *g, const char *str, size_t len) {
    if (!g || !g->valid)
        return false;
    switch (g->kind) {
    case GLOB_EXACT:
        return len == g->lit_len && bytes_eq(str, g->lit, len, g->ci);
    case GLOB_PREFIX:
        return len >= g->lit_len && bytes_eq(str, g->lit, g->lit_len, g->ci);
    case GLOB_SUFFIX:
        return len >= g->lit_len &&
               bytes_eq(str + len - g->lit_len, g->lit, g->lit_len, g->ci);
    case GLOB_CONTAINS:
        return contains_bytes(str, len, g->lit, g->lit_len, g->ci);
    case GLOB_GENERAL:
    default:
        return glob_rec_n(g->poly, str, len, g->ci, g->path_mode);
    }
}

bool glob_match(const struct glob_pat *g, const char *str) {
    return glob_match_n(g, str, strlen(str));
}
