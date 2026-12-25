#include "mtgrep.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <locale.h>
#ifndef _WIN32
#include <langinfo.h>
#endif

static bool g_locale_ready;
static bool g_locale_utf8;

void mt_locale_init(void) {
    if (g_locale_ready)
        return;
    g_locale_ready = true;
    if (!setlocale(LC_ALL, ""))
        setlocale(LC_ALL, "C");
#ifdef _WIN32
    /* Windows console/file APIs use UTF-8 in mtgrep; treat the active ANSI
     * code page as UTF-8 only when it actually is. */
    g_locale_utf8 = GetACP() == CP_UTF8;
#else
    const char *cs = nl_langinfo(CODESET);
    g_locale_utf8 = cs && (strcasecmp(cs, "UTF-8") == 0 ||
                           strcasecmp(cs, "UTF8") == 0);
#endif
}

bool mt_locale_utf8(void) {
    if (!g_locale_ready)
        mt_locale_init();
    return g_locale_utf8;
}

bool mt_locale_collate_has_no_rules(void) {
    mt_locale_init();
    const char *nm = setlocale(LC_COLLATE, NULL);
    if (!nm)
        return true;
    return strcmp(nm, "C") == 0 || strcmp(nm, "POSIX") == 0 ||
           strcasecmp(nm, "C.UTF-8") == 0 ||
           strcasecmp(nm, "C.UTF8") == 0 ||
           strcasecmp(nm, "C.utf-8") == 0;
}

bool mt_utf8_decode(const char *s, size_t len, size_t pos, uint32_t *out) {
    if (pos >= len) {
        *out = 0;
        return false;
    }
    const unsigned char *u = (const unsigned char *)s;
    unsigned c = u[pos];
    if (c < 0x80) {
        *out = c;
        return true;
    }
    size_t need;
    uint32_t cp;
    if ((c & 0xe0) == 0xc0) {
        need = 1;
        cp = c & 0x1f;
    } else if ((c & 0xf0) == 0xe0) {
        need = 2;
        cp = c & 0x0f;
    } else if ((c & 0xf8) == 0xf0) {
        need = 3;
        cp = c & 0x07;
    } else {
        *out = c;
        return false;
    }
    if (pos + need >= len) {
        *out = c;
        return false;
    }
    for (size_t k = 1; k <= need; k++) {
        unsigned char x = u[pos + k];
        if ((x & 0xc0) != 0x80) {
            *out = c;
            return false;
        }
        cp = (cp << 6) | (x & 0x3f);
    }
    if ((need == 1 && cp < 0x80) || (need == 2 && cp < 0x800) ||
        (need == 3 && cp < 0x10000) || cp > 0x10ffff ||
        (cp >= 0xd800 && cp <= 0xdfff)) {
        *out = c;
        return false;
    }
    *out = cp;
    return true;
}

bool mt_utf8_valid(const char *s, size_t len) {
    size_t i = 0;
    const unsigned char *u = (const unsigned char *)s;
    while (i < len) {
        unsigned c = u[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t n;
        if (c >= 0xc2 && c <= 0xdf)
            n = 2;
        else if (c >= 0xe0 && c <= 0xef)
            n = 3;
        else if (c >= 0xf0 && c <= 0xf4)
            n = 4;
        else
            return false;
        if (i + n > len)
            return false;
        for (size_t k = 1; k < n; k++)
            if ((u[i + k] & 0xc0) != 0x80)
                return false;
        if (n == 3) {
            if (c == 0xe0 && u[i + 1] < 0xa0)
                return false;
            if (c == 0xed && u[i + 1] > 0x9f)
                return false;
        } else if (n == 4) {
            if (c == 0xf0 && u[i + 1] < 0x90)
                return false;
        }
        i += n;
    }
    return true;
}

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) {
        fputs("mtgrep: out of memory\n", stderr);
        abort();
    }
    return p;
}

void *xcalloc(size_t n, size_t sz) {
    if (sz && n > SIZE_MAX / sz) {
        fputs("mtgrep: allocation overflow\n", stderr);
        abort();
    }
    void *p = calloc(n ? n : 1, sz ? sz : 1);
    if (!p) {
        fputs("mtgrep: out of memory\n", stderr);
        abort();
    }
    return p;
}

void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        fputs("mtgrep: out of memory\n", stderr);
        abort();
    }
    return q;
}

void *xreallocarray(void *p, size_t n, size_t sz) {
    if (sz && n > SIZE_MAX / sz) {
        fputs("mtgrep: allocation overflow\n", stderr);
        abort();
    }
    return xrealloc(p, n * sz);
}

char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}

