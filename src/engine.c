/* Native regex engine for mtgrep.
 *
 * This file provides a self-contained regex front-end (BRE/ERE/Rust subset)
 * and execution back-end (Thompson/Pike VM + a backtracking path for
 * backreferences).  PCRE2 is still used for explicit --pcre2/-P patterns and
 * for --auto-hybrid-regex fallback, but normal grep/ripgrep patterns go here.
 */
#include "mtgrep.h"
#include "mt_regex.h"
#include "glob.h"
#include "engine.h"
#include "unicode_tables.h"
#include <ctype.h>
#include <wctype.h>
#include <locale.h>
#include "mt_gnu_regex.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ENG_SLOTS (2 * MT_MAX_CAPTURES)
#define ENG_INF ((size_t)-1)
#define ENG_MAX_INST 200000

/* ------------------------------------------------------------------ */
/* AST                                                                */
/* ------------------------------------------------------------------ */

enum node_type {
    N_EMPTY,
    N_CHAR,
    N_UCHAR,
    N_ANY,
    N_CLASS,
    N_UCLASS,
    N_BOL,
    N_EOL,
    N_ABS_BOL,
    N_ABS_EOL,
    N_WORD_BOUND,
    N_NOT_WORD_BOUND,
    N_WORD_START,
    N_WORD_END,
    N_LEFT_NOT_WORD,
    N_RIGHT_NOT_WORD,
    N_BACKREF,
    N_GROUP,
    N_CONCAT,
    N_ALT,
    N_REPEAT
};

struct litem {
    char *pat;
    char *pat_ci;
    bool ci_upper;
};

struct ucond {
    int kind; /* 0=ucat, 1=script, 2=word, 3=space, 4=alpha, 5=alnum, 6=literal, 7=range */
    int id;
    uint32_t lo, hi;
    bool neg;
};

struct eng_node {
    int type;
    unsigned char ch;
    uint32_t cp;
    uint64_t bits[4];
    bool negated;
    int ucat;
    int uscript;
    struct ucond *uconds;
    size_t nuconds, capuconds;
    struct litem *litems;
    size_t nlitems, caplitems;
    struct re_pattern_buffer *gnu_re;
    bool greedy;
    bool dotall, multiline;
    size_t min, max;
    int cap;
    int ref;
    char *name;
    struct eng_node *child;
    struct eng_node **kids;
    size_t nkids, capkids;
};

enum eng_op {
    OP_CHAR,
    OP_UCHAR,
    OP_ANY,
    OP_CLASS,
    OP_UCLASS,
    OP_BOL,
    OP_EOL,
    OP_ABS_BOL,
    OP_ABS_EOL,
    OP_WORD_BOUND,
    OP_NOT_WORD_BOUND,
    OP_WORD_START,
    OP_WORD_END,
    OP_LEFT_NOT_WORD,
    OP_RIGHT_NOT_WORD,
    OP_BACKREF,
    OP_SAVE,
    OP_SPLIT,
    OP_JMP,
    OP_MATCH
};

struct eng_inst {
    int op;
    int x, y;
    int slot;
    int ref;
    unsigned char ch;
    uint32_t cp;
    uint64_t bits[4];
    bool negated;
    int ucat;
    int uscript;
    struct ucond *uconds;
    size_t nuconds;
    struct litem *litems;
    size_t nlitems;
    struct re_pattern_buffer *gnu_re;
    bool dotall, multiline;
};

struct mt_regex {
    struct eng_node **nodes;
    size_t nnodes, capnodes;
    struct eng_node *root;
    struct eng_inst *prog;
    size_t ninst, capinst;
    int start_pc;
    int ncap; /* user capture groups, not counting group 0 */
    char *names[MT_MAX_CAPTURES];
    bool ci, multiline, dotall, word_regexp, line_regexp;
    bool crlf;
    bool has_backref;
    bool unicode;
    enum regex_syntax syntax;
    char *pref;
    size_t pref_len;
    bool pref_ci;
    bool nullable_anywhere;
};

static void *eng_xrealloc(void *p, size_t n) {
    void *q = realloc(p, n);
    if (!q && n)
        abort();
    return q;
}

static char *eng_xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = eng_xrealloc(NULL, n);
    memcpy(p, s, n);
    return p;
}

static struct eng_node *eng_node_new(struct mt_regex *re, int type) {
    struct eng_node *n = calloc(1, sizeof(*n));
    if (!n)
        abort();
    n->type = type;
    n->greedy = true;
    n->cap = -1;
    n->ucat = -1;
    n->uscript = -1;
    n->min = 1;
    n->max = 1;
    if (re->nnodes == re->capnodes) {
        re->capnodes = re->capnodes ? re->capnodes * 2 : 64;
        re->nodes = eng_xrealloc(re->nodes,
                                 re->capnodes * sizeof(*re->nodes));
    }
    re->nodes[re->nnodes++] = n;
    return n;
}

static void eng_node_add_ucond(struct eng_node *n, int kind, int id,
                               uint32_t lo, uint32_t hi, bool neg) {
    if (n->nuconds == n->capuconds) {
        n->capuconds = n->capuconds ? n->capuconds * 2 : 4;
        n->uconds = eng_xrealloc(n->uconds,
                                 n->capuconds * sizeof(*n->uconds));
    }
    struct ucond *c = &n->uconds[n->nuconds++];
    c->kind = kind;
    c->id = id;
    c->lo = lo;
    c->hi = hi;
    c->neg = neg;
}

static size_t cp_to_utf8(uint32_t cp, char out[8]);

static char *litem_wrap(const char *raw, size_t len) {
    char *pat = eng_xrealloc(NULL, len + 3);
    pat[0] = '[';
    memcpy(pat + 1, raw, len);
    pat[len + 1] = ']';
    pat[len + 2] = '\0';
    return pat;
}

static void eng_node_add_litem(struct eng_node *n, const char *raw, size_t len) {
    if (n->nlitems == n->caplitems) {
        n->caplitems = n->caplitems ? n->caplitems * 2 : 2;
        n->litems = eng_xrealloc(n->litems,
                                 n->caplitems * sizeof(*n->litems));
    }
    struct litem *li = &n->litems[n->nlitems++];
    li->pat = litem_wrap(raw, len);
    li->pat_ci = NULL;
    li->ci_upper = false;
}

static void eng_node_add_litem_range(struct eng_node *n, const char *raw,
                                     size_t len, uint32_t c1, uint32_t c2) {
    if (n->nlitems == n->caplitems) {
        n->caplitems = n->caplitems ? n->caplitems * 2 : 2;
        n->litems = eng_xrealloc(n->litems,
                                 n->caplitems * sizeof(*n->litems));
    }
    struct litem *li = &n->litems[n->nlitems++];
    li->pat = litem_wrap(raw, len);
    li->pat_ci = NULL;
    li->ci_upper = false;
    /* GNU grep expands ranges under -i by comparing the upper-cased input
     * against the range formed by upper-cased endpoints.  Only do this when
     * the raw range endpoints are plain characters. */
    bool plain = true;
    for (size_t i = 0; i < len; i++) {
        if (raw[i] == '\\' || raw[i] == '[' || raw[i] == ']') {
            plain = false;
            break;
        }
    }
    if (plain) {
        char ubuf[24];
        size_t un = 0;
        ubuf[un++] = '[';
        un += cp_to_utf8((uint32_t)towupper((wint_t)c1), ubuf + un);
        ubuf[un++] = '-';
        un += cp_to_utf8((uint32_t)towupper((wint_t)c2), ubuf + un);
        ubuf[un++] = ']';
        ubuf[un] = '\0';
        li->pat_ci = eng_xrealloc(NULL, un + 1);
        memcpy(li->pat_ci, ubuf, un + 1);
        li->ci_upper = true;
    }
}

static void eng_node_addkid(struct eng_node *n, struct eng_node *kid) {
    if (!kid)
        return;
    if (n->nkids == n->capkids) {
        n->capkids = n->capkids ? n->capkids * 2 : 4;
        n->kids = eng_xrealloc(n->kids, n->capkids * sizeof(*n->kids));
    }
    n->kids[n->nkids++] = kid;
}

static struct eng_node *eng_concat(struct mt_regex *re,
                                   struct eng_node **kids, size_t n) {
    if (n == 0)
        return eng_node_new(re, N_EMPTY);
    if (n == 1)
        return kids[0];
    struct eng_node *c = eng_node_new(re, N_CONCAT);
    for (size_t i = 0; i < n; i++) {
        if (kids[i]->type == N_CONCAT) {
            for (size_t j = 0; j < kids[i]->nkids; j++)
                eng_node_addkid(c, kids[i]->kids[j]);
        } else {
            eng_node_addkid(c, kids[i]);
        }
    }
    return c;
}

static struct eng_node *eng_alt(struct mt_regex *re,
                                struct eng_node **kids, size_t n) {
    if (n == 0)
        return eng_node_new(re, N_EMPTY);
    if (n == 1)
        return kids[0];
    struct eng_node *a = eng_node_new(re, N_ALT);
    for (size_t i = 0; i < n; i++)
        eng_node_addkid(a, kids[i]);
    return a;
}

/* ------------------------------------------------------------------ */
/* Character classes                                                  */
/* ------------------------------------------------------------------ */

static inline void cls_set(uint64_t b[4], unsigned c) {
    c &= 0xffu;
    b[c >> 6] |= (uint64_t)1 << (c & 63u);
}

static inline bool cls_get(const uint64_t b[4], unsigned c) {
    c &= 0xffu;
    return (b[c >> 6] >> (c & 63u)) & 1u;
}

static void cls_range(uint64_t b[4], unsigned lo, unsigned hi) {
    if (lo > hi)
        return;
    for (unsigned c = lo; c <= hi && c <= 255; c++)
        cls_set(b, c);
}

static bool add_posix_class(uint64_t b[4], const char *name, size_t len) {
#define EQ(s) (len == sizeof(s) - 1 && memcmp(name, s, len) == 0)
    if (EQ("alnum")) {
        for (unsigned c = 0; c < 256; c++)
            if (isalnum(c))
                cls_set(b, c);
        return true;
    }
    if (EQ("alpha")) {
        for (unsigned c = 0; c < 256; c++)
            if (isalpha(c))
                cls_set(b, c);
        return true;
    }
    if (EQ("blank")) {
        cls_set(b, ' ');
        cls_set(b, '\t');
        return true;
    }
    if (EQ("cntrl")) {
        cls_range(b, 0, 31);
        cls_set(b, 127);
        return true;
    }
    if (EQ("digit")) {
        cls_range(b, '0', '9');
        return true;
    }
    if (EQ("graph")) {
        cls_range(b, 33, 126);
        return true;
    }
    if (EQ("lower")) {
        cls_range(b, 'a', 'z');
        return true;
    }
    if (EQ("print")) {
        cls_range(b, 32, 126);
        return true;
    }
    if (EQ("punct")) {
        for (unsigned c = 33; c <= 126; c++)
            if (!isalnum(c))
                cls_set(b, c);
        return true;
    }
    if (EQ("space")) {
        for (unsigned c = 0; c < 256; c++)
            if (isspace(c))
                cls_set(b, c);
        return true;
    }
    if (EQ("upper")) {
        cls_range(b, 'A', 'Z');
        return true;
    }
    if (EQ("xdigit")) {
        cls_range(b, '0', '9');
        cls_range(b, 'a', 'f');
        cls_range(b, 'A', 'F');
        return true;
    }
    if (EQ("word")) {
        cls_range(b, '0', '9');
        cls_range(b, 'A', 'Z');
        cls_range(b, 'a', 'z');
        cls_set(b, '_');
        return true;
    }
#undef EQ
    return false;
}

static void cls_add_escape(uint64_t b[4], char e) {
    switch (e) {
    case 'd':
        cls_range(b, '0', '9');
        break;
    case 'D':
        for (unsigned c = 0; c < 256; c++)
            if (!(c >= '0' && c <= '9'))
                cls_set(b, c);
        break;
    case 'w':
        cls_range(b, '0', '9');
        cls_range(b, 'A', 'Z');
        cls_range(b, 'a', 'z');
        cls_set(b, '_');
        break;
    case 'W': {
        uint64_t t[4] = {0};
        cls_range(t, '0', '9');
        cls_range(t, 'A', 'Z');
        cls_range(t, 'a', 'z');
        cls_set(t, '_');
        for (int i = 0; i < 4; i++)
            b[i] |= ~t[i];
        break;
    }
    case 's':
        for (unsigned c = 0; c < 256; c++)
            if (isspace(c))
                cls_set(b, c);
        break;
    case 'S': {
        uint64_t t[4] = {0};
        for (unsigned c = 0; c < 256; c++)
            if (isspace(c))
                cls_set(t, c);
        for (int i = 0; i < 4; i++)
            b[i] |= ~t[i];
        break;
    }
    default:
        break;
    }
}

enum { UPROP_WORD = UCAT_COUNT, UPROP_SPACE, UPROP_ALPHA, UPROP_ALNUM };

#define ENG_INVALID_CP 0xffffffffu
#define ENG_NEVER_CP 0x110000u

static size_t utf8_decode(const char *s, size_t len, size_t pos, uint32_t *out) {
    if (pos >= len) { *out = 0; return 0; }
    const unsigned char *u = (const unsigned char *)s;
    unsigned c = u[pos];
    if (c < 0x80) { *out = c; return 1; }
    size_t n;
    uint32_t cp;
    if ((c & 0xe0) == 0xc0) { n = 2; cp = c & 0x1f; }
    else if ((c & 0xf0) == 0xe0) { n = 3; cp = c & 0x0f; }
    else if ((c & 0xf8) == 0xf0) { n = 4; cp = c & 0x07; }
    else { *out = ENG_INVALID_CP; return 1; }
    if (pos + n > len) { *out = ENG_INVALID_CP; return 1; }
    for (size_t i = 1; i < n; i++) {
        unsigned cc = u[pos + i];
        if ((cc & 0xc0) != 0x80) { *out = ENG_INVALID_CP; return 1; }
        cp = (cp << 6) | (cc & 0x3f);
    }
    if ((n == 2 && cp < 0x80) || (n == 3 && cp < 0x800) ||
        (n == 4 && cp < 0x10000) || cp > 0x10ffff ||
        (cp >= 0xd800 && cp <= 0xdfff)) {
        *out = ENG_INVALID_CP; return 1;
    }
    *out = cp;
    return n;
}

