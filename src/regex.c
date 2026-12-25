#include "mtgrep.h"
#include "mt_regex.h"
#include "simd.h"
#include "engine.h"
#include "unicode_tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <wctype.h>

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

struct sbuf {
    char *p;
    size_t n, cap;
};

static void sb_putc(struct sbuf *b, char c) {
    if (b->n + 1 >= b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 64;
        if (nc <= b->cap)
            abort();
        b->p = xrealloc(b->p, nc);
        b->cap = nc;
    }
    b->p[b->n++] = c;
    b->p[b->n] = '\0';
}

static void sb_puts(struct sbuf *b, const char *s) {
    while (*s)
        sb_putc(b, *s++);
}

/* Translate POSIX BRE (plus GNU extensions) into a PCRE2 pattern. */
static char *translate_bre(const char *pat) {
    struct sbuf b = {0};
    size_t len = strlen(pat);
    bool prev_atom = false;
    bool group_start = true;
    /* depth stack: whether a group has started an alternation branch */
    for (size_t i = 0; i < len; i++) {
        char c = pat[i];
        if (c == '\\' && i + 1 < len) {
            char n = pat[++i];
            switch (n) {
            case '(':
                sb_putc(&b, '(');
                prev_atom = false;
                group_start = true;
                break;
            case ')':
                sb_putc(&b, ')');
                prev_atom = true;
                group_start = false;
                break;
            case '{':
                sb_putc(&b, '{');
                prev_atom = true;
                break;
            case '}':
                sb_putc(&b, '}');
                prev_atom = true;
                break;
            case '+':
                sb_putc(&b, '+');
                prev_atom = true;
                break;
            case '?':
                sb_putc(&b, '?');
                prev_atom = true;
                break;
            case '|':
                sb_putc(&b, '|');
                prev_atom = false;
                group_start = true;
                break;
            case '<':
            case '>':
                sb_puts(&b, "\\b");
                prev_atom = false;
                break;
            default:
                sb_putc(&b, '\\');
                sb_putc(&b, n);
                prev_atom = true;
                group_start = false;
                break;
            }
            continue;
        }
        if (c == '[') {
            /* Copy bracket expression verbatim. */
            sb_putc(&b, '[');
            i++;
            if (i < len && pat[i] == '^') {
                sb_putc(&b, '^');
                i++;
            }
            if (i < len && pat[i] == ']') {
                sb_putc(&b, ']');
                i++;
            }
            while (i < len && pat[i] != ']') {
                if (pat[i] == '[' && i + 1 < len &&
                    (pat[i + 1] == ':' || pat[i + 1] == '.' ||
                     pat[i + 1] == '=')) {
                    char kind = pat[i + 1];
                    sb_putc(&b, '[');
                    sb_putc(&b, kind);
                    i += 2;
                    while (i + 1 < len &&
                           !(pat[i] == kind && pat[i + 1] == ']')) {
                        sb_putc(&b, pat[i]);
                        i++;
                    }
                    if (i + 1 < len) {
                        sb_putc(&b, kind);
                        sb_putc(&b, ']');
                        i++;
                    }
                    continue;
                }
                sb_putc(&b, pat[i]);
                i++;
            }
            if (i < len && pat[i] == ']')
                sb_putc(&b, ']');
            prev_atom = true;
            group_start = false;
            continue;
        }
        if (c == '.') {
            sb_putc(&b, '.');
            prev_atom = true;
            group_start = false;
        } else if (c == '^') {
            if (i == 0 || (prev_atom == false && group_start)) {
                sb_putc(&b, '^');
                group_start = true;
            } else {
                sb_puts(&b, "\\^");
                prev_atom = true;
                group_start = false;
            }
        } else if (c == '$') {
            bool at_end = (i + 1 == len) ||
                          (i + 2 < len && pat[i + 1] == '\\' &&
                           (pat[i + 2] == ')' || pat[i + 2] == '|'));
            if (at_end)
                sb_putc(&b, '$');
            else {
                sb_puts(&b, "\\$");
                prev_atom = true;
                group_start = false;
            }
        } else if (c == '*') {
            if (prev_atom)
                sb_putc(&b, '*');
            else
                sb_puts(&b, "\\*");
        } else if (c == '+' || c == '?' || c == '|' || c == '(' ||
                   c == ')' || c == '{' || c == '}' || c == ']') {
            sb_putc(&b, '\\');
            sb_putc(&b, c);
            prev_atom = true;
            group_start = false;
        } else {
            if (c == '\\') {
                sb_puts(&b, "\\\\");
            } else {
                sb_putc(&b, c);
            }
            prev_atom = true;
            group_start = false;
        }
    }
    if (!b.p)
        return xstrdup("");
    return b.p;
}

static char *translate_ere(const char *pat) {
    struct sbuf b = {0};
    for (size_t i = 0; pat[i]; i++) {
        if (pat[i] == '\\' && (pat[i + 1] == '<' || pat[i + 1] == '>')) {
            sb_puts(&b, "\\b");
            i++;
        } else {
            sb_putc(&b, pat[i]);
        }
    }
    return b.p ? b.p : xstrdup("");
}

