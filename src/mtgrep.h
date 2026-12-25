#ifndef MTGREP_H
#define MTGREP_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "platform/mt_atomic.h"
#include "mt_thread.h"
#include "platform/mt_platform.h"

#define MTGREP_VERSION "1.0.0"

enum mt_mode {
    MT_MODE_GREP = 0,
    MT_MODE_RIPGREP = 1
};

enum color_when {
    MT_COLOR_AUTO = 0,
    MT_COLOR_NEVER,
    MT_COLOR_ALWAYS
};

enum binary_mode {
    MT_BIN_SKIP = 0,   /* ripgrep default: no normal output for binary */
    MT_BIN_REPORT = 1, /* grep default: "binary file matches" */
    MT_BIN_TEXT = 2    /* -a / --text */
};

enum regex_syntax {
    MT_SYN_BRE = 0,
    MT_SYN_ERE,
    MT_SYN_RUST,
    MT_SYN_PCRE
};

enum mt_sort_mode {
    MT_SORT_NONE = 0,
    MT_SORT_PATH,
    MT_SORT_MODIFIED,
    MT_SORT_ACCESSED,
    MT_SORT_CREATED
};

struct strvec {
    char **v;
    size_t n;
    size_t cap;
};

struct glob_pat;

struct glob_filter {
    struct glob_pat *pat;
    bool negated;
    bool case_insensitive;
    bool path_mode;
    bool original_path_mode;
};

struct glob_filters {
    struct glob_filter *v;
    size_t n;
    size_t cap;
};

struct type_def {
    char *name;
    char **globs;
    size_t n;
    size_t cap;
    bool builtin;
    bool cleared;
};

struct type_table {
    struct type_def *v;
    size_t n;
    size_t cap;
};

struct options {
    enum mt_mode mode;
    enum regex_syntax syntax;
    enum binary_mode binary;
    enum color_when color;
    bool color_set;
    bool fixed_strings;
    bool ignore_case;
    bool smart_case;
    bool case_sensitive;
    bool invert_match;
    bool word_regexp;
    bool line_regexp;
    bool pcre2;
    bool line_number;
    bool line_number_set;
    bool column;
    bool byte_offset;
    bool only_matching;
    bool count_only;
    bool count_matches;
    bool files_with_matches;
    bool files_without_match;
    bool files_mode;
    bool quiet;
    bool passthru;
    bool include_zero;
    bool max_count_set;
    uint64_t max_count;
    uint64_t before_ctx;
    uint64_t after_ctx;
    bool with_filename;
    bool no_filename;
    bool null_sep;       /* rg -0 / grep -Z */
    bool null_data;      /* grep -z */
    bool text;
    bool binary_search;
    bool recursive;
    bool follow;
    bool hidden;
    bool no_ignore;
    bool require_git;
    bool require_git_set;
    bool ignore_parent;
    bool ignore_global;
    bool one_file_system;
    bool max_filesize_set;
    uint64_t max_filesize;
    uint32_t max_depth;  /* UINT32_MAX unlimited */
    bool max_depth_set;
    uint64_t max_columns;
    bool max_columns_preview;
    bool crlf;
    bool heading;
    bool heading_set;
    bool no_messages;
    bool multiline;
    bool unicode;
    bool block_buffered;
    bool line_buffered;
    int threads;         /* 0 = auto */
    int threads_raw;
    char *context_separator;
    char *field_match_separator;
    char *field_context_separator;
    char *path_separator;
    struct strvec patterns;
    struct strvec ignore_files;
    struct glob_filters globs;
    struct type_table types;
    struct strvec type_includes;
    struct strvec type_excludes;
    struct strvec paths;
    bool implicit_root;
    bool ignore_file_case_insensitive;
    bool glob_case_insensitive;
    bool no_ignore_parent_set;
    bool no_ignore_global_set;
    bool no_require_git_set;
    bool default_path_stdin;
    bool type_list_only;
    bool patterns_specified;
    int unrestricted_count;
    bool grep_dirs_skip;
    int devices_action; /* grep -D: 0=read, 1=skip, 2=recurse */
    bool context_requested;
    bool print_filename;
    bool print_line_number;
    bool display_heading;
    /* replace / diagnostics / engine */
    char *replace;
    bool replace_set;
    bool stats_requested;
    bool debug;
    bool trace;
    bool mmap_force;
    bool mmap_disable;
    bool auto_hybrid_regex;
    bool multiline_dotall;
    /* sorting */
    enum mt_sort_mode sort_mode;
    bool sort_reverse;
    /* hyperlinks / preprocessing / encoding / zip / json */
    char *hyperlink_format;
    char *pre_command;
    char *pre_glob;
    struct glob_filters pre_globs;
    char *encoding;
    bool search_zip;
    bool json_output;
    /* grep-specific filters */
    struct glob_filters grep_includes;
    struct glob_filters grep_excludes;
    struct glob_filters grep_dir_excludes;
    bool initial_tab;
    bool no_context_separator;
    bool vimgrep;
    bool trim;
    bool ignore_vcs;
    bool ignore_dot;
    bool ignore_exclude;
    bool ignore_files_enabled;
    bool stop_on_nonmatch;
    bool max_bytes_set;
    uint64_t max_bytes;
    char *hostname_bin;
    struct strvec color_specs;
    bool pcre2_version_print;
    char *label;
    char *generate_kind;
};