static bool uni_prop_name_lookup(const char *name, size_t len, int *ucat, int *uscript) {
    *ucat = -1; *uscript = -1;
    char norm[64];
    size_t n = 0;
    for (size_t i = 0; i < len && n + 1 < sizeof(norm); i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == '_' || c == '-' || c == ' ' || c == '\t') continue;
        norm[n++] = (char)tolower(c);
    }
    norm[n] = 0;
#define PEQ(s) (n == sizeof(s)-1 && memcmp(norm, s, n) == 0)
    if (PEQ("l") || PEQ("letter")) *ucat = UCAT_L;
    else if (PEQ("lu") || PEQ("uppercaseletter")) *ucat = UCAT_LU;
    else if (PEQ("ll") || PEQ("lowercaseletter")) *ucat = UCAT_LL;
    else if (PEQ("lt") || PEQ("titlecaseletter")) *ucat = UCAT_LT;
    else if (PEQ("lm") || PEQ("modifierletter")) *ucat = UCAT_LM;
    else if (PEQ("lo") || PEQ("otherletter")) *ucat = UCAT_LO;
    else if (PEQ("m") || PEQ("mark")) *ucat = UCAT_M;
    else if (PEQ("mn") || PEQ("nonspacingmark")) *ucat = UCAT_MN;
    else if (PEQ("mc") || PEQ("spacingmark")) *ucat = UCAT_MC;
    else if (PEQ("me") || PEQ("enclosingmark")) *ucat = UCAT_ME;
    else if (PEQ("n") || PEQ("number")) *ucat = UCAT_N;
    else if (PEQ("nd") || PEQ("decimalnumber") || PEQ("digit")) *ucat = UCAT_ND;
    else if (PEQ("nl") || PEQ("letternumber")) *ucat = UCAT_NL;
    else if (PEQ("no") || PEQ("othernumber")) *ucat = UCAT_NO;
    else if (PEQ("p") || PEQ("punctuation")) *ucat = UCAT_P;
    else if (PEQ("pc") || PEQ("connectorpunctuation")) *ucat = UCAT_PC;
    else if (PEQ("pd") || PEQ("dashpunctuation")) *ucat = UCAT_PD;
    else if (PEQ("ps") || PEQ("openpunctuation")) *ucat = UCAT_PS;
    else if (PEQ("pe") || PEQ("closepunctuation")) *ucat = UCAT_PE;
    else if (PEQ("pi") || PEQ("initialpunctuation")) *ucat = UCAT_PI;
    else if (PEQ("pf") || PEQ("finalpunctuation")) *ucat = UCAT_PF;
    else if (PEQ("po") || PEQ("otherpunctuation")) *ucat = UCAT_PO;
    else if (PEQ("s") || PEQ("symbol")) *ucat = UCAT_S;
    else if (PEQ("sm") || PEQ("mathsymbol")) *ucat = UCAT_SM;
    else if (PEQ("sc") || PEQ("currencysymbol")) *ucat = UCAT_SC;
    else if (PEQ("sk") || PEQ("modifiersymbol")) *ucat = UCAT_SK;
    else if (PEQ("so") || PEQ("othersymbol")) *ucat = UCAT_SO;
    else if (PEQ("z") || PEQ("separator")) *ucat = UCAT_Z;
    else if (PEQ("zs") || PEQ("spaceseparator")) *ucat = UCAT_ZS;
    else if (PEQ("zl") || PEQ("lineseparator")) *ucat = UCAT_ZL;
    else if (PEQ("zp") || PEQ("paragraphseparator")) *ucat = UCAT_ZP;
    else if (PEQ("c") || PEQ("other")) *ucat = UCAT_C;
    else if (PEQ("cc") || PEQ("control")) *ucat = UCAT_CC;
    else if (PEQ("cf") || PEQ("format")) *ucat = UCAT_CF;
    else if (PEQ("cs") || PEQ("surrogate")) *ucat = UCAT_CS;
    else if (PEQ("co") || PEQ("privateuse")) *ucat = UCAT_CO;
    else if (PEQ("word")) *ucat = UPROP_WORD;
    else if (PEQ("whitespace")) *ucat = UPROP_SPACE;
    else if (PEQ("alphabetic")) *ucat = UPROP_ALPHA;
    else if (PEQ("alphanumeric")) *ucat = UPROP_ALNUM;
    else if (PEQ("xidstart") || PEQ("xidcontinue")) *ucat = UPROP_WORD;
#undef PEQ
    if (*ucat >= 0) return true;
    int sc = uni_script_lookup(name);
    if (sc >= 0) { *uscript = sc; return true; }
    return false;
}

static bool unicode_prop_match(int ucat, int uscript, uint32_t cp) {
    if (uscript >= 0)
        return uni_script_contains(uscript, cp);
    if (ucat >= 0 && ucat < UCAT_COUNT)
        return uni_cat_contains(ucat, cp);
    if (ucat == UPROP_WORD)
        return uni_word_contains(cp);
    if (ucat == UPROP_SPACE)
        return uni_space_contains(cp);
    if (ucat == UPROP_ALPHA)
        return uni_alpha_contains(cp);
    if (ucat == UPROP_ALNUM)
        return uni_alpha_contains(cp) || uni_cat_contains(UCAT_ND, cp);
    return false;
}

static bool add_property_class(uint64_t b[4], const char *name, size_t len) {
#define PEQ(s) (len == sizeof(s) - 1 && memcmp(name, s, len) == 0)
    if (PEQ("L") || PEQ("Letter") || PEQ("Alphabetic") ||
        PEQ("Lu") || PEQ("Uppercase") || PEQ("Ll") ||
        PEQ("Lowercase") || PEQ("Lt") || PEQ("Lm") || PEQ("Lo"))
        return add_posix_class(b, "alpha", 5);
    if (PEQ("N") || PEQ("Number") || PEQ("Nd") || PEQ("Digit"))
        return add_posix_class(b, "digit", 5);
    if (PEQ("Z") || PEQ("Separator") || PEQ("White_Space") ||
        PEQ("Whitespace") || PEQ("Space") || PEQ("Zs"))
        return add_posix_class(b, "space", 5);
    if (PEQ("P") || PEQ("Punctuation"))
        return add_posix_class(b, "punct", 5);
    if (PEQ("XID_Continue") || PEQ("XID_Start") || PEQ("Alphanumeric"))
        return add_posix_class(b, "alnum", 5);
#undef PEQ
    return false;
}

static bool node_nullable_anywhere(const struct eng_node *n) {
    if (!n)
        return true;
    switch (n->type) {
    case N_EMPTY:
        return true;
    case N_GROUP:
        return node_nullable_anywhere(n->child);
    case N_CONCAT:
        for (size_t i = 0; i < n->nkids; i++)
            if (!node_nullable_anywhere(n->kids[i]))
                return false;
        return true;
    case N_ALT:
        for (size_t i = 0; i < n->nkids; i++)
            if (node_nullable_anywhere(n->kids[i]))
                return true;
        return false;
    case N_REPEAT:
        return n->min == 0 || node_nullable_anywhere(n->child);
    default:
        return false;
    }
}

/* ------------------------------------------------------------------ */
/* Parser                                                             */
/* ------------------------------------------------------------------ */

struct parser {
    struct mt_regex *re;
    const char *pat;
    size_t len, pos;
    enum regex_syntax syn;
    bool ci, multiline, dotall;
    bool unicode;
    char *err;
};

static void perr(struct parser *p, const char *fmt, ...) {
    if (p->err)
        return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    char out[384];
    snprintf(out, sizeof(out), "at offset %zu: %s", p->pos, buf);
    p->err = eng_xstrdup(out);
}

static bool add_posix_class_node(struct parser *p, struct eng_node *cls,
                                 const char *name, size_t len, bool negc) {
#define PC(s) (len == sizeof(s) - 1 && memcmp(name, s, len) == 0)
    if (p->unicode && p->syn != MT_SYN_RUST) {
        int kind = -1;
        if (PC("word"))
            return false;
        if (PC("alpha"))
            kind = 20;
        else if (PC("alnum"))
            kind = 21;
        else if (PC("lower"))
            kind = 22;
        else if (PC("upper"))
            kind = 23;
        else if (PC("blank"))
            kind = 24;
        else if (PC("cntrl"))
            kind = 25;
        else if (PC("digit"))
            kind = 26;
        else if (PC("graph"))
            kind = 27;
        else if (PC("print"))
            kind = 28;
        else if (PC("punct"))
            kind = 29;
        else if (PC("space"))
            kind = 30;
        else if (PC("xdigit"))
            kind = 31;
        else
            return false;
        eng_node_add_ucond(cls, kind, 0, 0, 0, negc);
        return true;
    }
    if (PC("word") && p->syn != MT_SYN_RUST)
        return false;
    uint64_t tb[4] = {0};
    if (!add_posix_class(tb, name, len))
        return false;
    if (negc) {
        for (int i = 0; i < 4; i++)
            tb[i] = ~tb[i];
    }
    for (int i = 0; i < 4; i++)
        cls->bits[i] |= tb[i];
    return true;
#undef PC
}

static bool at_end(struct parser *p) { return p->pos >= p->len; }
static unsigned char peek(struct parser *p) {
    return at_end(p) ? 0 : (unsigned char)p->pat[p->pos];
}

static bool branch_ends_at(struct parser *p, size_t idx) {
    if (idx >= p->len)
        return true;
    if (p->syn == MT_SYN_BRE) {
        if (p->pat[idx] == '\\' && idx + 1 < p->len &&
            (p->pat[idx + 1] == ')' || p->pat[idx + 1] == '|'))
            return true;
        return false;
    }
    return p->pat[idx] == ')' || p->pat[idx] == '|';
}

static bool bre_escaped_op(const struct parser *p, char op) {
    return p->pos + 1 < p->len && p->pat[p->pos] == '\\' &&
           p->pat[p->pos + 1] == op;
}

static bool at_alt(struct parser *p) {
    if (at_end(p))
        return false;
    if (p->syn == MT_SYN_BRE)
        return bre_escaped_op(p, '|');
    return p->pat[p->pos] == '|';
}

static bool at_close(struct parser *p) {
    if (at_end(p))
        return false;
    if (p->syn == MT_SYN_BRE)
        return bre_escaped_op(p, ')');
    return p->pat[p->pos] == ')';
}

static void consume_alt(struct parser *p) {
    if (p->syn == MT_SYN_BRE)
        p->pos += 2;
    else
        p->pos++;
}

static void consume_close(struct parser *p) {
    if (p->syn == MT_SYN_BRE)
        p->pos += 2;
    else
        p->pos++;
}

static int add_group(struct parser *p, const char *name, size_t nlen) {
    if (p->re->ncap + 1 >= MT_MAX_CAPTURES) {
        perr(p, "too many capture groups");
        return -1;
    }
    int idx = ++p->re->ncap;
    if (name && nlen) {
        char *cp = eng_xrealloc(NULL, nlen + 1);
        memcpy(cp, name, nlen);
        cp[nlen] = '\0';
        free(p->re->names[idx]);
        p->re->names[idx] = cp;
    }
    return idx;
}

static struct eng_node *parse_alt(struct parser *p);