static bool validate_rust_pattern(const char *pat, char **why) {
    size_t n = strlen(pat);
    bool in_class = false;
    for (size_t i = 0; i < n; i++) {
        char c = pat[i];
        if (c == '\\') {
            if (i + 1 >= n)
                break;
            char nx = pat[++i];
            if (!in_class && nx >= '1' && nx <= '9') {
                *why = xstrdup("backreferences are not supported without --pcre2");
                return false;
            }
            if (!in_class && nx == 'k') {
                *why = xstrdup("backreferences are not supported without --pcre2");
                return false;
            }
            if (!in_class && (nx == 'Q' || nx == 'E')) {
                *why = xstrdup("\\Q/\\E quoting is not supported without --pcre2");
                return false;
            }
            continue;
        }
        if (in_class) {
            if (c == ']')
                in_class = false;
            continue;
        }
        if (c == '[') {
            in_class = true;
            continue;
        }
        if (c == '(' && i + 1 < n && pat[i + 1] == '?') {
            if (i + 2 < n) {
                char a = pat[i + 2];
                if (a == '=' || a == '!' || a == '>' || a == 'R' ||
                    a == '&' || a == 'C' || a == '|' || a == '#') {
                    *why = xstrdup("look-around/atomic/recursion is not supported without --pcre2");
                    return false;
                }
                if (a == '<' && i + 3 < n &&
                    (pat[i + 3] == '=' || pat[i + 3] == '!')) {
                    *why = xstrdup("look-around is not supported without --pcre2");
                    return false;
                }
            }
        }
        if ((c == '*' || c == '+' || c == '?' ||
             (c == '}' && i > 0 &&
              (isdigit((unsigned char)pat[i - 1]) || pat[i - 1] == ','))) &&
            i + 1 < n && pat[i + 1] == '+') {
            *why = xstrdup("possessive quantifiers are not supported without --pcre2");
            return false;
        }
    }
    return true;
}

/* Extract a conservative mandatory literal prefix from a PCRE2 pattern.
   Returns NULL when unsure; never returns a literal that might not appear in
   every matching string. */
static char *extract_prefix(const char *pat, size_t *len_out) {
    if (!pat || !*pat)
        return NULL;
    bool in_class = false;
    int depth = 0;
    for (size_t i = 0; pat[i]; i++) {
        char c = pat[i];
        if (c == '\\') {
            if (pat[i + 1])
                i++;
            continue;
        }
        if (in_class) {
            if (c == ']')
                in_class = false;
            continue;
        }
        if (c == '[') {
            in_class = true;
            continue;
        }
        if (c == '(') {
            depth++;
            continue;
        }
        if (c == ')' && depth > 0) {
            depth--;
            continue;
        }
        if (c == '|' && depth == 0)
            return NULL;
    }
    struct sbuf b = {0};
    size_t i = 0;
    if (pat[0] == '^')
        i = 1;
    while (pat[i]) {
        char c = pat[i];
        if (c == '\\') {
            if (!pat[i + 1])
                break;
            char n = pat[i + 1];
            if (isalnum((unsigned char)n))
                break;
            c = n;
            i += 2;
        } else if (c == '.' || c == '*' || c == '?' || c == '+' ||
                   c == '{' || c == '}' || c == '(' || c == ')' ||
                   c == '[' || c == ']' || c == '|' || c == '^' ||
                   c == '$') {
            break;
        } else {
            c = pat[i++];
        }
        if (pat[i] == '*' || pat[i] == '+' || pat[i] == '?' ||
            pat[i] == '{')
            break;
        sb_putc(&b, c);
    }
    if (b.n == 0) {
        free(b.p);
        return NULL;
    }
    *len_out = b.n;
    return b.p;
}

static void regex_thread_ensure(struct regex_thread *t) {
    if (!t || t->match_data)
        return;
    t->match_data = pcre2_match_data_create(64, NULL);
    t->match_context = pcre2_match_context_create(NULL);
    t->jit_stack = pcre2_jit_stack_create(32 * 1024, 512 * 1024, NULL);
    if (t->match_context && t->jit_stack)
        pcre2_jit_stack_assign((pcre2_match_context *)t->match_context,
                               NULL, (pcre2_jit_stack *)t->jit_stack);
}

static struct mt_regex_ctx *regex_thread_eng_ctx(struct regex_thread *t) {
    if (!t)
        return NULL;
    if (!t->eng_ctx)
        t->eng_ctx = mt_regex_ctx_new();
    return t->eng_ctx;
}

void regex_thread_init(struct regex_thread *t) {
    memset(t, 0, sizeof(*t));
}

void regex_thread_free(struct regex_thread *t) {
    if (t->jit_stack)
        pcre2_jit_stack_free((pcre2_jit_stack *)t->jit_stack);
    if (t->match_context)
        pcre2_match_context_free((pcre2_match_context *)t->match_context);
    if (t->match_data)
        pcre2_match_data_free((pcre2_match_data *)t->match_data);
    if (t->eng_ctx)
        mt_regex_ctx_delete(t->eng_ctx);
    free(t->dfa_ws);
    memset(t, 0, sizeof(*t));
}