/* util */
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t sz);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);
void *xreallocarray(void *p, size_t n, size_t sz);
char *path_join(const char *a, const char *b);
char *lexical_abs(const char *path);
const char *path_basename(const char *path);
int available_cpus(void);
uint64_t now_monotonic_ns(void);
bool parse_u64_str(const char *s, uint64_t *out);
bool parse_u64_saturate(const char *s, uint64_t *out);
bool parse_u64_range(const char *s, uint64_t minv, uint64_t maxv, uint64_t *out);
bool str_no_upper(const char *s);
void strvec_push(struct strvec *sv, const char *s);
void strvec_push_owned(struct strvec *sv, char *s);
void strvec_free(struct strvec *sv);

/* glob */
void glob_filters_free(struct glob_filters *gf);

/* cli */
struct cli_parse_result {
    bool ok;
    bool exit_requested;
    int exit_code;
    char *error;
    char *help_text;
};
int cli_parse(int argc, char **argv, struct options *opt);
void options_init_defaults(struct options *opt);
void options_free(struct options *opt);
const char *mtgrep_help_text(enum mt_mode mode);
void options_print_type_list(const struct options *opt);

/* types */
const struct type_def *type_find(const struct type_table *t, const char *name);
void type_table_init_builtin(struct type_table *t);
void type_table_free(struct type_table *t);
bool type_rule_matches(const struct type_def *td, const char *rel, size_t rel_len,
                       const char *name, size_t name_len);

/* output */
#define MT_OUT_BUF_CAP (256 * 1024)

struct output_state {
    int fd;
    mt_mutex_t lock;
    bool color;
    enum mt_mode mode;
    enum color_when color_when;
    bool null_sep;
    bool line_buffered;
    atomic_bool pipe_error;
    atomic_bool *stop_flag;
    atomic_uint64_t bytes_printed;
    char *sgr_path;
    char *sgr_line;
    char *sgr_column;
    char *sgr_match;
    char *sgr_highlight;
    char *sgr_sep;
    char *sgr_reset;
};

struct out_buf {
    char *data;
    size_t len;
    size_t cap;
};

void output_init(struct output_state *st, const struct options *opt,
                 atomic_bool *stop_flag);
void output_destroy(struct output_state *st);
void out_buf_init(struct out_buf *b);
void out_buf_free(struct out_buf *b);
void out_buf_flush(struct out_buf *b, struct output_state *st);
void out_buf_maybe_flush(struct out_buf *b, struct output_state *st);
void out_append(struct out_buf *b, struct output_state *st,
                const char *data, size_t len);
void out_append_cstr(struct out_buf *b, struct output_state *st,
                     const char *s);
void out_append_u64(struct out_buf *b, struct output_state *st, uint64_t v);
void out_append_sgr(struct out_buf *b, struct output_state *st,
                    const char *sgr, const char *data, size_t len);
void out_append_sep(struct out_buf *b, struct output_state *st, char sep);

/* regex / matcher */
struct pattern_set;
struct worker_search;

/* stats */
struct worker_stats {
    uint64_t files_opened;
    uint64_t bytes_read;
    uint64_t lines_scanned;
    uint64_t lines_matched;
    uint64_t regex_calls;
    uint64_t prefilter_skips;
    uint64_t dirs_scanned;
    uint64_t work_items;
    uint64_t files_searched;
    uint64_t files_matched;
    uint64_t matches;
    uint64_t json_bytes;
};

/* search */
struct search_ctx {
    const struct options *opt;
    struct pattern_set *ps;
    struct output_state *out;
    atomic_bool *stop;
    atomic_bool *found;
    atomic_bool *had_error;
    struct worker_stats *stats;
    atomic_int *ctx_groups;
    atomic_int *heading_groups;
};

struct search_line_io {
    /* reserved */
    int dummy;
};

struct search_worker;
struct search_worker *search_worker_new(struct search_ctx *ctx);
void search_worker_free(struct search_worker *w);
struct out_buf *search_worker_out(struct search_worker *w);
void search_worker_flush(struct search_worker *w);
void search_output_file_path(struct search_worker *w, const char *path,
                            size_t plen);
int search_preprocessed(struct search_worker *w, const char *fs_path,
                        const char *disp_path, size_t disp_len, bool is_root);
bool search_validate_encoding(const char *enc);
void search_set_hostname_command(const char *cmd);
void print_pcre2_version(void);
int search_file_at(struct search_worker *w, int dirfd, const char *name,
                   const char *disp_path, size_t disp_len, bool is_root);
int search_stdin(struct search_worker *w);
int search_open_fd(struct search_worker *w, int fd,
                   const char *disp_path, size_t disp_len, bool is_stdin);

/* traverse */
int traverse_run(struct options *opt);

extern atomic_bool mtgrep_signal_stop;
extern atomic_int mtgrep_signal_number;

/* process locale (initialized from environment in main) */
void mt_locale_init(void);
bool mt_locale_utf8(void);
bool mt_locale_collate_has_no_rules(void);
int mt_openat_retry(int dirfd, const char *path, int flags);
int mt_open_path_retry(int dirfd, const char *path, int flags);
int mt_stat_path(const char *path, struct stat *st);
bool mt_utf8_decode(const char *s, size_t len, size_t pos,
                    uint32_t *out);
bool mt_utf8_valid(const char *s, size_t len);

#endif