static int hexval(int c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static struct eng_node *char_node(struct mt_regex *re, unsigned char c) {
    struct eng_node *n = eng_node_new(re, N_CHAR);
    n->ch = c;
    return n;
}

static struct eng_node *append_utf8(struct parser *p, uint32_t cp) {
    struct mt_regex *re = p->re;
    if (p->unicode && cp >= 0x80) {
        struct eng_node *n = eng_node_new(re, N_UCHAR);
        n->cp = cp;
        return n;
    }
    unsigned char u[4];
    size_t n = 0;
    if (cp <= 0x7f) {
        u[n++] = (unsigned char)cp;
    } else if (cp <= 0x7ff) {
        u[n++] = (unsigned char)(0xc0 | (cp >> 6));
        u[n++] = (unsigned char)(0x80 | (cp & 0x3f));
    } else if (cp <= 0xffff) {
        u[n++] = (unsigned char)(0xe0 | (cp >> 12));
        u[n++] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
        u[n++] = (unsigned char)(0x80 | (cp & 0x3f));
    } else {
        u[n++] = (unsigned char)(0xf0 | (cp >> 18));
        u[n++] = (unsigned char)(0x80 | ((cp >> 12) & 0x3f));
        u[n++] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
        u[n++] = (unsigned char)(0x80 | (cp & 0x3f));
    }
    struct eng_node *kids[4];
    for (size_t i = 0; i < n; i++)
        kids[i] = char_node(re, u[i]);
    return eng_concat(re, kids, n);
}

static struct eng_node *class_escape_node(struct parser *p, char e) {
    if (p->syn == MT_SYN_RUST &&
        (e == 'd' || e == 'D' || e == 'w' || e == 'W' || e == 's' ||
         e == 'S')) {
        struct eng_node *n = eng_node_new(p->re, N_UCLASS);
        switch (e) {
        case 'd': n->ucat = UCAT_ND; break;
        case 'D': n->ucat = UCAT_ND; n->negated = true; break;
        case 'w': n->ucat = UPROP_WORD; break;
        case 'W': n->ucat = UPROP_WORD; n->negated = true; break;
        case 's': n->ucat = UPROP_SPACE; break;
        case 'S': n->ucat = UPROP_SPACE; n->negated = true; break;
        }
        return n;
    }
    if (p->syn != MT_SYN_RUST && p->unicode &&
        (e == 'w' || e == 'W' || e == 's' || e == 'S')) {
        bool neg = (e == 'W' || e == 'S');
        int kind = (e == 'w' || e == 'W') ? 32 : 30;
        struct eng_node *n = eng_node_new(p->re, N_CLASS);
        eng_node_add_ucond(n, kind, 0, 0, 0, neg);
        return n;
    }
    if (e == 'd' || e == 'D' || e == 'w' || e == 'W' || e == 's' ||
        e == 'S') {
        struct eng_node *n = eng_node_new(p->re, N_CLASS);
        cls_add_escape(n->bits, e);
        return n;
    }
    if ((e == 'p' || e == 'P') && p->pos < p->len) {
        if (p->syn != MT_SYN_RUST)
            return NULL;
        bool neg = (e == 'P');
        char name[64];
        size_t nl = 0;
        if (p->pat[p->pos] == '{') {
            p->pos++;
            while (p->pos < p->len && p->pat[p->pos] != '}') {
                if (nl + 1 < sizeof(name))
                    name[nl++] = p->pat[p->pos];
                p->pos++;
            }
            if (p->pos >= p->len || p->pat[p->pos] != '}') {
                perr(p, "unterminated Unicode property");
                return NULL;
            }
            p->pos++;
        } else {
            name[nl++] = p->pat[p->pos++];
        }
        if (nl > 0 && name[0] == '^') {
            neg = !neg;
            memmove(name, name + 1, nl - 1);
            nl--;
        }
        int ucat = -1, uscript = -1;
        if (!uni_prop_name_lookup(name, nl, &ucat, &uscript)) {
            perr(p, "unsupported Unicode property");
            return NULL;
        }
        struct eng_node *n = eng_node_new(p->re, N_UCLASS);
        n->ucat = ucat;
        n->uscript = uscript;
        n->negated = neg;
        return n;
    }
    return NULL;
}

static struct eng_node *parse_escape_out(struct parser *p) {
    /* p->pos points at '\\' */
    p->pos++;
    if (at_end(p)) {
        perr(p, "trailing backslash");
        return NULL;
    }
    char e = p->pat[p->pos++];
    switch (e) {
    case 'n':
        return char_node(p->re, '\n');
    case 't':
        return char_node(p->re, '\t');
    case 'r':
        return char_node(p->re, '\r');
    case 'f':
        return char_node(p->re, '\f');
    case 'v':
        return char_node(p->re, '\v');
    case 'a':
        return char_node(p->re, '\a');
    case 'e':
        return char_node(p->re, 27);
    case 'b':
        return eng_node_new(p->re, N_WORD_BOUND);
    case 'B':
        return eng_node_new(p->re, N_NOT_WORD_BOUND);
    case '<':
        if (p->syn == MT_SYN_BRE || p->syn == MT_SYN_ERE)
            return eng_node_new(p->re, N_WORD_START);
        return char_node(p->re, '<');
    case '>':
        if (p->syn == MT_SYN_BRE || p->syn == MT_SYN_ERE)
            return eng_node_new(p->re, N_WORD_END);
        return char_node(p->re, '>');
    case 'A':
        return eng_node_new(p->re, N_ABS_BOL);
    case 'z':
    case 'Z':
        return eng_node_new(p->re, N_ABS_EOL);
    case 'd':
    case 'D':
        if (p->syn != MT_SYN_RUST)
            return char_node(p->re, (unsigned char)e);
        return class_escape_node(p, e);
    case 'w':
    case 'W':
    case 's':
    case 'S':
        return class_escape_node(p, e);
    case 'p':
    case 'P': {
        if (p->syn != MT_SYN_RUST)
            return char_node(p->re, (unsigned char)e);
        struct eng_node *n = class_escape_node(p, e);
        if (!n)
            perr(p, "invalid Unicode property");
        return n;
    }
    case 'x': {
        if (p->syn != MT_SYN_RUST)
            return char_node(p->re, 'x');
        if (p->pos < p->len && p->pat[p->pos] == '{') {
            p->pos++;
            uint32_t cp = 0;
            int nd = 0;
            while (p->pos < p->len && p->pat[p->pos] != '}') {
                int h = hexval((unsigned char)p->pat[p->pos++]);
                if (h < 0) {
                    perr(p, "invalid hex escape");
                    return NULL;
                }
                cp = cp * 16 + (uint32_t)h;
                nd++;
                if (cp > 0x10ffff) {
                    perr(p, "code point out of range");
                    return NULL;
                }
            }
            if (p->pos >= p->len || p->pat[p->pos] != '}' || !nd) {
                perr(p, "invalid hex escape");
                return NULL;
            }
            p->pos++;
            return append_utf8(p, cp);
        }
        if (p->pos + 2 > p->len) {
            perr(p, "incomplete hex escape");
            return NULL;
        }
        int h1 = hexval((unsigned char)p->pat[p->pos]);
        int h2 = hexval((unsigned char)p->pat[p->pos + 1]);
        if (h1 < 0 || h2 < 0) {
            perr(p, "invalid hex escape");
            return NULL;
        }
        p->pos += 2;
        return char_node(p->re, (unsigned char)((h1 << 4) | h2));
    }
    case 'u': {
        if (p->syn != MT_SYN_RUST)
            return char_node(p->re, 'u');
        if (p->pos < p->len && p->pat[p->pos] == '{') {
            p->pos++;
        }
        uint32_t cp = 0;
        int nd = 0;
        while (p->pos < p->len) {
            char c = p->pat[p->pos];
            if (c == '}' || c == '\\') {
                if (c == '}')
                    p->pos++;
                else
                    p->pos++;
                break;
            }
            int h = hexval((unsigned char)c);
            if (h < 0)
                break;
            p->pos++;
            cp = cp * 16 + (uint32_t)h;
            nd++;
        }
        if (!nd || cp > 0x10ffff) {
            perr(p, "invalid Unicode escape");
            return NULL;
        }
        return append_utf8(p, cp);
    }
    case '0': {
        unsigned v = 0;
        int nd = 0;
        while (nd < 2 && p->pos < p->len &&
               p->pat[p->pos] >= '0' && p->pat[p->pos] <= '7') {
            v = v * 8 + (unsigned)(p->pat[p->pos++] - '0');
            nd++;
        }
        return char_node(p->re, (unsigned char)v);
    }
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9': {
        if (p->syn == MT_SYN_RUST) {
            perr(p, "backreferences are not supported without --pcre2");
            return NULL;
        }
        int ref = e - '0';
        /* GNU grep supports multi-digit backrefs in BRE/ERE as long as the
         * group exists; consume digits only if the resulting number is still
         * plausible.  Keep single-digit for simplicity and predictability. */
        struct eng_node *n = eng_node_new(p->re, N_BACKREF);
        n->ref = ref;
        p->re->has_backref = true;
        return n;
    }
    default:
        if (p->syn == MT_SYN_RUST && e >= '1' && e <= '9') {
            perr(p, "backreferences are not supported without --pcre2");
            return NULL;
        }
        return char_node(p->re, (unsigned char)e);
    }
}

static size_t cp_to_utf8(uint32_t cp, char out[8]) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xc0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3f));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xe0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        out[2] = (char)(0x80 | (cp & 0x3f));
        return 3;
    }
    out[0] = (char)(0xf0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
    out[3] = (char)(0x80 | (cp & 0x3f));
    return 4;
}

static int locale_collate_cp(uint32_t a, uint32_t b) {
    char ab[8], bb[8];
    size_t an = cp_to_utf8(a, ab);
    size_t bn = cp_to_utf8(b, bb);
    ab[an] = '\0';
    bb[bn] = '\0';
    return strcoll(ab, bb);
}

static bool litem_match_cp(const struct litem *li, uint32_t cp, bool ci) {
    char buf[8];
    uint32_t test = cp;
    const char *pat = li->pat;
    if (ci && li->ci_upper && li->pat_ci) {
        test = (uint32_t)towupper((wint_t)cp);
        pat = li->pat_ci;
    }
    size_t n = cp_to_utf8(test, buf);
    buf[n] = '\0';
    return glob_match_raw(pat, buf, ci, false);
}

static void parse_class_char(struct parser *p, uint32_t *out,
                             bool *is_cls, struct eng_node *cls, bool *ok) {
    *ok = true;
    *is_cls = false;
    if (at_end(p)) {
        perr(p, "unterminated bracket expression");
        *ok = false;
        return;
    }
    if (p->pat[p->pos] == '\\' && p->syn != MT_SYN_RUST) {
        /* GNU grep treats backslash inside bracket expressions as an
         * ordinary character (POSIX BRE/ERE semantics). */
        *out = (unsigned char)p->pat[p->pos++];
        return;
    }
    if (p->pat[p->pos] == '\\') {
        p->pos++;
        if (at_end(p)) {
            perr(p, "trailing backslash in bracket expression");
            *ok = false;
            return;
        }
        char e = p->pat[p->pos++];
        switch (e) {
        case 'n':
            *out = '\n';
            return;
        case 't':
            *out = '\t';
            return;
        case 'r':
            *out = '\r';
            return;
        case 'f':
            *out = '\f';
            return;
        case 'v':
            *out = '\v';
            return;
        case 'a':
            *out = '\a';
            return;
        case 'd':
        case 'D':
        case 'w':
        case 'W':
        case 's':
        case 'S':
            if (p->syn == MT_SYN_RUST) {
                bool neg = (e == 'D' || e == 'W' || e == 'S');
                int kind = (e == 'd' || e == 'D') ? 0 :
                           (e == 'w' || e == 'W') ? 2 : 3;
                int id = (e == 'd' || e == 'D') ? UCAT_ND : 0;
                eng_node_add_ucond(cls, kind, id, 0, 0, neg);
            } else {
                cls_add_escape(cls->bits, e);
            }
            *is_cls = true;
            return;
        case 'x': {
            if (p->pos < p->len && p->pat[p->pos] == '{') {
                p->pos++;
                uint32_t cp = 0;
                int nd = 0;
                while (p->pos < p->len && p->pat[p->pos] != '}') {
                    int h = hexval((unsigned char)p->pat[p->pos++]);
                    if (h < 0) {
                        perr(p, "invalid hex escape");
                        *ok = false;
                        return;
                    }
                    cp = cp * 16 + (uint32_t)h;
                    nd++;
                }
                if (p->pos >= p->len || p->pat[p->pos] != '}' || !nd) {
                    perr(p, "invalid hex escape");
                    *ok = false;
                    return;
                }
                p->pos++;
                if (p->syn == MT_SYN_RUST && cp > 255) {
                    eng_node_add_ucond(cls, 6, 0, cp, cp, false);
                    *is_cls = true;
                    return;
                }
                *out = (unsigned)cp;
                return;
            }
            if (p->pos + 2 > p->len) {
                perr(p, "incomplete hex escape");
                *ok = false;
                return;
            }
            int h1 = hexval((unsigned char)p->pat[p->pos]);
            int h2 = hexval((unsigned char)p->pat[p->pos + 1]);
            if (h1 < 0 || h2 < 0) {
                perr(p, "invalid hex escape");
                *ok = false;
                return;
            }
            p->pos += 2;
            *out = (unsigned)((h1 << 4) | h2);
            return;
        }
        case 'p':
        case 'P': {
            bool neg = (e == 'P');
            char name[64];
            size_t nl = 0;
            if (p->pos < p->len && p->pat[p->pos] == '{') {
                p->pos++;
                while (p->pos < p->len && p->pat[p->pos] != '}') {
                    if (nl + 1 < sizeof(name))
                        name[nl++] = p->pat[p->pos];
                    p->pos++;
                }
                if (p->pos >= p->len || p->pat[p->pos] != '}') {
                    perr(p, "unterminated Unicode property");
                    *ok = false;
                    return;
                }
                p->pos++;
            } else if (p->pos < p->len) {
                name[nl++] = p->pat[p->pos++];
            }
            if (nl > 0 && name[0] == '^') {
                neg = !neg;
                memmove(name, name + 1, nl);
                nl--;
            }
            if (p->syn == MT_SYN_RUST) {
                int ucat = -1, uscript = -1;
                if (!uni_prop_name_lookup(name, nl, &ucat, &uscript)) {
                    perr(p, "unsupported Unicode property");
                    *ok = false;
                    return;
                }
                if (uscript >= 0)
                    eng_node_add_ucond(cls, 1, uscript, 0, 0, neg);
                else
                    eng_node_add_ucond(cls, 0, ucat, 0, 0, neg);
                *is_cls = true;
                return;
            }
            uint64_t tb[4] = {0};
            if (!add_property_class(tb, name, nl)) {
                perr(p, "unsupported Unicode property");
                *ok = false;
                return;
            }
            if (neg) {
                for (int i = 0; i < 4; i++)
                    tb[i] = ~tb[i];
            }
            for (int i = 0; i < 4; i++)
                cls->bits[i] |= tb[i];
            *is_cls = true;
            return;
        }
        default:
            *out = (unsigned char)e;
            return;
        }
    }
    if (p->unicode && (unsigned char)p->pat[p->pos] >= 0x80) {
        uint32_t cp = 0;
        size_t cl = utf8_decode(p->pat, p->len, p->pos, &cp);
        p->pos += cl;
        if (cl > 1) {
            *out = cp;
            return;
        }
        /* Invalid pattern byte never matches in a UTF-8 locale. */
        *out = ENG_NEVER_CP;
        *is_cls = true;
        return;
    }
    *out = (unsigned char)p->pat[p->pos++];
}

static struct eng_node *parse_bracket(struct parser *p);

static void materialize_class(const struct eng_node *sub, uint64_t out[4]) {
    memcpy(out, sub->bits, sizeof(sub->bits));
    if (sub->negated) {
        for (int i = 0; i < 4; i++)
            out[i] = ~out[i];
    }
}

static bool rust_class_op(struct parser *p, char *op) {
    if (p->syn != MT_SYN_RUST || p->pos + 1 >= p->len)
        return false;
    char a = p->pat[p->pos], b = p->pat[p->pos + 1];
    if ((a == '&' && b == '&') || (a == '-' && b == '-') ||
        (a == '~' && b == '~')) {
        *op = a;
        p->pos += 2;
        return true;
    }
    return false;
}

/* Parse one class item (and optional range) into bits.  Stops before a
 * Rust class set operator or closing ']'. */