static bool compile_one(struct pattern *p, const struct options *opt,
                        bool ci, char **errmsg) {
    p->ci = ci;
    p->fixed = opt->fixed_strings;
    p->word_regexp = opt->word_regexp;
    p->line_regexp = opt->line_regexp;
    p->grep_word = (opt->mode == MT_MODE_GREP) && opt->word_regexp &&
                   !opt->line_regexp;
    p->unicode = (opt->mode == MT_MODE_RIPGREP) ||
                 (opt->mode == MT_MODE_GREP && mt_locale_utf8());
    p->locale_wctype = (opt->mode == MT_MODE_GREP) && mt_locale_utf8();
    if (!p->fixed && !p->locale_wctype) {
        bool plain = true;
        for (const char *q = p->orig; *q; q++) {
            if (strchr(".^$*+?()[]{}|\\", *q) != NULL) {
                plain = false;
                break;
            }
        }
        if (plain)
            p->fixed = true;
    }
    if (p->fixed) {
        size_t l = strlen(p->orig);
        p->pref_lit = xstrdup(p->orig);
        p->pref_len = l;
        p->pref_ci = ci;
        p->empty_literal = (l == 0);
        return true;
    }
    bool use_engine = !opt->pcre2 && opt->syntax != MT_SYN_PCRE;
    if (use_engine) {
        if (opt->syntax == MT_SYN_RUST && !opt->auto_hybrid_regex) {
            char *why = NULL;
            if (!validate_rust_pattern(p->orig, &why)) {
                size_t n = strlen(p->orig) + strlen(why) + 96;
                *errmsg = xmalloc(n);
                snprintf(*errmsg, n, "regex parse error in '%s': %s",
                         p->orig, why);
                free(why);
                return false;
            }
        }
        char *eerr = NULL;
        bool engine_word = opt->word_regexp &&
                           (opt->syntax == MT_SYN_RUST);
        if (mt_regex_compile(&p->eng, p->orig, opt->syntax, ci,
                             opt->multiline, opt->multiline_dotall,
                             engine_word, opt->line_regexp,
                             opt->crlf && opt->mode == MT_MODE_RIPGREP,
                             &eerr) == 0) {
            size_t plen = 0;
            bool pci = false;
            char *pref = mt_regex_prefix(p->eng, &plen, &pci);
            if (pref) {
                p->pref_lit = pref;
                p->pref_len = plen;
                p->pref_ci = pci;
            }
            return true;
        }
        if (!opt->auto_hybrid_regex) {
            if (opt->mode == MT_MODE_GREP) {
                const char *msg = "Invalid regular expression";
                if (eerr && strstr(eerr, "Invalid collation character"))
                    msg = "Invalid collation character";
                else if (eerr && strstr(eerr, "Invalid range end"))
                    msg = "Invalid range end";
                else if (eerr && (strstr(eerr, "unknown character class") ||
                                  strstr(eerr, "Invalid character class")))
                    msg = "Invalid character class name";
                else if (eerr && strstr(eerr, "unterminated bracket"))
                    msg = "Unmatched [, [^, [:, [., or [=";
                *errmsg = xstrdup(msg);
            } else {
                size_t n = strlen(p->orig) + strlen(eerr ? eerr : "") + 96;
                *errmsg = xmalloc(n);
                snprintf(*errmsg, n, "regex parse error in '%s': %s",
                         p->orig, eerr ? eerr : "invalid pattern");
            }
            free(eerr);
            return false;
        }
        free(eerr);
        /* --auto-hybrid-regex falls through to PCRE2 for PCRE-only
         * constructs (look-around, backreferences, etc.). */
    }
    char *trans = NULL;
    switch (opt->syntax) {
    case MT_SYN_BRE:
        trans = translate_bre(p->orig);
        break;
    case MT_SYN_ERE:
        trans = translate_ere(p->orig);
        break;
    case MT_SYN_RUST:
        if (!opt->pcre2 && !opt->auto_hybrid_regex) {
            char *why = NULL;
            if (!validate_rust_pattern(p->orig, &why)) {
                size_t n = strlen(p->orig) + strlen(why) + 96;
                *errmsg = xmalloc(n);
                snprintf(*errmsg, n, "regex parse error in '%s': %s",
                         p->orig, why);
                free(why);
                return false;
            }
        }
        trans = xstrdup(p->orig);
        break;
    case MT_SYN_PCRE:
    default:
        trans = xstrdup(p->orig);
        break;
    }
    if (!trans)
        trans = xstrdup("");
    size_t tl = strlen(trans);
    char *wrapped = NULL;
    if (opt->line_regexp) {
        size_t n = tl + 16;
        wrapped = xmalloc(n);
        if (opt->multiline)
            snprintf(wrapped, n, "^(?:%s)$", trans);
        else
            snprintf(wrapped, n, "\\A(?:%s)\\z", trans);
    } else if (opt->word_regexp) {
        size_t n = tl + 64;
        wrapped = xmalloc(n);
        snprintf(wrapped, n, "(?<![A-Za-z0-9_])(?:%s)(?![A-Za-z0-9_])",
                 trans);
    } else {
        wrapped = xstrdup(trans);
    }
    uint32_t copts = 0;
    if (ci)
        copts |= PCRE2_CASELESS;
    if (opt->mode == MT_MODE_RIPGREP) {
        bool valid_utf8 = true;
        const unsigned char *u = (const unsigned char *)wrapped;
        size_t ulen = strlen(wrapped);
        for (size_t i = 0; i < ulen;) {
            unsigned char c = u[i];
            size_t need = 0;
            if (c < 0x80) need = 0;
            else if ((c & 0xe0) == 0xc0) need = 1;
            else if ((c & 0xf0) == 0xe0) need = 2;
            else if ((c & 0xf8) == 0xf0) need = 3;
            else { valid_utf8 = false; break; }
            if (i + need >= ulen) { valid_utf8 = false; break; }
            for (size_t k = 1; k <= need; k++)
                if ((u[i + k] & 0xc0) != 0x80) { valid_utf8 = false; break; }
            if (!valid_utf8) break;
            i += need + 1;
        }
        if (valid_utf8) {
            copts |= PCRE2_UTF;
#ifdef PCRE2_MATCH_INVALID_UTF
            copts |= PCRE2_MATCH_INVALID_UTF;
#endif
        }
    }
    if (opt->multiline)
        copts |= PCRE2_MULTILINE;
    if (opt->multiline_dotall)
        copts |= PCRE2_DOTALL;
    int errcode = 0;
    PCRE2_SIZE erroff = 0;
    pcre2_code *code = pcre2_compile((PCRE2_SPTR)wrapped,
                                     PCRE2_ZERO_TERMINATED, copts,
                                     &errcode, &erroff, NULL);
    if (!code) {
        PCRE2_UCHAR buf[256];
        pcre2_get_error_message(errcode, buf, sizeof(buf));
        size_t n = strlen(p->orig) + strlen((char *)buf) + 96;
        *errmsg = xmalloc(n);
        snprintf(*errmsg, n, "regex parse error in '%s' at offset %zu: %s",
                 p->orig, (size_t)erroff, (char *)buf);
        free(trans);
        free(wrapped);
        return false;
    }
    pcre2_jit_compile(code, PCRE2_JIT_COMPLETE);
    p->code = code;
    size_t plen = 0;
    char *pref = extract_prefix(trans, &plen);
    if (pref) {
        p->pref_lit = pref;
        p->pref_len = plen;
        p->pref_ci = ci;
    }
    p->translated = trans;
    free(wrapped);
    return true;
}

