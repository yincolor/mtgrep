#ifndef MTGREP_REGEX_H
#define MTGREP_REGEX_H

#include "mtgrep.h"

struct mt_regex;
struct mt_regex_ctx;

struct pattern {
    char *orig;
    char *translated;
    char *pref_lit;
    size_t pref_len;
    bool pref_ci;
    bool fixed;
    bool ci;
    bool empty_literal;
    bool word_regexp;
    bool line_regexp;
    bool grep_word;
    bool unicode;
    bool locale_wctype;
    void *code; /* pcre2_code* (PCRE2 path only) */
    struct mt_regex *eng; /* native engine (default path) */
};

struct pattern_set {
    struct pattern *pats;
    size_t n;
    bool fixed;
    bool ci;
    bool word_regexp;
    bool line_regexp;
    enum regex_syntax syntax;
    bool has_upper;
    bool has_mandatory_literal;
    bool posix_longest;
    char *common_pref;
    size_t common_pref_len;
    bool common_pref_ci;
};

struct regex_thread {
    void *match_data;
    void *match_context;
    void *jit_stack;
    int *dfa_ws;
    struct mt_regex_ctx *eng_ctx;
};

#define MT_MAX_CAPTURES 10

/* Compile all patterns; returns 0 on success, -1 on error (errmsg allocated). */
int pattern_set_compile(struct pattern_set *ps, const struct options *opt,
                        char **errmsg);
void pattern_set_free(struct pattern_set *ps);

bool line_has_match(struct pattern_set *ps, struct regex_thread *th,
                    const char *line, size_t len);
/* Find next match at or after start. Returns true and sets [ms,me). */
bool line_find_next(struct pattern_set *ps, struct regex_thread *th,
                    const char *line, size_t len, size_t start,
                    size_t *ms, size_t *me);
bool line_matches_at(struct pattern_set *ps, struct regex_thread *th,
                     const char *line, size_t len, size_t start,
                     size_t *ms, size_t *me);
bool line_find_next_caps(struct pattern_set *ps, struct regex_thread *th,
                         const char *line, size_t len, size_t start,
                         size_t *ms, size_t *me, size_t *cs, size_t *ce,
                         unsigned *ncaps, unsigned *pat_idx);
int pattern_group_index(struct pattern_set *ps, unsigned pat_idx,
                        const char *name, size_t nlen);
void regex_thread_init(struct regex_thread *t);
void regex_thread_free(struct regex_thread *t);

#endif