static bool parse_class_items_into(struct parser *p, struct eng_node *cls) {
    bool first = true;
    while (!at_end(p)) {
        if (p->pat[p->pos] == ']' && !first)
            break;
        first = false;
        char op;
        if (rust_class_op(p, &op)) {
            /* Give the operator back so the caller can handle it; this helper
             * is only used for a simple right-hand operand segment. */
            p->pos -= 2;
            break;
        }
        if (p->pat[p->pos] == '[' && p->pos + 1 < p->len &&
            (p->pat[p->pos + 1] == ':' || p->pat[p->pos + 1] == '.' ||
             p->pat[p->pos + 1] == '=')) {
            size_t sym_start = p->pos;
            char kind = p->pat[p->pos + 1];
            p->pos += 2;
            size_t st = p->pos;
            while (p->pos + 1 < p->len &&
                   !(p->pat[p->pos] == kind &&
                     p->pat[p->pos + 1] == ']'))
                p->pos++;
            if (p->pos + 1 >= p->len) {
                perr(p, "unterminated bracket class");
                return false;
            }
            size_t clen = p->pos - st;
            p->pos += 2;
            if (kind == ':') {
                bool negc = clen > 0 && p->pat[st] == '^';
                const char *nm = p->pat + st + (negc ? 1 : 0);
                size_t nl = clen - (negc ? 1 : 0);
                if (!add_posix_class_node(p, cls, nm, nl, negc)) {
                    perr(p, "unknown character class");
                    return false;
                }
            } else {
                if (p->syn != MT_SYN_RUST && p->unicode)
                    eng_node_add_litem(cls, p->pat + sym_start,
                                       p->pos - sym_start);
                for (size_t i = 0; i < clen; i++)
                    cls_set(cls->bits, (unsigned char)p->pat[st + i]);
            }
            continue;
        }
        if (p->syn == MT_SYN_RUST && p->pat[p->pos] == '[') {
            p->pos++;
            struct eng_node *sub = parse_bracket(p);
            if (!sub)
                return false;
            uint64_t sb[4];
            materialize_class(sub, sb);
            for (int i = 0; i < 4; i++)
                cls->bits[i] |= sb[i];
            continue;
        }
        uint32_t c1 = 0;
        bool is_cls = false;
        bool ok = false;
        size_t range_start = p->pos;
        parse_class_char(p, &c1, &is_cls, cls, &ok);
        if (!ok)
            return false;
        if (is_cls)
            continue;
        bool is_range = false;
        if (p->pos < p->len && p->pat[p->pos] == '-' &&
            p->pos + 1 < p->len && p->pat[p->pos + 1] != ']') {
            if (!(p->syn == MT_SYN_RUST && p->pos + 1 < p->len &&
                  p->pat[p->pos + 1] == '-'))
                is_range = true;
        }
        if (is_range) {
            p->pos++;
            uint32_t c2 = 0;
            bool is_cls2 = false;
            bool ok2 = false;
            parse_class_char(p, &c2, &is_cls2, cls, &ok2);
            if (!ok2)
                return false;
            if (is_cls2) {
                cls_set(cls->bits, (unsigned)c1);
                cls_set(cls->bits, '-');
                continue;
            }
            if (p->syn != MT_SYN_RUST && p->unicode) {
                if (mt_locale_collate_has_no_rules() &&
                    (c1 >= 0x80 || c2 >= 0x80)) {
                    perr(p, "Invalid collation character");
                    return false;
                }
                if (locale_collate_cp(c1, c2) > 0) {
                    perr(p, "Invalid range end");
                    return false;
                }
                eng_node_add_litem_range(cls, p->pat + range_start,
                                          p->pos - range_start, c1, c2);
            } else {
                if (p->unicode && (c1 >= 0x80 || c2 >= 0x80)) {
                    perr(p, "Invalid collation character");
                    return false;
                }
                if (c1 > c2) {
                    perr(p, "Invalid range end");
                    return false;
                }
                if (p->syn == MT_SYN_RUST && p->unicode &&
                    (c1 >= 0x80 || c2 >= 0x80)) {
                    eng_node_add_ucond(cls, 7, 0, c1, c2, false);
                } else {
                    cls_range(cls->bits, c1, c2);
                }
            }
        } else if (c1 >= 0x80) {
            eng_node_add_ucond(cls, 6, 0, c1, c1, false);
        } else {
            cls_set(cls->bits, (unsigned)c1);
        }
    }
    return true;
}

static struct eng_node *parse_bracket(struct parser *p) {
    /* '[' already consumed */
    size_t raw_start = p->pos - 1;
    struct eng_node *n = eng_node_new(p->re, N_CLASS);
    if (!at_end(p) && p->pat[p->pos] == '^') {
        n->negated = true;
        p->pos++;
    }
    bool first = true;
    bool closed = false;
    while (!at_end(p)) {
        if (p->pat[p->pos] == ']' && !first) {
            p->pos++;
            closed = true;
            break;
        }
        first = false;
        char op;
        if (rust_class_op(p, &op)) {
            uint64_t rb[4] = {0};
            if (p->pos < p->len && p->pat[p->pos] == '[') {
                p->pos++;
                struct eng_node *sub = parse_bracket(p);
                if (!sub)
                    return NULL;
                materialize_class(sub, rb);
            } else {
                struct eng_node *tmp = eng_node_new(p->re, N_CLASS);
                if (!parse_class_items_into(p, tmp))
                    return NULL;
                memcpy(rb, tmp->bits, sizeof(rb));
            }
            if (op == '&') {
                for (int i = 0; i < 4; i++)
                    n->bits[i] &= rb[i];
            } else if (op == '-') {
                for (int i = 0; i < 4; i++)
                    n->bits[i] &= ~rb[i];
            } else {
                for (int i = 0; i < 4; i++)
                    n->bits[i] ^= rb[i];
            }
            continue;
        }
        if (p->pat[p->pos] == '[' && p->pos + 1 < p->len &&
            (p->pat[p->pos + 1] == ':' || p->pat[p->pos + 1] == '.' ||
             p->pat[p->pos + 1] == '=')) {
            size_t sym_start = p->pos;
            char kind = p->pat[p->pos + 1];
            p->pos += 2;
            size_t start = p->pos;
            while (p->pos + 1 < p->len &&
                   !(p->pat[p->pos] == kind &&
                     p->pat[p->pos + 1] == ']'))
                p->pos++;
            if (p->pos + 1 >= p->len) {
                perr(p, "unterminated bracket class");
                return NULL;
            }
            size_t clen = p->pos - start;
            p->pos += 2;
            if (kind == ':') {
                bool negc = clen > 0 && p->pat[start] == '^';
                const char *nm = p->pat + start + (negc ? 1 : 0);
                size_t nl = clen - (negc ? 1 : 0);
                if (!add_posix_class_node(p, n, nm, nl, negc)) {
                    perr(p, "unknown character class");
                    return NULL;
                }
            } else {
                if (p->syn != MT_SYN_RUST && p->unicode)
                    eng_node_add_litem(n, p->pat + sym_start,
                                       p->pos - sym_start);
                /* Collating/equivalence symbols: decode UTF-8 in locale mode. */
                size_t i = 0;
                while (i < clen) {
                    uint32_t cp = 0;
                    size_t cl = 1;
                    if (p->unicode && (unsigned char)p->pat[start + i] >= 0x80)
                        cl = utf8_decode(p->pat + start, clen, i, &cp);
                    else
                        cp = (unsigned char)p->pat[start + i];
                    if (cp >= 0x80)
                        eng_node_add_ucond(n, 6, 0, cp, cp, false);
                    else
                        cls_set(n->bits, cp);
                    i += cl;
                }
            }
            continue;
        }
        if (p->syn == MT_SYN_RUST && p->pat[p->pos] == '[') {
            p->pos++;
            struct eng_node *sub = parse_bracket(p);
            if (!sub)
                return NULL;
            uint64_t sb[4];
            materialize_class(sub, sb);
            for (int i = 0; i < 4; i++)
                n->bits[i] |= sb[i];
            continue;
        }
        uint32_t c1 = 0;
        bool is_cls = false;
        bool ok = false;
        parse_class_char(p, &c1, &is_cls, n, &ok);
        if (!ok)
            return NULL;
        if (is_cls)
            continue;
        bool is_range = false;
        if (p->pos < p->len && p->pat[p->pos] == '-' &&
            p->pos + 1 < p->len && p->pat[p->pos + 1] != ']') {
            if (!(p->syn == MT_SYN_RUST && p->pos + 1 < p->len &&
                  p->pat[p->pos + 1] == '-'))
                is_range = true;
        }
        if (is_range) {
            p->pos++;
            uint32_t c2 = 0;
            bool is_cls2 = false;
            bool ok2 = false;
            parse_class_char(p, &c2, &is_cls2, n, &ok2);
            if (!ok2)
                return NULL;
            if (is_cls2) {
                /* e.g. [a-\d] is invalid; treat '-' literally. */
                cls_set(n->bits, (unsigned)c1);
                cls_set(n->bits, '-');
                continue;
            }
            if (p->syn != MT_SYN_RUST) {
                /* GNU regex API validates and matches locale bracket ranges. */
                if (!p->unicode && c1 <= 0xff && c2 <= 0xff && c1 <= c2)
                    cls_range(n->bits, c1, c2);
            } else {
                if (c1 > c2) {
                    perr(p, "Invalid range end");
                    return NULL;
                }
                if (p->unicode && (c1 >= 0x80 || c2 >= 0x80))
                    eng_node_add_ucond(n, 7, 0, c1, c2, false);
                else
                    cls_range(n->bits, c1, c2);
            }
        } else if (c1 >= 0x80) {
            eng_node_add_ucond(n, 6, 0, c1, c1, false);
        } else {
            cls_set(n->bits, (unsigned)c1);
        }
    }
    if (!closed) {
        perr(p, "unterminated bracket expression");
        return NULL;
    }
    if (p->syn != MT_SYN_RUST) {
        struct re_pattern_buffer *b = calloc(1, sizeof(*b));
        if (!b)
            abort();
        re_syntax_options = RE_SYNTAX_GREP | (p->ci ? RE_ICASE : 0);
        const char *err = re_compile_pattern(p->pat + raw_start,
                                             p->pos - raw_start, b);
        if (err) {
            perr(p, "%s", err);
            free(b);
            return NULL;
        }
        n->gnu_re = b;
    }
    return n;
}

static struct eng_node *parse_group(struct parser *p, bool bre_escaped,
                                    bool *quantifiable);

static struct eng_node *parse_rust_group(struct parser *p,
                                         bool *quantifiable) {
    /* '(' already consumed */
    int cap = -1;
    if (!at_end(p) && p->pat[p->pos] == '?') {
        p->pos++;
        if (at_end(p)) {
            perr(p, "unterminated group");
            return NULL;
        }
        char k = p->pat[p->pos];
        if (k == ':') {
            p->pos++;
        } else if (k == 'P' && p->pos + 1 < p->len &&
                   p->pat[p->pos + 1] == '<') {
            p->pos += 2;
            size_t ns = p->pos;
            while (p->pos < p->len && p->pat[p->pos] != '>')
                p->pos++;
            if (p->pos >= p->len) {
                perr(p, "unterminated group name");
                return NULL;
            }
            size_t nl = p->pos - ns;
            p->pos++;
            if (!nl) {
                perr(p, "empty group name");
                return NULL;
            }
            cap = add_group(p, p->pat + ns, nl);
            if (cap < 0)
                return NULL;
        } else if (k == '<' && p->pos + 1 < p->len &&
                   p->pat[p->pos + 1] != '=' &&
                   p->pat[p->pos + 1] != '!') {
            p->pos++;
            size_t ns = p->pos;
            while (p->pos < p->len && p->pat[p->pos] != '>')
                p->pos++;
            if (p->pos >= p->len) {
                perr(p, "unterminated group name");
                return NULL;
            }
            size_t nl = p->pos - ns;
            p->pos++;
            if (!nl) {
                perr(p, "empty group name");
                return NULL;
            }
            cap = add_group(p, p->pat + ns, nl);
            if (cap < 0)
                return NULL;
        } else if (k == 'i' || k == 'm' || k == 's' || k == 'x' ||
                   k == 'U' || k == 'u' || k == '-') {
            /* Inline flags, including scoped `(?s:...)` and negative flags. */
            bool neg = false;
            bool old_ci = p->ci, old_ml = p->multiline, old_dot = p->dotall;
            bool scoped = false;
            while (p->pos < p->len) {
                char f = p->pat[p->pos];
                if (f == '-') {
                    neg = true;
                    p->pos++;
                    continue;
                }
                if (f == ')' || f == ':')
                    break;
                switch (f) {
                case 'i':
                    p->ci = !neg && p->re->ci ? true : (neg ? false : p->ci);
                    if (neg) p->ci = false;
                    else { p->ci = true; p->re->ci = true; }
                    break;
                case 'm':
                    p->multiline = !neg;
                    break;
                case 's':
                    p->dotall = !neg;
                    break;
                case 'x': case 'U': case 'u':
                    break;
                default:
                    perr(p, "unsupported inline flag");
                    return NULL;
                }
                p->pos++;
            }
            if (at_end(p)) {
                perr(p, "unterminated inline flags");
                return NULL;
            }
            if (p->pat[p->pos] == ')') {
                p->pos++;
                /* Global flags persist for the rest of the pattern. */
                return eng_node_new(p->re, N_EMPTY);
            }
            p->pos++; /* ':' */
            scoped = true;
            struct eng_node *child = parse_alt(p);
            if (!child) return NULL;
            if (!at_close(p)) {
                perr(p, "unterminated group");
                return NULL;
            }
            consume_close(p);
            (void)scoped;
            p->ci = old_ci;
            p->multiline = old_ml;
            p->dotall = old_dot;
            *quantifiable = true;
            return child;
        } else {
            perr(p, "unsupported group syntax");
            return NULL;
        }
    } else {
        cap = add_group(p, NULL, 0);
        if (cap < 0)
            return NULL;
    }
    struct eng_node *child = parse_alt(p);
    if (!child)
        return NULL;
    if (!at_close(p)) {
        perr(p, "unterminated group");
        return NULL;
    }
    consume_close(p);
    if (cap < 0) {
        *quantifiable = true;
        return child;
    }
    struct eng_node *g = eng_node_new(p->re, N_GROUP);
    g->cap = cap;
    g->child = child;
    *quantifiable = true;
    return g;
}

static struct eng_node *parse_group(struct parser *p, bool bre_escaped,
                                    bool *quantifiable) {
    if (p->syn == MT_SYN_RUST) {
        p->pos++; /* consume '(' */
        return parse_rust_group(p, quantifiable);
    }
    if (bre_escaped)
        p->pos += 2;
    else
        p->pos++;
    int cap = add_group(p, NULL, 0);
    if (cap < 0)
        return NULL;
    struct eng_node *child = parse_alt(p);
    if (!child)
        return NULL;
    if (!at_close(p)) {
        perr(p, "unterminated group");
        return NULL;
    }
    consume_close(p);
    struct eng_node *g = eng_node_new(p->re, N_GROUP);
    g->cap = cap;
    g->child = child;
    *quantifiable = true;
    return g;
}