char *xstrndup(const char *s, size_t n) {
    if (n == SIZE_MAX) {
        fputs("mtgrep: allocation overflow\n", stderr);
        abort();
    }
    char *p = xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

char *path_join(const char *a, const char *b) {
    if (!a || !*a)
        return xstrdup(b);
    if (!b || !*b)
        return xstrdup(a);
    size_t al = strlen(a);
    while (al > 1 && (a[al - 1] == '/' || a[al - 1] == '\\'))
        al--;
    size_t bl = strlen(b);
    bool need_slash = !(al == 1 && a[0] == '/');
    if (al > SIZE_MAX - bl - 2) {
        fputs("mtgrep: path too long\n", stderr);
        abort();
    }
    char *out = xmalloc(al + (need_slash ? 1 : 0) + bl + 1);
    memcpy(out, a, al);
    size_t pos = al;
    if (need_slash)
        out[pos++] = '/';
    memcpy(out + pos, b, bl);
    out[pos + bl] = '\0';
    return out;
}

const char *path_basename(const char *path) {
    if (!path)
        return "";
    size_t n = strlen(path);
    while (n > 1 && (path[n - 1] == '/' || path[n - 1] == '\\'))
        n--;
    const char *pidx = path + n;
    while (pidx > path && pidx[-1] != '/' && pidx[-1] != '\\')
        pidx--;
    return pidx;
}

uint64_t now_monotonic_ns(void) {
    return mt_monotonic_ns();
}

int available_cpus(void) {
    return mt_available_cpus();
}

bool parse_u64_str(const char *s, uint64_t *out) {
    if (!s || !*s)
        return false;
    const char *p = s;
    if (*p == '+')
        p++;
    if (!*p)
        return false;
    uint64_t v = 0;
    for (; *p; p++) {
        if (*p < '0' || *p > '9')
            return false;
        uint64_t d = (uint64_t)(*p - '0');
        if (v > (UINT64_MAX - d) / 10)
            return false;
        v = v * 10 + d;
    }
    *out = v;
    return true;
}

bool parse_u64_saturate(const char *s, uint64_t *out) {
    if (!s || !*s)
        return false;
    const char *p = s;
    if (*p == '+')
        p++;
    if (!*p)
        return false;
    uint64_t v = 0;
    bool saturated = false;
    for (; *p; p++) {
        if (*p < '0' || *p > '9')
            return false;
        uint64_t d = (uint64_t)(*p - '0');
        if (saturated)
            continue;
        if (v > (UINT64_MAX - d) / 10) {
            v = UINT64_MAX;
            saturated = true;
        } else {
            v = v * 10 + d;
        }
    }
    *out = v;
    return true;
}

bool parse_u64_range(const char *s, uint64_t minv, uint64_t maxv, uint64_t *out) {
    uint64_t v;
    if (!parse_u64_str(s, &v))
        return false;
    if (v < minv || v > maxv)
        return false;
    *out = v;
    return true;
}

bool str_no_upper(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p >= 'A' && *p <= 'Z')
            return false;
    }
    return true;
}

void strvec_push_owned(struct strvec *sv, char *s) {
    if (sv->n == sv->cap) {
        size_t nc = sv->cap ? sv->cap * 2 : 8;
        if (nc < sv->cap)
            abort();
        sv->v = xreallocarray(sv->v, nc, sizeof(*sv->v));
        sv->cap = nc;
    }
    sv->v[sv->n++] = s;
}

void strvec_push(struct strvec *sv, const char *s) {
    strvec_push_owned(sv, xstrdup(s));
}

void strvec_free(struct strvec *sv) {
    for (size_t i = 0; i < sv->n; i++)
        free(sv->v[i]);
    free(sv->v);
    memset(sv, 0, sizeof(*sv));
}

#ifdef _WIN32
static char *lexical_abs_windows(const char *path) {
    const char *src = (path && *path) ? path : ".";
    char *full = _fullpath(NULL, src, 0);
    if (!full)
        return xstrdup(src);
    for (char *p = full; *p; p++) {
        if (*p == '\\')
            *p = '/';
    }
    return full;
}
#endif

char *lexical_abs(const char *path) {
#ifdef _WIN32
    return lexical_abs_windows(path);
#else
    char *full;
    if (!path || !*path) {
        char *cwd = getcwd(NULL, 0);
        return cwd ? cwd : xstrdup("/");
    }
    if (path[0] == '/') {
        full = xstrdup(path);
    } else {
        char *cwd = getcwd(NULL, 0);
        if (!cwd)
            return xstrdup(path);
        full = path_join(cwd, path);
        free(cwd);
    }
    size_t flen = strlen(full);
    char **parts = xmalloc((flen / 2 + 2) * sizeof(char *));
    size_t nparts = 0;
    char *copy = xstrdup(full);
    char *p = copy;
    while (*p) {
        while (*p == '/')
            p++;
        if (!*p)
            break;
        char *start = p;
        while (*p && *p != '/')
            p++;
        if (*p)
            *p++ = '\0';
        if (strcmp(start, ".") == 0) {
            continue;
        } else if (strcmp(start, "..") == 0) {
            if (nparts > 0)
                nparts--;
        } else {
            parts[nparts++] = start;
        }
    }
    size_t total = 1;
    for (size_t i = 0; i < nparts; i++)
        total += strlen(parts[i]) + 1;
    char *out = xmalloc(total + 1);
    size_t pos = 0;
    out[pos++] = '/';
    for (size_t i = 0; i < nparts; i++) {
        size_t l = strlen(parts[i]);
        memcpy(out + pos, parts[i], l);
        pos += l;
        if (i + 1 < nparts)
            out[pos++] = '/';
    }
    out[pos] = '\0';
    free(parts);
    free(copy);
    free(full);
    return out;
#endif
}