int pattern_set_compile(struct pattern_set *ps, const struct options *opt,
                        char **errmsg) {
    memset(ps, 0, sizeof(*ps));
    *errmsg = NULL;
    ps->fixed = opt->fixed_strings;
    ps->word_regexp = opt->word_regexp;
    ps->line_regexp = opt->line_regexp;
    ps->syntax = opt->syntax;
    ps->posix_longest = (opt->mode == MT_MODE_GREP && !opt->pcre2);
    bool smart_ci = opt->ignore_case;
    if (opt->smart_case && !opt->case_sensitive) {
        bool any_upper = false;
        for (size_t i = 0; i < opt->patterns.n; i++)
            if (!str_no_upper(opt->patterns.v[i]))
                any_upper = true;
        ps->has_upper = any_upper;
        smart_ci = !any_upper;
    }
    ps->ci = smart_ci;
    if (opt->patterns.n == 0)
        return 0;
    ps->pats = xcalloc(opt->patterns.n, sizeof(*ps->pats));
    ps->n = opt->patterns.n;
    for (size_t i = 0; i < opt->patterns.n; i++)
        ps->pats[i].orig = xstrdup(opt->patterns.v[i]);
    for (size_t i = 0; i < ps->n; i++) {
        if (!compile_one(&ps->pats[i], opt, smart_ci, errmsg)) {
            pattern_set_free(ps);
            return -1;
        }
    }
    if (ps->n == 1 && ps->pats[0].pref_lit) {
        ps->has_mandatory_literal = true;
        ps->common_pref = xstrdup(ps->pats[0].pref_lit);
        ps->common_pref_len = ps->pats[0].pref_len;
        ps->common_pref_ci = ps->pats[0].pref_ci;
    }
    return 0;
}

void pattern_set_free(struct pattern_set *ps) {
    for (size_t i = 0; i < ps->n; i++) {
        struct pattern *p = &ps->pats[i];
        free(p->orig);
        free(p->translated);
        free(p->pref_lit);
        if (p->code)
            pcre2_code_free((pcre2_code *)p->code);
        if (p->eng)
            mt_regex_free(p->eng);
    }
    free(ps->pats);
    free(ps->common_pref);
    memset(ps, 0, sizeof(*ps));
}

static bool is_word_byte(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') || c == '_';
}

static bool locale_word_cp(uint32_t cp, bool locale_wctype) {
    if (locale_wctype)
        return iswalnum((wint_t)cp) != 0 || cp == '_';
    return uni_word_contains(cp);
}