static bool is_quant_at_here(struct parser *p) {
    if (at_end(p))
        return false;
    char c = p->pat[p->pos];
    if (p->syn == MT_SYN_BRE) {
        if (c == '*')
            return true;
        if (c == '\\' && p->pos + 1 < p->len) {
            char n = p->pat[p->pos + 1];
            return n == '+' || n == '?' || n == '{';
        }
        return false;
    }
    return c == '*' || c == '+' || c == '?' || c == '{';
}

static bool parse_uint(struct parser *p, size_t *out, bool *any) {
    size_t v = 0;
    *any = false;
    while (p->pos < p->len && p->pat[p->pos] >= '0' &&
           p->pat[p->pos] <= '9') {
        *any = true;
        if (v > 1000000)
            v = 1000000;
        v = v * 10 + (size_t)(p->pat[p->pos++] - '0');
    }
    *out = v;
    return true;
}

static struct eng_node *parse_interval(struct parser *p, struct eng_node *atom,
                                       bool quantifiable, bool *ok) {
    *ok = false;
    if (!quantifiable) {
        perr(p, "quantifier does not follow a repeatable item");
        return NULL;
    }
    if (p->syn == MT_SYN_BRE)
        p->pos += 2; /* \{ */
    else
        p->pos++; /* { */
    size_t lo = 0, hi = 0;
    bool any = false;
    parse_uint(p, &lo, &any);
    if (!any) {
        perr(p, "invalid repetition count");
        return NULL;
    }
    if (p->pos < p->len && p->pat[p->pos] == ',') {
        p->pos++;
        bool any2 = false;
        parse_uint(p, &hi, &any2);
        if (!any2)
            hi = ENG_INF;
    } else {
        hi = lo;
    }
    if (p->syn == MT_SYN_BRE) {
        if (p->pos + 1 >= p->len || p->pat[p->pos] != '\\' ||
            p->pat[p->pos + 1] != '}') {
            perr(p, "unterminated interval");
            return NULL;
        }
        p->pos += 2;
    } else {
        if (p->pos >= p->len || p->pat[p->pos] != '}') {
            perr(p, "unterminated interval");
            return NULL;
        }
        p->pos++;
    }
    if (hi != ENG_INF && hi < lo) {
        perr(p, "invalid repetition range");
        return NULL;
    }
    if (lo > 100000 || (hi != ENG_INF && hi > 100000)) {
        perr(p, "repetition count too large");
        return NULL;
    }
    struct eng_node *r = eng_node_new(p->re, N_REPEAT);
    r->child = atom;
    r->min = lo;
    r->max = hi;
    r->greedy = true;
    *ok = true;
    return r;
}

static struct eng_node *parse_quantified(struct parser *p,
                                         struct eng_node *atom,
                                         bool quantifiable) {
    if (!atom)
        return NULL;
    if (!is_quant_at_here(p))
        return atom;
    if (!quantifiable) {
        /* In BRE, a '*' following an anchor or another zero-width item is
         * a literal star; let parse_concat consume it. */
        if (p->syn == MT_SYN_BRE && p->pat[p->pos] == '*')
            return atom;
        perr(p, "quantifier does not follow a repeatable item");
        return NULL;
    }
    struct eng_node *r = NULL;
    char c = p->pat[p->pos];
    if (c == '*' || c == '+') {
        if (p->syn == MT_SYN_BRE && p->pos + 1 < p->len &&
            p->pat[p->pos] == '\\') {
            perr(p, "invalid quantifier");
            return NULL;
        }
        p->pos++;
        r = eng_node_new(p->re, N_REPEAT);
        r->child = atom;
        r->min = (c == '*') ? 0 : 1;
        r->max = ENG_INF;
        r->greedy = true;
    } else if (c == '?') {
        p->pos++;
        r = eng_node_new(p->re, N_REPEAT);
        r->child = atom;
        r->min = 0;
        r->max = 1;
        r->greedy = true;
    } else if (c == '{') {
        bool ok = false;
        r = parse_interval(p, atom, true, &ok);
        if (!ok)
            return NULL;
    } else if (p->syn == MT_SYN_BRE && c == '\\' &&
               p->pos + 1 < p->len) {
        char n = p->pat[p->pos + 1];
        if (n == '+') {
            p->pos += 2;
            r = eng_node_new(p->re, N_REPEAT);
            r->child = atom;
            r->min = 1;
            r->max = ENG_INF;
            r->greedy = true;
        } else if (n == '?') {
            p->pos += 2;
            r = eng_node_new(p->re, N_REPEAT);
            r->child = atom;
            r->min = 0;
            r->max = 1;
            r->greedy = true;
        } else if (n == '{') {
            bool ok = false;
            r = parse_interval(p, atom, true, &ok);
            if (!ok)
                return NULL;
        } else {
            return atom;
        }
    } else {
        return atom;
    }
    if (p->syn == MT_SYN_RUST && p->pos < p->len &&
        p->pat[p->pos] == '?') {
        p->pos++;
        r->greedy = false;
    }
    return r;
}

static struct eng_node *parse_atom(struct parser *p, bool at_branch_start,
                                   bool *quantifiable) {
    *quantifiable = false;
    if (at_end(p))
        return NULL;
    unsigned char c = peek(p);
    /* Group starts */
    if (p->syn == MT_SYN_BRE) {
        if (bre_escaped_op(p, '('))
            return parse_group(p, true, quantifiable);
        if (bre_escaped_op(p, ')') || bre_escaped_op(p, '|')) {
            perr(p, "unexpected operator");
            return NULL;
        }
    } else if (c == '(') {
        return parse_group(p, false, quantifiable);
    }
    if (p->syn != MT_SYN_BRE && c == ')') {
        perr(p, "unmatched close parenthesis");
        return NULL;
    }
    if (c == '[') {
        p->pos++;
        struct eng_node *n = parse_bracket(p);
        if (n)
            *quantifiable = true;
        return n;
    }
    if (c == '.') {
        p->pos++;
        *quantifiable = true;
        struct eng_node *n = eng_node_new(p->re, N_ANY);
        n->dotall = p->dotall;
        return n;
    }
    if (c == '^') {
        if (p->syn == MT_SYN_BRE && !at_branch_start) {
            p->pos++;
            *quantifiable = true;
            return char_node(p->re, '^');
        }
        p->pos++;
        struct eng_node *n = eng_node_new(p->re, N_BOL);
        n->multiline = p->multiline;
        return n;
    }
    if (c == '$') {
        bool anchor = true;
        if (p->syn == MT_SYN_BRE) {
            size_t after = p->pos + 1;
            anchor = branch_ends_at(p, after);
        }
        p->pos++;
        if (anchor) {
            struct eng_node *n = eng_node_new(p->re, N_EOL);
            n->multiline = p->multiline;
            return n;
        }
        *quantifiable = true;
        return char_node(p->re, '$');
    }
    if (c == '\\') {
        if (p->syn == MT_SYN_BRE && p->pos + 1 < p->len) {
            char n = p->pat[p->pos + 1];
            if (n == '(' || n == ')' || n == '|' || n == '+' || n == '?' ||
                n == '{' || n == '}') {
                if (n == '}' || n == '{') {
                    perr(p, "unexpected quantifier");
                    return NULL;
                }
                /* handled above except unexpected */
                perr(p, "unexpected escaped operator");
                return NULL;
            }
        }
        p->pos++;
        if (at_end(p)) {
            perr(p, "trailing backslash");
            return NULL;
        }
        p->pos--; /* parse_escape_out expects backslash at pos */
        char e = p->pat[p->pos + 1];
        struct eng_node *n = parse_escape_out(p);
        if (!n)
            return NULL;
        *quantifiable = !(n->type == N_BOL || n->type == N_EOL ||
                          n->type == N_ABS_BOL || n->type == N_ABS_EOL ||
                          n->type == N_WORD_BOUND ||
                          n->type == N_NOT_WORD_BOUND ||
                          n->type == N_WORD_START || n->type == N_WORD_END);
        (void)e;
        return n;
    }
    if (p->syn == MT_SYN_BRE && (c == '+' || c == '?' || c == '|' ||
                                 c == '(' || c == ')' || c == '{' ||
                                 c == '}' || c == ']')) {
        p->pos++;
        *quantifiable = true;
        return char_node(p->re, c);
    }
    if (c == '*' || c == '+' || c == '?' || c == '{') {
        if (p->syn == MT_SYN_BRE && c == '*' && at_branch_start) {
            p->pos++;
            *quantifiable = true;
            return char_node(p->re, '*');
        }
        perr(p, "quantifier does not follow a repeatable item");
        return NULL;
    }
    if (p->unicode && c >= 0x80) {
        uint32_t cp = 0;
        size_t cl = utf8_decode(p->pat, p->len, p->pos, &cp);
        p->pos += cl;
        *quantifiable = true;
        struct eng_node *n = eng_node_new(p->re, N_UCHAR);
        n->cp = (cl > 1) ? cp : ENG_NEVER_CP;
        return n;
    }
    p->pos++;
    *quantifiable = true;
    return char_node(p->re, c);
}

static struct eng_node *parse_concat(struct parser *p) {
    struct eng_node **kids = NULL;
    size_t n = 0, cap = 0;
    bool can_repeat = false;
    while (!at_end(p) && !at_alt(p) && !at_close(p)) {
        bool at_start = (n == 0);
        if (can_repeat && is_quant_at_here(p) && p->syn != MT_SYN_RUST) {
            struct eng_node *r = parse_quantified(p, kids[n - 1], true);
            if (!r) {
                free(kids);
                return NULL;
            }
            kids[n - 1] = r;
            can_repeat = true;
            continue;
        }
        if (!can_repeat && is_quant_at_here(p)) {
            if (p->syn == MT_SYN_BRE && peek(p) == '*') {
                /* Leading unescaped star is a literal in BRE. */
                p->pos++;
                struct eng_node *lit = char_node(p->re, '*');
                if (n == cap) {
                    cap = cap ? cap * 2 : 4;
                    kids = eng_xrealloc(kids, cap * sizeof(*kids));
                }
                kids[n++] = lit;
                can_repeat = true;
                continue;
            }
            if (p->syn == MT_SYN_ERE) {
                /* GNU grep warns and ignores a leading repetition
                 * operator. */
                if (peek(p) == '{') {
                    size_t j = p->pos + 1;
                    bool any = false;
                    while (j < p->len && p->pat[j] >= '0' &&
                           p->pat[j] <= '9') {
                        any = true;
                        j++;
                    }
                    if (any && j < p->len && p->pat[j] == ',') {
                        j++;
                        while (j < p->len && p->pat[j] >= '0' &&
                               p->pat[j] <= '9')
                            j++;
                    }
                    if (any && j < p->len && p->pat[j] == '}')
                        p->pos = j + 1;
                    else
                        p->pos++;
                } else {
                    p->pos++;
                }
                continue;
            }
            perr(p, "quantifier does not follow a repeatable item");
            free(kids);
            return NULL;
        }
        bool q = false;
        struct eng_node *atom = parse_atom(p, at_start, &q);
        if (!atom) {
            free(kids);
            return NULL;
        }
        atom = parse_quantified(p, atom, q);
        if (!atom) {
            free(kids);
            return NULL;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 4;
            kids = eng_xrealloc(kids, cap * sizeof(*kids));
        }
        kids[n++] = atom;
        can_repeat = (atom->type == N_CHAR || atom->type == N_UCHAR || atom->type == N_ANY ||
                      atom->type == N_CLASS || atom->type == N_GROUP ||
                      atom->type == N_BACKREF || atom->type == N_REPEAT);
    }
    struct eng_node *res = eng_concat(p->re, kids, n);
    free(kids);
    return res;
}

static struct eng_node *parse_alt(struct parser *p) {
    struct eng_node **branches = NULL;
    size_t n = 0, cap = 0;
    for (;;) {
        struct eng_node *b = parse_concat(p);
        if (!b) {
            free(branches);
            return NULL;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 4;
            branches = eng_xrealloc(branches, cap * sizeof(*branches));
        }
        branches[n++] = b;
        if (at_alt(p)) {
            consume_alt(p);
            continue;
        }
        break;
    }
    struct eng_node *res = eng_alt(p->re, branches, n);
    free(branches);
    return res;
}

/* ------------------------------------------------------------------ */
/* Compiler                                                           */
/* ------------------------------------------------------------------ */

struct compiler {
    struct mt_regex *re;
};

static int emit_inst(struct compiler *c, int op) {
    struct mt_regex *re = c->re;
    if (re->ninst >= ENG_MAX_INST) {
        return -1;
    }
    if (re->ninst == re->capinst) {
        re->capinst = re->capinst ? re->capinst * 2 : 128;
        re->prog = eng_xrealloc(re->prog,
                                re->capinst * sizeof(*re->prog));
    }
    int idx = (int)re->ninst++;
    memset(&re->prog[idx], 0, sizeof(re->prog[idx]));
    re->prog[idx].op = op;
    re->prog[idx].x = -1;
    re->prog[idx].y = -1;
    return idx;
}

