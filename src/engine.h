#ifndef MTGREP_ENGINE_H
#define MTGREP_ENGINE_H

#include "mtgrep.h"

struct mt_regex;
struct mt_regex_ctx;

/* Compile a pattern with the native regex engine.  On error returns -1 and
 * stores an allocated message in *errmsg. */
int mt_regex_compile(struct mt_regex **out, const char *pat,
                     enum regex_syntax syntax, bool ci, bool multiline,
                     bool dotall, bool word_regexp, bool line_regexp,
                     bool crlf, char **errmsg);
void mt_regex_free(struct mt_regex *re);
bool mt_regex_has_backref(const struct mt_regex *re);
int mt_regex_group_index(const struct mt_regex *re, const char *name,
                         size_t nlen);
char *mt_regex_prefix(const struct mt_regex *re, size_t *len_out,
                      bool *ci_out);
bool mt_regex_prefix_at_start(const struct mt_regex *re);

void mt_regex_ctx_init(struct mt_regex_ctx *ctx);
void mt_regex_ctx_free(struct mt_regex_ctx *ctx);
struct mt_regex_ctx *mt_regex_ctx_new(void);
void mt_regex_ctx_delete(struct mt_regex_ctx *ctx);

bool mt_regex_match_at(const struct mt_regex *re, struct mt_regex_ctx *ctx,
                       const char *line, size_t len, size_t start,
                       bool posix_longest, size_t *ms, size_t *me,
                       size_t *cs, size_t *ce, unsigned *ncaps);
bool mt_regex_match_anchored_at(const struct mt_regex *re,
                                struct mt_regex_ctx *ctx, const char *line,
                                size_t len, size_t anchor, size_t max_end,
                                bool posix_longest, size_t *ms, size_t *me,
                                size_t *cs, size_t *ce, unsigned *ncaps);

#endif