static bool utf8_word_before(const char *line, size_t pos, bool locale_wctype) {
    if (pos == 0)
        return false;
    size_t i = pos - 1;
    while (i > 0 && ((unsigned char)line[i] & 0xc0) == 0x80 && pos - i < 4)
        i--;
    unsigned char c = (unsigned char)line[i];
    size_t need = 0;
    uint32_t cp = 0;
    if (c < 0x80) {
        cp = c;
        need = 1;
    } else if ((c & 0xe0) == 0xc0) {
        cp = c & 0x1f;
        need = 2;
    } else if ((c & 0xf0) == 0xe0) {
        cp = c & 0x0f;
        need = 3;
    } else if ((c & 0xf8) == 0xf0) {
        cp = c & 0x07;
        need = 4;
    } else {
        return is_word_byte(c);
    }
    if (i + need != pos)
        return is_word_byte((unsigned char)line[pos - 1]);
    for (size_t k = 1; k < need; k++) {
        unsigned char cc = (unsigned char)line[i + k];
        if ((cc & 0xc0) != 0x80)
            return is_word_byte((unsigned char)line[pos - 1]);
        cp = (cp << 6) | (cc & 0x3f);
    }
    return locale_word_cp(cp, locale_wctype);
}

static bool utf8_word_after(const char *line, size_t len, size_t pos,
                            bool locale_wctype) {
    if (pos >= len)
        return false;
    const unsigned char *u = (const unsigned char *)line;
    unsigned char c = u[pos];
    if (c < 0x80)
        return is_word_byte(c);
    size_t need;
    uint32_t cp;
    if ((c & 0xe0) == 0xc0) {
        cp = c & 0x1f;
        need = 2;
    } else if ((c & 0xf0) == 0xe0) {
        cp = c & 0x0f;
        need = 3;
    } else if ((c & 0xf8) == 0xf0) {
        cp = c & 0x07;
        need = 4;
    } else {
        return is_word_byte(c);
    }
    if (pos + need > len)
        return is_word_byte(c);
    for (size_t k = 1; k < need; k++) {
        unsigned char cc = u[pos + k];
        if ((cc & 0xc0) != 0x80)
            return is_word_byte(c);
        cp = (cp << 6) | (cc & 0x3f);
    }
    return locale_word_cp(cp, locale_wctype);
}

static bool fixed_word_before(const struct pattern *p, const char *line,
                              size_t pos) {
    if (p->unicode)
        return utf8_word_before(line, pos, p->locale_wctype);
    return pos > 0 && is_word_byte((unsigned char)line[pos - 1]);
}

static bool fixed_word_after(const struct pattern *p, const char *line,
                             size_t len, size_t pos) {
    if (p->unicode)
        return utf8_word_after(line, len, pos, p->locale_wctype);
    return pos < len && is_word_byte((unsigned char)line[pos]);
}

static bool fixed_match_at(const struct pattern *p, const char *line,
                           size_t len, size_t start, size_t *ms, size_t *me) {
    size_t plen = p->pref_len;
    if (p->line_regexp) {
        if (start > 0 || len != plen)
            return false;
        if (plen == 0) {
            *ms = 0;
            *me = 0;
            return true;
        }
        const char *found = simd_find(line, len, p->pref_lit, plen, p->ci);
        if (!found || found != line)
            return false;
        *ms = 0;
        *me = plen;
        return true;
    }
    if (plen == 0) {
        if (p->word_regexp) {
            for (size_t pos = start; pos <= len; pos++) {
                if (p->unicode && pos < len &&
                    ((unsigned char)line[pos] & 0xc0) == 0x80)
                    continue;
                bool left_ok =
                    (pos == 0) || !fixed_word_before(p, line, pos);
                bool right_ok =
                    (pos == len) || !fixed_word_after(p, line, len, pos);
                if (left_ok && right_ok) {
                    *ms = pos;
                    *me = pos;
                    return true;
                }
            }
            return false;
        }
        if (start <= len) {
            *ms = start;
            *me = start;
            return true;
        }
        return false;
    }
    if (start > len || plen > len - start)
        return false;
    size_t off = start;
    while (off <= len - plen) {
        const char *found = simd_find(line + off, len - off, p->pref_lit,
                                      plen, p->ci);
        if (!found)
            return false;
        size_t pos = (size_t)(found - line);
        bool ok = true;
        if (p->word_regexp) {
            if (pos > 0 && fixed_word_before(p, line, pos))
                ok = false;
            if (pos + plen < len &&
                fixed_word_after(p, line, len, pos + plen))
                ok = false;
        }
        if (ok) {
            *ms = pos;
            *me = pos + plen;
            return true;
        }
        if (pos >= len)
            break;
        off = pos + 1;
    }
    return false;
}

static void regex_thread_ensure_dfa(struct regex_thread *th) {
    if (!th->dfa_ws)
        th->dfa_ws = xmalloc(4096 * sizeof(int));
}