static int emit_node(struct compiler *c, const struct eng_node *n, int next) {
    if (!n)
        return next;
    struct mt_regex *re = c->re;
    switch (n->type) {
    case N_EMPTY:
        return next;
    case N_CHAR: {
        int i = emit_inst(c, OP_CHAR);
        if (i < 0)
            return -1;
        re->prog[i].ch = n->ch;
        re->prog[i].x = next;
        return i;
    }
    case N_UCHAR: {
        int i = emit_inst(c, OP_UCHAR);
        if (i < 0)
            return -1;
        re->prog[i].cp = n->cp;
        re->prog[i].x = next;
        return i;
    }
    case N_UCLASS: {
        int i = emit_inst(c, OP_UCLASS);
        if (i < 0)
            return -1;
        re->prog[i].ucat = n->ucat;
        re->prog[i].uscript = n->uscript;
        re->prog[i].negated = n->negated;
        re->prog[i].x = next;
        return i;
    }
    case N_ANY: {
        int i = emit_inst(c, OP_ANY);
        if (i < 0)
            return -1;
        re->prog[i].dotall = n->dotall;
        re->prog[i].x = next;
        return i;
    }
    case N_CLASS: {
        int i = emit_inst(c, OP_CLASS);
        if (i < 0)
            return -1;
        memcpy(re->prog[i].bits, n->bits, sizeof(n->bits));
        re->prog[i].negated = n->negated;
        re->prog[i].uconds = n->uconds;
        re->prog[i].nuconds = n->nuconds;
        re->prog[i].litems = n->litems;
        re->prog[i].nlitems = n->nlitems;
        re->prog[i].gnu_re = n->gnu_re;
        re->prog[i].x = next;
        return i;
    }
    case N_BOL:
    case N_EOL:
    case N_ABS_BOL:
    case N_ABS_EOL:
    case N_WORD_BOUND:
    case N_NOT_WORD_BOUND:
    case N_WORD_START:
    case N_WORD_END:
    case N_LEFT_NOT_WORD:
    case N_RIGHT_NOT_WORD: {
        int op = OP_BOL;
        switch (n->type) {
        case N_BOL: op = OP_BOL; break;
        case N_EOL: op = OP_EOL; break;
        case N_ABS_BOL: op = OP_ABS_BOL; break;
        case N_ABS_EOL: op = OP_ABS_EOL; break;
        case N_WORD_BOUND: op = OP_WORD_BOUND; break;
        case N_NOT_WORD_BOUND: op = OP_NOT_WORD_BOUND; break;
        case N_WORD_START: op = OP_WORD_START; break;
        case N_WORD_END: op = OP_WORD_END; break;
        case N_LEFT_NOT_WORD: op = OP_LEFT_NOT_WORD; break;
        case N_RIGHT_NOT_WORD: op = OP_RIGHT_NOT_WORD; break;
        default: break;
        }
        int i = emit_inst(c, op);
        if (i < 0)
            return -1;
        re->prog[i].multiline = n->multiline;
        re->prog[i].x = next;
        return i;
    }
    case N_BACKREF: {
        int i = emit_inst(c, OP_BACKREF);
        if (i < 0)
            return -1;
        re->prog[i].ref = n->ref;
        re->prog[i].x = next;
        return i;
    }
    case N_GROUP: {
        int after = next;
        int save_end = -1;
        if (n->cap >= 0) {
            save_end = emit_inst(c, OP_SAVE);
            if (save_end < 0)
                return -1;
            re->prog[save_end].slot = 2 * n->cap + 1;
            re->prog[save_end].x = after;
        }
        int child = emit_node(c, n->child, n->cap >= 0 ? save_end : after);
        if (child < 0)
            return -1;
        if (n->cap >= 0) {
            int save_start = emit_inst(c, OP_SAVE);
            if (save_start < 0)
                return -1;
            re->prog[save_start].slot = 2 * n->cap;
            re->prog[save_start].x = child;
            return save_start;
        }
        return child;
    }
    case N_CONCAT: {
        int cur = next;
        for (size_t i = n->nkids; i > 0; i--) {
            cur = emit_node(c, n->kids[i - 1], cur);
            if (cur < 0)
                return -1;
        }
        return cur;
    }
    case N_ALT: {
        if (n->nkids == 0)
            return next;
        int rest = emit_node(c, n->kids[n->nkids - 1], next);
        if (rest < 0)
            return -1;
        for (size_t i = n->nkids - 1; i > 0; i--) {
            int first = emit_node(c, n->kids[i - 1], next);
            if (first < 0)
                return -1;
            int sp = emit_inst(c, OP_SPLIT);
            if (sp < 0)
                return -1;
            re->prog[sp].x = first;
            re->prog[sp].y = rest;
            rest = sp;
        }
        return rest;
    }
    case N_REPEAT: {
        if (n->max == 0)
            return next;
        size_t min = n->min;
        size_t max = n->max;
        int tail = next;
        if (max == ENG_INF) {
            int sp = emit_inst(c, OP_SPLIT);
            if (sp < 0)
                return -1;
            int child = emit_node(c, n->child, sp);
            if (child < 0)
                return -1;
            if (min == 0) {
                re->prog[sp].x = n->greedy ? child : next;
                re->prog[sp].y = n->greedy ? next : child;
                tail = sp;
                min = 0;
            } else {
                re->prog[sp].x = n->greedy ? child : next;
                re->prog[sp].y = n->greedy ? next : child;
                tail = sp;
                /* need min copies before the loop */
                for (size_t i = 0; i < min; i++) {
                    tail = emit_node(c, n->child, tail);
                    if (tail < 0)
                        return -1;
                }
                return tail;
            }
        } else {
            size_t opt = max - min;
            for (size_t i = 0; i < opt; i++) {
                int sp = emit_inst(c, OP_SPLIT);
                if (sp < 0)
                    return -1;
                int child = emit_node(c, n->child, tail);
                if (child < 0)
                    return -1;
                re->prog[sp].x = n->greedy ? child : tail;
                re->prog[sp].y = n->greedy ? tail : child;
                tail = sp;
            }
        }
        for (size_t i = 0; i < min; i++) {
            tail = emit_node(c, n->child, tail);
            if (tail < 0)
                return -1;
        }
        return tail;
    }
    default:
        return next;
    }
}

/* ------------------------------------------------------------------ */
/* Prefix extraction                                                  */
/* ------------------------------------------------------------------ */

struct pbuf {
    char *p;
    size_t n, cap;
};

static void pb_putc(struct pbuf *b, char c) {
    if (b->n + 1 >= b->cap) {
        b->cap = b->cap ? b->cap * 2 : 32;
        b->p = eng_xrealloc(b->p, b->cap);
    }
    b->p[b->n++] = c;
    b->p[b->n] = '\0';
}

static bool is_zero_width_node(const struct eng_node *n) {
    switch (n->type) {
    case N_BOL:
    case N_EOL:
    case N_ABS_BOL:
    case N_ABS_EOL:
    case N_WORD_BOUND:
    case N_NOT_WORD_BOUND:
    case N_WORD_START:
    case N_WORD_END:
    case N_LEFT_NOT_WORD:
    case N_RIGHT_NOT_WORD:
    case N_EMPTY:
        return true;
    default:
        return false;
    }
}

/* Returns true when node is a pure literal sequence (so a concat may
 * continue collecting after it). */
static bool collect_prefix(const struct eng_node *n, struct pbuf *b) {
    if (!n || is_zero_width_node(n))
        return true;
    switch (n->type) {
    case N_CHAR:
        pb_putc(b, (char)n->ch);
        return true;
    case N_UCHAR: {
        uint32_t cp = n->cp;
        unsigned char u[4];
        size_t len = 0;
        if (cp <= 0x7f) u[len++] = (unsigned char)cp;
        else if (cp <= 0x7ff) {
            u[len++] = (unsigned char)(0xc0 | (cp >> 6));
            u[len++] = (unsigned char)(0x80 | (cp & 0x3f));
        } else if (cp <= 0xffff) {
            u[len++] = (unsigned char)(0xe0 | (cp >> 12));
            u[len++] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
            u[len++] = (unsigned char)(0x80 | (cp & 0x3f));
        } else {
            u[len++] = (unsigned char)(0xf0 | (cp >> 18));
            u[len++] = (unsigned char)(0x80 | ((cp >> 12) & 0x3f));
            u[len++] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
            u[len++] = (unsigned char)(0x80 | (cp & 0x3f));
        }
        for (size_t i = 0; i < len; i++) pb_putc(b, (char)u[i]);
        return true;
    }
    case N_CONCAT:
        for (size_t i = 0; i < n->nkids; i++) {
            if (!collect_prefix(n->kids[i], b))
                return false;
        }
        return true;
    case N_GROUP:
        return collect_prefix(n->child, b);
    case N_ALT:
        if (n->nkids == 0)
            return true;
        if (n->nkids == 1)
            return collect_prefix(n->kids[0], b);
        return false;
    case N_REPEAT:
        if (n->min == 0)
            return false;
        /* First required iteration starts with the child prefix. */
        collect_prefix(n->child, b);
        return false;
    default:
        return false;
    }
}

/* ------------------------------------------------------------------ */
/* Matching                                                           */
/* ------------------------------------------------------------------ */

static inline bool is_word_byte(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') || c == '_';
}

static inline unsigned char fold_ascii(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + 32) : c;
}

static inline unsigned char swap_ascii(unsigned char c) {
    if (c >= 'A' && c <= 'Z')
        return (unsigned char)(c + 32);
    if (c >= 'a' && c <= 'z')
        return (unsigned char)(c - 32);
    return c;
}

struct eng_input {
    const char *bytes;
    size_t len;
    const uint32_t *cps;
    size_t nunits;
    bool unicode;
    bool posix_wctype;
};

static uint32_t eng_fold_cp(const struct eng_input *inp, uint32_t cp) {
    if (inp->posix_wctype)
        return (uint32_t)towupper((wint_t)cp);
    return uni_fold(cp);
}

static bool ucond_match(const struct ucond *c, uint32_t cp) {
    switch (c->kind) {
    case 0:
        return unicode_prop_match(c->id, -1, cp);
    case 1:
        return unicode_prop_match(-1, c->id, cp);
    case 2:
        return uni_word_contains(cp);
    case 3:
        return uni_space_contains(cp);
    case 4:
        return uni_alpha_contains(cp);
    case 5:
        return uni_alpha_contains(cp) || uni_cat_contains(UCAT_ND, cp);
    case 6:
    case 7:
        return cp >= c->lo && cp <= c->hi;
    case 8:
        return cp == ' ' || cp == '\t';
    case 9:
        return cp > 0x20 && cp != 0x7f && !uni_space_contains(cp) &&
               !uni_cat_contains(UCAT_CC, cp);
    case 10:
        return cp == ' ' || (cp > 0x20 && cp != 0x7f &&
                             !uni_space_contains(cp) &&
                             !uni_cat_contains(UCAT_CC, cp));
    case 11:
        return uni_cat_contains(UCAT_P, cp) || uni_cat_contains(UCAT_S, cp);
    case 12:
        return (cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'f') ||
               (cp >= 'A' && cp <= 'F');
    case 20: return iswalpha((wint_t)cp) != 0;
    case 21: return iswalnum((wint_t)cp) != 0;
    case 22: return iswlower((wint_t)cp) != 0;
    case 23: return iswupper((wint_t)cp) != 0;
    case 24: return iswblank((wint_t)cp) != 0;
    case 25: return iswcntrl((wint_t)cp) != 0;
    case 26: return iswdigit((wint_t)cp) != 0;
    case 27: return iswgraph((wint_t)cp) != 0;
    case 28: return iswprint((wint_t)cp) != 0;
    case 29: return iswpunct((wint_t)cp) != 0;
    case 30: return iswspace((wint_t)cp) != 0;
    case 31: return iswxdigit((wint_t)cp) != 0;
    case 32: return iswalnum((wint_t)cp) != 0 || cp == '_';
    default:
        return false;
    }
}

static bool class_matches_bits(const struct eng_inst *in, uint32_t cp,
                               bool ci, const struct eng_input *inp) {
    if (in->gnu_re) {
        char buf[8];
        size_t n;
        if (inp->unicode)
            n = cp_to_utf8(cp, buf);
        else {
            buf[0] = (char)(cp & 0xff);
            n = 1;
        }
        return re_match(in->gnu_re, buf, (int)n, 0, NULL) == (int)n;
    }
    bool m = (cp < 256) ? cls_get(in->bits, cp) : false;
    if (!m && ci) {
        if (inp->posix_wctype) {
            uint32_t up = (uint32_t)towupper((wint_t)cp);
            if (up < 256) {
                if (cls_get(in->bits, up))
                    m = true;
                else {
                    uint32_t lo = (uint32_t)towlower((wint_t)up);
                    if (lo < 256 && cls_get(in->bits, lo))
                        m = true;
                }
            }
        } else if (cp < 256) {
            m = cls_get(in->bits, swap_ascii((unsigned char)cp));
        } else {
            uint32_t f = eng_fold_cp(inp, cp);
            if (f < 256)
                m = cls_get(in->bits, f);
        }
    }
    for (size_t i = 0; i < in->nuconds; i++) {
        const struct ucond *c = &in->uconds[i];
        bool cm;
        if (ci && inp->posix_wctype) {
            if (c->kind == 22 || c->kind == 23)
                cm = iswalpha((wint_t)cp) != 0;
            else if (c->kind == 6)
                cm = towupper((wint_t)cp) == towupper((wint_t)c->lo);
            else {
                cm = ucond_match(c, cp);
                if (!cm) {
                    uint32_t f = (uint32_t)towupper((wint_t)cp);
                    if (f != cp)
                        cm = ucond_match(c, f);
                }
            }
        } else {
            cm = ucond_match(c, cp);
            if (!cm && ci) {
                uint32_t f = eng_fold_cp(inp, cp);
                if (f != cp)
                    cm = ucond_match(c, f);
            }
        }
        if (c->neg)
            cm = !cm;
        if (cm) {
            m = true;
            break;
        }
    }
    for (size_t i = 0; !m && i < in->nlitems; i++) {
        if (litem_match_cp(&in->litems[i], cp, ci))
            m = true;
    }
    return in->negated ? !m : m;
}

static bool unicode_class_matches(const struct eng_inst *in, uint32_t cp,
                                  bool ci) {
    bool m = unicode_prop_match(in->ucat, in->uscript, cp);
    if (!m && ci) {
        uint32_t f = uni_fold(cp);
        if (f != cp)
            m = unicode_prop_match(in->ucat, in->uscript, f);
    }
    return in->negated ? !m : m;
}