static bool regex_match_raw_at(const struct pattern *p,
                               struct regex_thread *th, const char *line,
                               size_t len, size_t start, size_t *ms,
                               size_t *me, bool posix_longest) {
    if (((!p->code && !p->eng) || !th))
        return false;
    if (p->pref_lit && p->pref_len > 0) {
        /* Conservative prefilter for mandatory prefix/literal. */
        bool simple = !p->translated || !strstr(p->translated, "(?");
        bool ascii_ci_ok = true;
        if (p->pref_ci && (p->unicode || p->locale_wctype)) {
            /* simd_contains_ci only folds ASCII; non-ASCII case folding or
             * locale folds can match without literal ASCII equivalence. */
            ascii_ci_ok = false;
        }
        if (simple &&
            !simd_contains(line + start, len - start, p->pref_lit,
                           p->pref_len) &&
            !p->pref_ci) {
            return false;
        }
        if (simple && p->pref_ci && ascii_ci_ok &&
            !simd_contains_ci(line + start, len - start, p->pref_lit,
                              p->pref_len))
            return false;
    }
    if (p->eng) {
        struct mt_regex_ctx *ectx = regex_thread_eng_ctx(th);
        if (!ectx)
            return false;
        return mt_regex_match_at(p->eng, ectx, line, len, start,
                                 posix_longest, ms, me, NULL, NULL, NULL);
    }
    regex_thread_ensure(th);
    if (!th->match_data)
        return false;
    if (posix_longest) {
        regex_thread_ensure_dfa(th);
        int drc = pcre2_dfa_match((pcre2_code *)p->code, (PCRE2_SPTR)line, len,
                                  start, 0,
                                  (pcre2_match_data *)th->match_data,
                                  (pcre2_match_context *)th->match_context,
                                  th->dfa_ws, 4096);
        if (drc >= 1) {
            PCRE2_SIZE *dov = pcre2_get_ovector_pointer(
                (pcre2_match_data *)th->match_data);
            if (dov[0] <= len && dov[1] <= len && dov[0] <= dov[1]) {
                *ms = (size_t)dov[0];
                *me = (size_t)dov[1];
                return true;
            }
            return false;
        }
        if (drc == PCRE2_ERROR_NOMATCH)
            return false;
    }
    int rc = pcre2_match((pcre2_code *)p->code, (PCRE2_SPTR)line, len,
                         start, 0,
                         (pcre2_match_data *)th->match_data,
                         (pcre2_match_context *)th->match_context);
    if (rc < 0)
        return false;
    PCRE2_SIZE *ov = pcre2_get_ovector_pointer(
        (pcre2_match_data *)th->match_data);
    if (ov[0] > len || ov[1] > len || ov[0] > ov[1]) {
        if (rc == 0 || ov[0] > ov[1])
            return false;
    }
    *ms = (size_t)ov[0];
    *me = (size_t)ov[1];
    return true;
}

static bool regex_match_raw_anchored_at(const struct pattern *p,
                                        struct regex_thread *th,
                                        const char *line, size_t len,
                                        size_t anchor, size_t max_end,
                                        size_t *ms, size_t *me,
                                        bool posix_longest) {
    if (!p->eng || !th)
        return false;
    struct mt_regex_ctx *ectx = regex_thread_eng_ctx(th);
    if (!ectx)
        return false;
    return mt_regex_match_anchored_at(p->eng, ectx, line, len, anchor,
                                      max_end, posix_longest, ms, me, NULL,
                                      NULL, NULL);
}

static bool regex_match_raw_at_caps(const struct pattern *p,
                                    struct regex_thread *th,
                                    const char *line, size_t len,
                                    size_t start, size_t *ms, size_t *me,
                                    size_t *cs, size_t *ce, unsigned *ncaps,
                                    bool posix_longest) {
    if (((!p->code && !p->eng) || !th))
        return false;
    if (p->eng) {
        struct mt_regex_ctx *ectx = regex_thread_eng_ctx(th);
        if (!ectx)
            return false;
        return mt_regex_match_at(p->eng, ectx, line, len, start,
                                 posix_longest, ms, me, cs, ce, ncaps);
    }
    regex_thread_ensure(th);
    if (!th->match_data)
        return false;
    if (posix_longest) {
        regex_thread_ensure_dfa(th);
        int drc = pcre2_dfa_match((pcre2_code *)p->code, (PCRE2_SPTR)line, len,
                                  start, 0,
                                  (pcre2_match_data *)th->match_data,
                                  (pcre2_match_context *)th->match_context,
                                  th->dfa_ws, 4096);
        if (drc >= 1) {
            PCRE2_SIZE *dov = pcre2_get_ovector_pointer(
                (pcre2_match_data *)th->match_data);
            if (dov[0] > len || dov[1] > len || dov[0] > dov[1])
                return false;
            *ms = (size_t)dov[0];
            *me = (size_t)dov[1];
            if (cs && ce && ncaps) {
                for (unsigned i = 0; i < MT_MAX_CAPTURES; i++) {
                    cs[i] = SIZE_MAX;
                    ce[i] = SIZE_MAX;
                }
                cs[0] = *ms;
                ce[0] = *me;
                *ncaps = 1;
            }
            return true;
        }
        if (drc == PCRE2_ERROR_NOMATCH)
            return false;
    }
    int rc = pcre2_match((pcre2_code *)p->code, (PCRE2_SPTR)line, len,
                         start, 0,
                         (pcre2_match_data *)th->match_data,
                         (pcre2_match_context *)th->match_context);
    if (rc < 0)
        return false;
    PCRE2_SIZE *ov = pcre2_get_ovector_pointer(
        (pcre2_match_data *)th->match_data);
    if (ov[0] > len || ov[1] > len || ov[0] > ov[1])
        return false;
    *ms = (size_t)ov[0];
    *me = (size_t)ov[1];
    if (cs && ce && ncaps) {
        unsigned n = 1;
        if (rc > 0)
            n = (unsigned)rc;
        if (n > MT_MAX_CAPTURES)
            n = MT_MAX_CAPTURES;
        for (unsigned i = 0; i < MT_MAX_CAPTURES; i++) {
            cs[i] = SIZE_MAX;
            ce[i] = SIZE_MAX;
        }
        for (unsigned i = 0; i < n; i++) {
            if (ov[2 * i] == PCRE2_UNSET || ov[2 * i + 1] == PCRE2_UNSET)
                continue;
            if (ov[2 * i] <= len && ov[2 * i + 1] <= len) {
                cs[i] = (size_t)ov[2 * i];
                ce[i] = (size_t)ov[2 * i + 1];
            }
        }
        *ncaps = n;
    }
    return true;
}

static bool regex_word_bounded(const struct pattern *p, const char *line,
                               size_t len, size_t s, size_t e) {
    if (s > 0 && fixed_word_before(p, line, s))
        return false;
    if (e < len && fixed_word_after(p, line, len, e))
        return false;
    return true;
}

/* Mimic GNU grep's word matching loop (dfasearch.c).  In particular, the
 * retry length calculation uses the current search start pointer exactly as
 * GNU grep does, since observable -o/color output depends on it. */
static bool regex_match_at(const struct pattern *p, struct regex_thread *th,
                           const char *line, size_t len, size_t start,
                           size_t *ms, size_t *me, bool posix_longest) {
    if (!p->grep_word || !p->eng || p->fixed)
        return regex_match_raw_at(p, th, line, len, start, ms, me,
                                  posix_longest);
    size_t m = 0, e = 0;
    if (!regex_match_raw_at(p, th, line, len, start, &m, &e,
                            posix_longest))
        return false;
    size_t mlen = e - m;
    while (m <= len) {
        if (m + mlen <= len &&
            regex_word_bounded(p, line, len, m, m + mlen)) {
            *ms = m;
            *me = m + mlen;
            return true;
        }
        bool shortened = false;
        if (mlen > 0) {
            mlen--;
            size_t a = 0, b = 0;
            if (m + mlen >= start) {
                size_t limit_end = m + mlen - start;
                if (regex_match_raw_anchored_at(p, th, line, len, m,
                                                limit_end, &a, &b,
                                                posix_longest) &&
                    a == m && b > m) {
                    mlen = b - m;
                    shortened = true;
                }
            }
        }
        if (shortened)
            continue;
        if (m == len)
            break;
        m++;
        size_t a = 0, b = 0;
        if (!regex_match_raw_at(p, th, line, len, m, &a, &b,
                                posix_longest))
            break;
        m = a;
        mlen = b - a;
    }
    return false;
}

static bool regex_match_at_caps(const struct pattern *p,
                                struct regex_thread *th, const char *line,
                                size_t len, size_t start, size_t *ms,
                                size_t *me, size_t *cs, size_t *ce,
                                unsigned *ncaps, bool posix_longest) {
    if (p->grep_word && p->eng && !p->fixed) {
        size_t a = 0, b = 0;
        if (!regex_match_at(p, th, line, len, start, &a, &b,
                            posix_longest))
            return false;
        *ms = a;
        *me = b;
        if (cs && ce && ncaps) {
            for (unsigned i = 0; i < MT_MAX_CAPTURES; i++) {
                cs[i] = SIZE_MAX;
                ce[i] = SIZE_MAX;
            }
            cs[0] = a;
            ce[0] = b;
            *ncaps = 1;
        }
        return true;
    }
    return regex_match_raw_at_caps(p, th, line, len, start, ms, me, cs,
                                   ce, ncaps, posix_longest);
}

bool line_matches_at(struct pattern_set *ps, struct regex_thread *th,
                     const char *line, size_t len, size_t start,
                     size_t *ms, size_t *me) {
    for (size_t i = 0; i < ps->n; i++) {
        struct pattern *p = &ps->pats[i];
        size_t a = 0, b = 0;
        bool ok;
        if (p->fixed)
            ok = fixed_match_at(p, line, len, start, &a, &b);
        else
            ok = regex_match_at(p, th, line, len, start, &a, &b,
                                ps->posix_longest);
        if (ok) {
            if (ms)
                *ms = a;
            if (me)
                *me = b;
            return true;
        }
    }
    return false;
}

bool line_has_match(struct pattern_set *ps, struct regex_thread *th,
                    const char *line, size_t len) {
    if (ps->n == 0)
        return false;
    return line_matches_at(ps, th, line, len, 0, NULL, NULL);
}