static bool consuming_matches(const struct mt_regex *re,
                              const struct eng_inst *in,
                              const struct eng_input *inp, size_t pos) {
    if (pos >= inp->nunits)
        return false;
    if (inp->unicode) {
        uint32_t cp = inp->cps[pos];
        if (cp == ENG_INVALID_CP)
            return false;
        switch (in->op) {
        case OP_CHAR:
            if (in->ch >= 0x80)
                return false;
            if (re->ci)
                return eng_fold_cp(inp, cp) == eng_fold_cp(inp, in->ch);
            return cp == in->ch;
        case OP_UCHAR:
            if (in->cp == ENG_NEVER_CP)
                return false;
            if (re->ci)
                return eng_fold_cp(inp, cp) == eng_fold_cp(inp, in->cp);
            return cp == in->cp;
        case OP_ANY:
            if (in->dotall)
                return true;
            if (cp == '\n')
                return false;
            if (re->crlf && cp == '\r')
                return false;
            return true;
        case OP_CLASS:
            return class_matches_bits(in, cp, re->ci, inp);
        case OP_UCLASS:
            return unicode_class_matches(in, cp, re->ci);
        default:
            return false;
        }
    }
    unsigned char c = (unsigned char)inp->bytes[pos];
    switch (in->op) {
    case OP_CHAR:
        if (re->ci)
            return fold_ascii(c) == fold_ascii(in->ch);
        return c == in->ch;
    case OP_UCHAR:
        return false;
    case OP_ANY:
        if (in->dotall)
            return true;
        if (c == '\n')
            return false;
        if (re->crlf && c == '\r')
            return false;
        return true;
    case OP_CLASS: {
        if (in->gnu_re) {
            char b = (char)c;
            return re_match(in->gnu_re, &b, 1, 0, NULL) == 1;
        }
        bool m = cls_get(in->bits, c);
        if (!m && re->ci)
            m = cls_get(in->bits, swap_ascii(c));
        for (size_t i = 0; !m && i < in->nuconds; i++) {
            const struct ucond *u = &in->uconds[i];
            bool cm = ucond_match(u, c);
            if (u->neg)
                cm = !cm;
            if (cm)
                m = true;
        }
        return in->negated ? !m : m;
    }
    case OP_UCLASS:
        return false;
    default:
        return false;
    }
}

static bool word_at(const struct eng_input *inp, size_t pos) {
    if (pos >= inp->nunits)
        return false;
    if (inp->unicode) {
        uint32_t cp = inp->cps[pos];
        if (cp == ENG_INVALID_CP)
            return false;
        if (inp->posix_wctype)
            return iswalnum((wint_t)cp) != 0 || cp == '_';
        return uni_word_contains(cp);
    }
    return is_word_byte((unsigned char)inp->bytes[pos]);
}

static bool assertion_ok(const struct mt_regex *re, const struct eng_inst *in,
                         const struct eng_input *inp, size_t pos) {
    switch (in->op) {
    case OP_BOL:
        if (pos == 0)
            return true;
        if (!in->multiline)
            return false;
        if (!re->crlf) {
            if (inp->unicode)
                return inp->cps[pos - 1] == '\n';
            return inp->bytes[pos - 1] == '\n';
        } else {
            uint32_t prev = inp->unicode
                                ? inp->cps[pos - 1]
                                : (uint32_t)(uint8_t)inp->bytes[pos - 1];
            uint32_t cur = inp->unicode
                               ? (pos < inp->nunits ? inp->cps[pos] : 0)
                               : (pos < inp->nunits
                                      ? (uint32_t)(uint8_t)inp->bytes[pos]
                                      : 0);
            if (prev == '\n')
                return true;
            if (prev == '\r' && cur != '\n')
                return true;
            return false;
        }
    case OP_EOL:
        if (pos == inp->nunits)
            return true;
        if (!in->multiline)
            return false;
        if (!re->crlf) {
            if (inp->unicode)
                return inp->cps[pos] == '\n';
            return inp->bytes[pos] == '\n';
        } else {
            uint32_t cur = inp->unicode
                               ? inp->cps[pos]
                               : (uint32_t)(uint8_t)inp->bytes[pos];
            uint32_t prev = inp->unicode
                                ? (pos > 0 ? inp->cps[pos - 1] : 0)
                                : (pos > 0
                                       ? (uint32_t)(uint8_t)inp->bytes[pos - 1]
                                       : 0);
            if (cur == '\r')
                return true;
            if (cur == '\n' && prev != '\r')
                return true;
            return false;
        }
    case OP_ABS_BOL:
        return pos == 0;
    case OP_ABS_EOL:
        return pos == inp->nunits;
    case OP_WORD_BOUND:
    case OP_NOT_WORD_BOUND: {
        bool left = pos > 0 && word_at(inp, pos - 1);
        bool right = word_at(inp, pos);
        bool b = (left != right);
        return in->op == OP_WORD_BOUND ? b : !b;
    }
    case OP_WORD_START: {
        bool left = pos > 0 && word_at(inp, pos - 1);
        bool right = word_at(inp, pos);
        return !left && right;
    }
    case OP_WORD_END: {
        bool left = pos > 0 && word_at(inp, pos - 1);
        bool right = word_at(inp, pos);
        return left && !right;
    }
    case OP_LEFT_NOT_WORD:
        return pos == 0 || !word_at(inp, pos - 1);
    case OP_RIGHT_NOT_WORD:
        return pos == inp->nunits || !word_at(inp, pos);
    default:
        return false;
    }
}

struct eng_thread {
    int pc;
    size_t caps[ENG_SLOTS];
};

struct tlist {
    struct eng_thread *v;
    size_t n, cap;
};

struct mt_regex_ctx {
    struct tlist a, b;
    size_t *seen;
    size_t cap_seen;
    size_t gen;
    uint32_t *cps;
    size_t *boff;
    size_t cap_cp;
};

void mt_regex_ctx_init(struct mt_regex_ctx *ctx) {
    memset(ctx, 0, sizeof(*ctx));
}

void mt_regex_ctx_free(struct mt_regex_ctx *ctx) {
    if (!ctx)
        return;
    free(ctx->a.v);
    free(ctx->b.v);
    free(ctx->seen);
    free(ctx->cps);
    free(ctx->boff);
    memset(ctx, 0, sizeof(*ctx));
}

struct mt_regex_ctx *mt_regex_ctx_new(void) {
    struct mt_regex_ctx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        abort();
    mt_regex_ctx_init(ctx);
    return ctx;
}

void mt_regex_ctx_delete(struct mt_regex_ctx *ctx) {
    if (!ctx)
        return;
    mt_regex_ctx_free(ctx);
    free(ctx);
}

static void tlist_reset(struct tlist *l) { l->n = 0; }

static void tlist_push(struct tlist *l, int pc,
                       const size_t caps[ENG_SLOTS]) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->v = eng_xrealloc(l->v, l->cap * sizeof(*l->v));
    }
    l->v[l->n].pc = pc;
    memcpy(l->v[l->n].caps, caps, sizeof(l->v[l->n].caps));
    l->n++;
}

static void ensure_seen(struct mt_regex_ctx *ctx, size_t n) {
    if (ctx->cap_seen >= n)
        return;
    ctx->cap_seen = n ? n : 1;
    ctx->seen = eng_xrealloc(ctx->seen, ctx->cap_seen * sizeof(*ctx->seen));
    memset(ctx->seen, 0, ctx->cap_seen * sizeof(*ctx->seen));
    ctx->gen = 0;
}

static size_t next_gen(struct mt_regex_ctx *ctx) {
    ctx->gen++;
    if (ctx->gen == 0) {
        memset(ctx->seen, 0, ctx->cap_seen * sizeof(*ctx->seen));
        ctx->gen = 1;
    }
    return ctx->gen;
}

static void add_closure(const struct mt_regex *re, struct mt_regex_ctx *ctx,
                        struct tlist *out, int pc, const size_t *caps,
                        size_t pos, const struct eng_input *inp,
                        size_t gen) {
    if (pc < 0 || (size_t)pc >= re->ninst)
        return;
    if (ctx->seen[pc] == gen)
        return;
    ctx->seen[pc] = gen;
    const struct eng_inst *in = &re->prog[pc];
    switch (in->op) {
    case OP_JMP:
        add_closure(re, ctx, out, in->x, caps, pos, inp, gen);
        break;
    case OP_SPLIT:
        add_closure(re, ctx, out, in->x, caps, pos, inp, gen);
        add_closure(re, ctx, out, in->y, caps, pos, inp, gen);
        break;
    case OP_SAVE: {
        size_t nc[ENG_SLOTS];
        memcpy(nc, caps, sizeof(nc));
        nc[in->slot] = pos;
        add_closure(re, ctx, out, in->x, nc, pos, inp, gen);
        break;
    }
    case OP_BOL:
    case OP_EOL:
    case OP_ABS_BOL:
    case OP_ABS_EOL:
    case OP_WORD_BOUND:
    case OP_NOT_WORD_BOUND:
    case OP_WORD_START:
    case OP_WORD_END:
    case OP_LEFT_NOT_WORD:
    case OP_RIGHT_NOT_WORD:
        if (assertion_ok(re, in, inp, pos))
            add_closure(re, ctx, out, in->x, caps, pos, inp, gen);
        break;
    default:
        tlist_push(out, pc, caps);
        break;
    }
}

static bool match_anchored_nfa(const struct mt_regex *re,
                               struct mt_regex_ctx *ctx,
                               const struct eng_input *inp, size_t start_s,
                               size_t max_end, bool posix, size_t *out_end,
                               size_t *out_caps) {
    if (start_s > max_end)
        return false;
    struct tlist *cur = &ctx->a;
    struct tlist *next = &ctx->b;
    tlist_reset(cur);
    tlist_reset(next);
    size_t caps[ENG_SLOTS];
    for (size_t i = 0; i < ENG_SLOTS; i++)
        caps[i] = SIZE_MAX;
    size_t gen = next_gen(ctx);
    add_closure(re, ctx, cur, re->start_pc, caps, start_s, inp, gen);

    size_t cand_end = 0;
    size_t cand_caps[ENG_SLOTS];
    bool have_cand = false;
    size_t best_end = 0;
    size_t best_caps[ENG_SLOTS];
    bool have_best = false;

    for (size_t pos = start_s;; pos++) {
        size_t limit = cur->n;
        if (!posix) {
            for (size_t i = 0; i < cur->n; i++) {
                if (re->prog[cur->v[i].pc].op == OP_MATCH) {
                    if (i == 0) {
                        *out_end = pos;
                        memcpy(out_caps, cur->v[i].caps,
                               ENG_SLOTS * sizeof(size_t));
                        return true;
                    }
                    cand_end = pos;
                    memcpy(cand_caps, cur->v[i].caps,
                           ENG_SLOTS * sizeof(size_t));
                    have_cand = true;
                    limit = i;
                    break;
                }
            }
        } else {
            for (size_t i = 0; i < cur->n; i++) {
                if (re->prog[cur->v[i].pc].op == OP_MATCH) {
                    if (!have_best || pos > best_end) {
                        have_best = true;
                        best_end = pos;
                        memcpy(best_caps, cur->v[i].caps,
                               ENG_SLOTS * sizeof(size_t));
                    }
                    break;
                }
            }
        }
        if (pos == inp->nunits || pos >= max_end)
            break;
        tlist_reset(next);
        gen = next_gen(ctx);
        for (size_t i = 0; i < limit; i++) {
            const struct eng_thread *t = &cur->v[i];
            const struct eng_inst *in = &re->prog[t->pc];
            if (!consuming_matches(re, in, inp, pos))
                continue;
            add_closure(re, ctx, next, in->x, t->caps, pos + 1, inp, gen);
        }
        if (next->n == 0)
            break;
        struct tlist *tmp = cur;
        cur = next;
        next = tmp;
    }
    if (posix) {
        if (have_best) {
            *out_end = best_end;
            memcpy(out_caps, best_caps, ENG_SLOTS * sizeof(size_t));
            return true;
        }
        return false;
    }
    if (have_cand) {
        *out_end = cand_end;
        memcpy(out_caps, cand_caps, ENG_SLOTS * sizeof(size_t));
        return true;
    }
    return false;
}

struct bt_state {
    const struct mt_regex *re;
    const struct eng_input *inp;
    size_t max_end;
    bool posix;
    unsigned long steps;
    bool have_best;
    size_t best_end;
    size_t best_caps[ENG_SLOTS];
};

static bool bt_run(struct bt_state *st, int pc, size_t pos, size_t *caps,
                   int depth) {
    const struct mt_regex *re = st->re;
    if (pc < 0 || (size_t)pc >= re->ninst)
        return false;
    if (++st->steps > 5000000ul)
        return false;
    if (depth > 8192)
        return false;
    const struct eng_inst *in = &re->prog[pc];
    switch (in->op) {
    case OP_JMP:
        return bt_run(st, in->x, pos, caps, depth + 1);
    case OP_SAVE: {
        size_t old = caps[in->slot];
        caps[in->slot] = pos;
        bool ok = bt_run(st, in->x, pos, caps, depth + 1);
        if (!ok)
            caps[in->slot] = old;
        return ok;
    }
    case OP_SPLIT: {
        if (st->posix) {
            bt_run(st, in->x, pos, caps, depth + 1);
            bt_run(st, in->y, pos, caps, depth + 1);
            return false;
        }
        if (bt_run(st, in->x, pos, caps, depth + 1))
            return true;
        return bt_run(st, in->y, pos, caps, depth + 1);
    }
    case OP_CHAR:
    case OP_UCHAR:
    case OP_ANY:
    case OP_CLASS:
    case OP_UCLASS:
        if (pos >= st->max_end || !consuming_matches(re, in, st->inp, pos))
            return false;
        return bt_run(st, in->x, pos + 1, caps, depth + 1);
    case OP_BOL:
    case OP_EOL:
    case OP_ABS_BOL:
    case OP_ABS_EOL:
    case OP_WORD_BOUND:
    case OP_NOT_WORD_BOUND:
    case OP_WORD_START:
    case OP_WORD_END:
    case OP_LEFT_NOT_WORD:
    case OP_RIGHT_NOT_WORD:
        if (!assertion_ok(re, in, st->inp, pos))
            return false;
        return bt_run(st, in->x, pos, caps, depth + 1);
    case OP_BACKREF: {
        int ref = in->ref;
        if (ref <= 0 || ref >= MT_MAX_CAPTURES)
            return false;
        size_t s = caps[2 * ref], e = caps[2 * ref + 1];
        if (s == SIZE_MAX || e == SIZE_MAX || e < s || e > st->inp->nunits)
            return false;
        size_t bl = e - s;
        if (pos + bl > st->inp->nunits || pos + bl > st->max_end)
            return false;
        for (size_t i = 0; i < bl; i++) {
            if (st->inp->unicode) {
                uint32_t a = st->inp->cps[pos + i];
                uint32_t b = st->inp->cps[s + i];
                if (re->ci) a = uni_fold(a), b = uni_fold(b);
                if (a != b) return false;
            } else {
                unsigned char a = (unsigned char)st->inp->bytes[pos + i];
                unsigned char b = (unsigned char)st->inp->bytes[s + i];
                if (re->ci) { a = fold_ascii(a); b = fold_ascii(b); }
                if (a != b) return false;
            }
        }
        return bt_run(st, in->x, pos + bl, caps, depth + 1);
    }
    case OP_MATCH:
        if (st->posix) {
            if (!st->have_best || pos > st->best_end) {
                st->have_best = true;
                st->best_end = pos;
                memcpy(st->best_caps, caps, ENG_SLOTS * sizeof(size_t));
            }
            return false;
        }
        st->have_best = true;
        st->best_end = pos;
        memcpy(st->best_caps, caps, ENG_SLOTS * sizeof(size_t));
        return true;
    default:
        return false;
    }
}

static bool match_anchored_bt(const struct mt_regex *re,
                              const struct eng_input *inp, size_t start_s,
                              size_t max_end, bool posix, size_t *out_end,
                              size_t *out_caps) {
    if (start_s > max_end)
        return false;
    size_t caps[ENG_SLOTS];
    for (size_t i = 0; i < ENG_SLOTS; i++)
        caps[i] = SIZE_MAX;
    struct bt_state st;
    memset(&st, 0, sizeof(st));
    st.re = re;
    st.inp = inp;
    st.max_end = max_end;
    st.posix = posix;
    bool ok = bt_run(&st, re->start_pc, start_s, caps, 0);
    if (!ok && !posix)
        return false;
    if (!st.have_best)
        return false;
    *out_end = st.best_end;
    memcpy(out_caps, st.best_caps, ENG_SLOTS * sizeof(size_t));
    return true;
}

static bool prefix_char_eq(const struct mt_regex *re, unsigned char a,
                           unsigned char b) {
    if (re->pref_ci)
        return fold_ascii(a) == fold_ascii(b);
    return a == b;
}

static bool find_prefix_pos(const struct mt_regex *re, const char *line,
                            size_t len, size_t from, size_t *out) {
    size_t pl = re->pref_len;
    if (pl == 0 || pl > len)
        return false;
    if (from > len - pl)
        return false;
    for (size_t i = from; i + pl <= len; i++) {
        size_t j = 0;
        while (j < pl &&
               prefix_char_eq(re, (unsigned char)line[i + j],
                              (unsigned char)re->pref[j]))
            j++;
        if (j == pl) {
            *out = i;
            return true;
        }
    }
    return false;
}

static bool mt_regex_match_impl(const struct mt_regex *re,
                                struct mt_regex_ctx *ctx, const char *line,
                                size_t len, size_t start, bool anchored,
                                size_t max_end_byte, bool posix_longest,
                                size_t *ms, size_t *me, size_t *cs, size_t *ce,
                                unsigned *ncaps) {
    if (!re || !ctx || start > len)
        return false;
    if (max_end_byte > len)
        max_end_byte = len;
    ensure_seen(ctx, re->ninst);
    struct eng_input inp;
    memset(&inp, 0, sizeof(inp));
    inp.bytes = line;
    inp.len = len;
    bool unicode = re->unicode;
    inp.unicode = unicode;
    inp.posix_wctype = unicode && re->syntax != MT_SYN_RUST;
    size_t start_unit = start;
    size_t max_end_unit = max_end_byte;
    if (unicode) {
        if (ctx->cap_cp < len + 1) {
            ctx->cap_cp = len + 1;
            ctx->cps = eng_xrealloc(ctx->cps, ctx->cap_cp * sizeof(*ctx->cps));
            ctx->boff = eng_xrealloc(ctx->boff,
                                     ctx->cap_cp * sizeof(*ctx->boff));
        }
        size_t i = 0, n = 0;
        while (i < len) {
            uint32_t cp = 0;
            size_t cl = utf8_decode(line, len, i, &cp);
            if (!cl) cl = 1;
            ctx->cps[n] = cp;
            ctx->boff[n] = i;
            n++;
            i += cl;
        }
        ctx->boff[n] = len;
        inp.cps = ctx->cps;
        inp.nunits = n;
        /* Map requested byte start to the first codepoint boundary >= start. */
        size_t lo = 0, hi = n;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (ctx->boff[mid] < start) lo = mid + 1;
            else hi = mid;
        }
        if (!anchored && lo <= n && ctx->boff[lo] != start &&
            re->nullable_anywhere) {
            /* ripgrep's byte-oriented finder can report an empty match in
             * the middle of a UTF-8 sequence; the decoded Pike VM cannot
             * represent that position, so handle the unconditional-empty
             * case directly. */
            *ms = start;
            *me = start;
            if (cs && ce && ncaps) {
                unsigned total = (unsigned)(re->ncap + 1);
                if (total > MT_MAX_CAPTURES) total = MT_MAX_CAPTURES;
                for (unsigned i = 0; i < MT_MAX_CAPTURES; i++) {
                    cs[i] = SIZE_MAX;
                    ce[i] = SIZE_MAX;
                }
                if (total > 0) {
                    cs[0] = start;
                    ce[0] = start;
                }
                *ncaps = total;
            }
            return true;
        }
        if (anchored && (lo > n || ctx->boff[lo] != start))
            return false;
        size_t mlo = 0, mhi = n;
        while (mlo < mhi) {
            size_t mid = (mlo + mhi + 1) / 2;
            if (ctx->boff[mid] <= max_end_byte) mlo = mid;
            else mhi = mid - 1;
        }
        max_end_unit = mlo;
        start_unit = lo;
    } else {
        inp.nunits = len;
        start_unit = start;
        if (max_end_unit > len)
            max_end_unit = len;
    }

    size_t s = start_unit;
    for (;;) {
        if (!unicode && !anchored && re->pref_len > 0) {
            if (!find_prefix_pos(re, line, len, s, &s))
                return false;
        } else if (s > inp.nunits) {
            return false;
        }
        size_t end = 0;
        size_t caps[ENG_SLOTS];
        bool ok;
        if (re->has_backref)
            ok = match_anchored_bt(re, &inp, s, max_end_unit, posix_longest,
                                   &end, caps);
        else
            ok = match_anchored_nfa(re, ctx, &inp, s, max_end_unit,
                                    posix_longest, &end, caps);
        if (ok) {
            if (unicode) {
                *ms = ctx->boff[s];
                *me = ctx->boff[end];
                if (cs && ce && ncaps) {
                    unsigned total = (unsigned)(re->ncap + 1);
                    if (total > MT_MAX_CAPTURES) total = MT_MAX_CAPTURES;
                    for (unsigned i = 0; i < MT_MAX_CAPTURES; i++) {
                        cs[i] = SIZE_MAX;
                        ce[i] = SIZE_MAX;
                    }
                    for (unsigned i = 0; i < total; i++) {
                        size_t a = caps[2 * i], b = caps[2 * i + 1];
                        if (a != SIZE_MAX && a <= inp.nunits)
                            cs[i] = ctx->boff[a];
                        if (b != SIZE_MAX && b <= inp.nunits)
                            ce[i] = ctx->boff[b];
                    }
                    *ncaps = total;
                }
            } else {
                *ms = s;
                *me = end;
                if (cs && ce && ncaps) {
                    unsigned total = (unsigned)(re->ncap + 1);
                    if (total > MT_MAX_CAPTURES) total = MT_MAX_CAPTURES;
                    for (unsigned i = 0; i < MT_MAX_CAPTURES; i++) {
                        cs[i] = SIZE_MAX;
                        ce[i] = SIZE_MAX;
                    }
                    for (unsigned i = 0; i < total; i++) {
                        size_t a = caps[2 * i], b = caps[2 * i + 1];
                        if (a != SIZE_MAX && a <= len)
                            cs[i] = a;
                        if (b != SIZE_MAX && b <= len)
                            ce[i] = b;
                    }
                    *ncaps = total;
                }
            }
            return true;
        }
        if (anchored || s == inp.nunits)
            return false;
        s++;
    }
}

bool mt_regex_match_at(const struct mt_regex *re, struct mt_regex_ctx *ctx,
                       const char *line, size_t len, size_t start,
                       bool posix_longest, size_t *ms, size_t *me,
                       size_t *cs, size_t *ce, unsigned *ncaps) {
    return mt_regex_match_impl(re, ctx, line, len, start, false, len,
                               posix_longest, ms, me, cs, ce, ncaps);
}

bool mt_regex_match_anchored_at(const struct mt_regex *re,
                                struct mt_regex_ctx *ctx, const char *line,
                                size_t len, size_t anchor, size_t max_end,
                                bool posix_longest, size_t *ms, size_t *me,
                                size_t *cs, size_t *ce, unsigned *ncaps) {
    return mt_regex_match_impl(re, ctx, line, len, anchor, true, max_end,
                               posix_longest, ms, me, cs, ce, ncaps);
}

/* ------------------------------------------------------------------ */
/* Public compile/free helpers                                        */
/* ------------------------------------------------------------------ */

int mt_regex_compile(struct mt_regex **out, const char *pat,
                     enum regex_syntax syntax, bool ci, bool multiline,
                     bool dotall, bool word_regexp, bool line_regexp,
                     bool crlf, char **errmsg) {
    *out = NULL;
    *errmsg = NULL;
    struct mt_regex *re = calloc(1, sizeof(*re));
    if (!re)
        return -1;
    re->ci = ci;
    re->multiline = multiline;
    re->dotall = dotall;
    re->word_regexp = word_regexp;
    re->line_regexp = line_regexp;
    re->crlf = crlf;
    re->syntax = syntax;
    re->unicode = (syntax == MT_SYN_RUST) || mt_locale_utf8();
    re->start_pc = -1;

    struct parser p;
    memset(&p, 0, sizeof(p));
    p.re = re;
    p.pat = pat ? pat : "";
    p.len = strlen(p.pat);
    p.syn = syntax;
    p.ci = ci;
    p.multiline = multiline;
    p.dotall = dotall;
    p.unicode = re->unicode;

    struct eng_node *root = parse_alt(&p);
    if (!root) {
        *errmsg = p.err ? p.err : eng_xstrdup("regex parse error");
        mt_regex_free(re);
        return -1;
    }
    if (p.pos < p.len) {
        perr(&p, "unmatched close parenthesis or unexpected token");
        *errmsg = p.err;
        mt_regex_free(re);
        return -1;
    }
    /* Validate backreferences refer to an existing group. */
    for (size_t i = 0; i < re->nnodes; i++) {
        if (re->nodes[i]->type == N_BACKREF &&
            re->nodes[i]->ref > re->ncap) {
            perr(&p, "invalid backreference");
            *errmsg = p.err;
            mt_regex_free(re);
            return -1;
        }
    }
    /* Apply -x (whole line) or -w (word boundaries) wrappers. */
    if (re->line_regexp) {
        struct eng_node *kids[3];
        kids[0] = eng_node_new(re, re->multiline ? N_BOL : N_ABS_BOL);
        kids[0]->multiline = re->multiline;
        struct eng_node *g = eng_node_new(re, N_GROUP);
        g->cap = -1;
        g->child = root;
        kids[1] = g;
        kids[2] = eng_node_new(re, re->multiline ? N_EOL : N_ABS_EOL);
        kids[2]->multiline = re->multiline;
        root = eng_concat(re, kids, 3);
    } else if (re->word_regexp) {
        struct eng_node *kids[3];
        kids[0] = eng_node_new(re, N_LEFT_NOT_WORD);
        struct eng_node *g = eng_node_new(re, N_GROUP);
        g->cap = -1;
        g->child = root;
        kids[1] = g;
        kids[2] = eng_node_new(re, N_RIGHT_NOT_WORD);
        root = eng_concat(re, kids, 3);
    }
    re->nullable_anywhere = node_nullable_anywhere(root);
    /* Prefix extraction before wrapping with group 0. */
    struct pbuf pb = {0};
    collect_prefix(root, &pb);
    if (pb.n > 0) {
        re->pref = pb.p;
        re->pref_len = pb.n;
        re->pref_ci = re->ci;
    } else {
        free(pb.p);
    }

    /* Wrap in capture group 0. */
    struct eng_node *g0 = eng_node_new(re, N_GROUP);
    g0->cap = 0;
    g0->child = root;
    re->root = g0;

    struct compiler c = { .re = re };
    int match = emit_inst(&c, OP_MATCH);
    if (match < 0) {
        *errmsg = eng_xstrdup("regex parse error: program too large");
        mt_regex_free(re);
        return -1;
    }
    int start = emit_node(&c, g0, match);
    if (start < 0) {
        *errmsg = eng_xstrdup("regex parse error: program too large");
        mt_regex_free(re);
        return -1;
    }
    re->start_pc = start;
    *out = re;
    return 0;
}

void mt_regex_free(struct mt_regex *re) {
    if (!re)
        return;
    for (size_t i = 0; i < re->nnodes; i++) {
        struct eng_node *n = re->nodes[i];
        free(n->kids);
        free(n->uconds);
        for (size_t j = 0; j < n->nlitems; j++) {
            free(n->litems[j].pat);
            free(n->litems[j].pat_ci);
        }
        free(n->litems);
        if (n->gnu_re) {
            regfree((regex_t *)n->gnu_re);
            free(n->gnu_re);
        }
        free(n->name);
        free(n);
    }
    free(re->nodes);
    free(re->prog);
    for (int i = 0; i < MT_MAX_CAPTURES; i++)
        free(re->names[i]);
    free(re->pref);
    free(re);
}

bool mt_regex_has_backref(const struct mt_regex *re) {
    return re ? re->has_backref : false;
}

int mt_regex_group_index(const struct mt_regex *re, const char *name,
                         size_t nlen) {
    if (!re || !name || !nlen)
        return -1;
    for (int i = 1; i <= re->ncap && i < MT_MAX_CAPTURES; i++) {
        const char *nm = re->names[i];
        if (nm && strlen(nm) == nlen && memcmp(nm, name, nlen) == 0)
            return i;
    }
    return -1;
}

char *mt_regex_prefix(const struct mt_regex *re, size_t *len_out,
                      bool *ci_out) {
    if (!re || !re->pref) {
        if (len_out)
            *len_out = 0;
        return NULL;
    }
    if (len_out)
        *len_out = re->pref_len;
    if (ci_out)
        *ci_out = re->pref_ci;
    return eng_xstrdup(re->pref);
}

bool mt_regex_prefix_at_start(const struct mt_regex *re) {
    return re && re->pref && re->pref_len > 0;
}