bool line_find_next(struct pattern_set *ps, struct regex_thread *th,
                    const char *line, size_t len, size_t start,
                    size_t *ms, size_t *me) {
    if (ps->n == 0 || start > len)
        return false;
    bool found = false;
    size_t best_s = SIZE_MAX, best_e = SIZE_MAX;
    size_t best_pat = SIZE_MAX;
    for (size_t i = 0; i < ps->n; i++) {
        struct pattern *p = &ps->pats[i];
        size_t a = 0, b = 0;
        bool ok;
        if (p->fixed)
            ok = fixed_match_at(p, line, len, start, &a, &b);
        else
            ok = regex_match_at(p, th, line, len, start, &a, &b,
                                ps->posix_longest);
        if (!ok)
            continue;
        bool better = false;
        if (!found || a < best_s) {
            better = true;
        } else if (a == best_s) {
            if (ps->posix_longest) {
                if (b > best_e || (b == best_e && i < best_pat))
                    better = true;
            } else if (b < best_e || (b == best_e && i < best_pat)) {
                better = true;
            }
        }
        if (better) {
            found = true;
            best_s = a;
            best_e = b;
            best_pat = i;
        }
    }
    if (found) {
        *ms = best_s;
        *me = best_e;
    }
    return found;
}

static bool match_pattern_caps(struct pattern *p, struct regex_thread *th,
                               const char *line, size_t len, size_t start,
                               size_t *ms, size_t *me, size_t *cs, size_t *ce,
                               unsigned *ncaps, bool posix_longest) {
    for (unsigned i = 0; i < MT_MAX_CAPTURES; i++) {
        if (cs)
            cs[i] = SIZE_MAX;
        if (ce)
            ce[i] = SIZE_MAX;
    }
    if (ncaps)
        *ncaps = 0;
    bool ok;
    if (p->fixed) {
        ok = fixed_match_at(p, line, len, start, ms, me);
        if (ok) {
            if (cs && ce && ncaps) {
                cs[0] = *ms;
                ce[0] = *me;
                *ncaps = 1;
            }
        }
        return ok;
    }
    return regex_match_at_caps(p, th, line, len, start, ms, me, cs, ce,
                               ncaps, posix_longest);
}

bool line_find_next_caps(struct pattern_set *ps, struct regex_thread *th,
                         const char *line, size_t len, size_t start,
                         size_t *ms, size_t *me, size_t *cs, size_t *ce,
                         unsigned *ncaps, unsigned *pat_idx) {
    if (ps->n == 0 || start > len)
        return false;
    bool found = false;
    size_t best_s = SIZE_MAX, best_e = SIZE_MAX;
    unsigned best_pat = 0;
    size_t best_cs[MT_MAX_CAPTURES], best_ce[MT_MAX_CAPTURES];
    unsigned best_ncaps = 0;
    for (size_t i = 0; i < ps->n; i++) {
        struct pattern *p = &ps->pats[i];
        size_t a = 0, b = 0;
        size_t tcs[MT_MAX_CAPTURES], tce[MT_MAX_CAPTURES];
        unsigned tnc = 0;
        bool ok = match_pattern_caps(p, th, line, len, start, &a, &b, tcs,
                                     tce, &tnc, ps->posix_longest);
        if (!ok)
            continue;
        bool better = false;
        if (!found || a < best_s) {
            better = true;
        } else if (a == best_s) {
            if (ps->posix_longest) {
                if (b > best_e || (b == best_e && i < best_pat))
                    better = true;
            } else if (b < best_e || (b == best_e && i < best_pat)) {
                better = true;
            }
        }
        if (better) {
            found = true;
            best_s = a;
            best_e = b;
            best_pat = (unsigned)i;
            best_ncaps = tnc;
            for (unsigned j = 0; j < MT_MAX_CAPTURES; j++) {
                best_cs[j] = tcs[j];
                best_ce[j] = tce[j];
            }
        }
    }
    if (found) {
        *ms = best_s;
        *me = best_e;
        if (pat_idx)
            *pat_idx = best_pat;
        if (ncaps)
            *ncaps = best_ncaps;
        if (cs && ce) {
            for (unsigned j = 0; j < MT_MAX_CAPTURES; j++) {
                cs[j] = best_cs[j];
                ce[j] = best_ce[j];
            }
        }
    }
    return found;
}

int pattern_group_index(struct pattern_set *ps, unsigned pat_idx,
                        const char *name, size_t nlen) {
    if (pat_idx >= ps->n)
        return -1;
    struct pattern *p = &ps->pats[pat_idx];
    if (p->eng)
        return mt_regex_group_index(p->eng, name, nlen);
    if (!p->code)
        return -1;
    char buf[128];
    if (nlen >= sizeof(buf))
        return -1;
    memcpy(buf, name, nlen);
    buf[nlen] = '\0';
    int n = pcre2_substring_number_from_name((pcre2_code *)p->code,
                                              (PCRE2_SPTR)buf);
    return n >= 0 ? n : -1;
}

void print_pcre2_version(void) {
    char ver[64] = "";
    uint32_t jit = 0;
    pcre2_config(PCRE2_CONFIG_VERSION, ver);
    pcre2_config(PCRE2_CONFIG_JIT, &jit);
    char *sp = strchr(ver, ' ');
    if (sp)
        *sp = '\0';
    printf("PCRE2 %s is available (JIT is %s)\n", ver,
           jit ? "available" : "not available");
}
