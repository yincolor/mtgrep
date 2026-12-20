#include "mtgrep.h"
#include "regex.h"
#include "simd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <iconv.h>
#include <strings.h>
#include <zlib.h>
#include <lzma.h>
#include <dlfcn.h>

#define READ_CHUNK (64 * 1024)
static size_t read_chunk_size(void) {
    static size_t sz = 0;
    if (sz == 0) {
        sz = READ_CHUNK;
        const char *e = getenv("MTGREP_CHUNK_SIZE");
        if (e && *e) {
            unsigned long long v = strtoull(e, NULL, 10);
            if (v >= 4096 && v <= 8 * 1024 * 1024)
                sz = (size_t)v;
        }
    }
    return sz;
}

#define DEFAULT_MEMORY_LIMIT (256ULL * 1024 * 1024)

static size_t memory_limit_from_env(const char *name) {
    static char cached_name[64];
    static size_t cached_val;
    if (cached_name[0] != '\0' && strcmp(cached_name, name) == 0)
        return cached_val;
    unsigned long long v = DEFAULT_MEMORY_LIMIT;
    const char *e = getenv(name);
    if (e && *e) {
        char *end = NULL;
        errno = 0;
        unsigned long long parsed = strtoull(e, &end, 10);
        if (errno == 0 && end && *end == '\0')
            v = parsed;
    }
    if (v < 1024)
        v = 1024;
    if (v > (1ULL << 40))
        v = 1ULL << 40;
    snprintf(cached_name, sizeof(cached_name), "%s", name);
    cached_val = (size_t)v;
    return cached_val;
}

static size_t capture_limit_bytes(void) {
    return memory_limit_from_env("MTGREP_MAX_CAPTURE_BYTES");
}

static size_t decompress_limit_bytes(void) {
    return memory_limit_from_env("MTGREP_MAX_DECOMPRESS_BYTES");
}
#define OUT_BUF_CAP (256 * 1024)

struct match_span {
    size_t s, e;
    unsigned pat;
    unsigned ncaps;
    size_t cs[MT_MAX_CAPTURES];
    size_t ce[MT_MAX_CAPTURES];
};

struct ctx_line {
    char *data;
    size_t len;
    size_t cap;
    uint64_t line_no;
    uint64_t byte_off;
    bool terminated;
};

struct search_worker {
    struct search_ctx *ctx;
    struct out_buf out;
    struct regex_thread rx;
    char *readbuf;
    size_t readcap;
    char *linebuf;
    size_t linecap;
    size_t linelen;
    struct match_span *spans;
    size_t spans_n;
    size_t spans_cap;
    const char *cur_path;
    size_t cur_plen;
    struct ctx_line *ring;
    size_t ring_cap;
    size_t ring_head;
    size_t ring_count;
    /* per-file state */
    uint64_t file_selected;
    uint64_t file_matches;
    uint64_t last_printed_line;
    uint64_t nul_offset;
    uint64_t after_left;
    bool any_output;
    bool heading_printed;
    bool file_emitted;
    bool limit_reached;
    bool had_nul;
    bool skip_binary_grep;
    bool stop_file;
    bool aborted;
    bool file_group_started;
    bool is_explicit_root;
    bool line_terminated;
    bool binary_checked;
    bool binary_error_reported;
    unsigned field_width;
    bool json_begun;
    uint64_t json_bytes;
    uint64_t json_matched_lines;
    uint64_t file_bytes_searched;
    uint64_t byte_limit;
    bool byte_limit_hit;
    bool forced_vimgrep_col;
    uint64_t vimgrep_col;
    bool capture_mode;
    unsigned char *capture_buf;
    size_t capture_len;
    size_t capture_cap;
    size_t capture_limit;
    bool capture_limit_hit;
    size_t decompress_limit;
    uint64_t decompress_len;
    bool decompress_limit_hit;
    bool in_decompress;
};

struct search_worker *search_worker_new(struct search_ctx *ctx) {
    struct search_worker *w = xcalloc(1, sizeof(*w));
    w->ctx = ctx;
    w->capture_limit = capture_limit_bytes();
    w->decompress_limit = decompress_limit_bytes();
    out_buf_init(&w->out);
    regex_thread_init(&w->rx);
    uint64_t bc = ctx->opt ? ctx->opt->before_ctx : 0;
    if (bc > 0) {
        size_t initial = bc < 64 ? (size_t)bc : 64;
        w->ring_cap = initial;
        w->ring = xcalloc(w->ring_cap, sizeof(*w->ring));
    }
    return w;
}

struct out_buf *search_worker_out(struct search_worker *w) {
    return &w->out;
}

static void append_path_sgr(struct search_worker *w, const char *sgr,
                            const char *path, size_t plen);

void search_worker_flush(struct search_worker *w) {
    if (w->ctx && w->ctx->out)
        out_buf_flush(&w->out, w->ctx->out);
}

void search_output_file_path(struct search_worker *w, const char *path,
                             size_t plen) {
    if (atomic_load_explicit(&mtgrep_signal_stop, memory_order_relaxed))
        return;
    struct output_state *ost = w->ctx->out;
    append_path_sgr(w, NULL, path, plen);
    if (ost->null_sep)
        out_append(&w->out, ost, "\0", 1);
    else
        out_append(&w->out, ost, "\n", 1);
    out_buf_maybe_flush(&w->out, ost);
}

void search_worker_free(struct search_worker *w) {
    if (!w)
        return;
    out_buf_free(&w->out);
    regex_thread_free(&w->rx);
    free(w->readbuf);
    free(w->linebuf);
    free(w->spans);
    for (size_t i = 0; i < w->ring_cap; i++)
        free(w->ring[i].data);
    free(w->ring);
    free(w);
}

static void spans_add(struct search_worker *w, size_t s, size_t e,
                      unsigned pat, unsigned ncaps, const size_t *cs,
                      const size_t *ce) {
    if (w->spans_n == w->spans_cap) {
        size_t nc = w->spans_cap ? w->spans_cap * 2 : 16;
        if (nc < w->spans_cap)
            abort();
        w->spans = xreallocarray(w->spans, nc, sizeof(*w->spans));
        w->spans_cap = nc;
    }
    struct match_span *sp = &w->spans[w->spans_n++];
    sp->s = s;
    sp->e = e;
    sp->pat = pat;
    sp->ncaps = ncaps;
    for (unsigned i = 0; i < MT_MAX_CAPTURES; i++) {
        sp->cs[i] = (cs && i < ncaps) ? cs[i] : SIZE_MAX;
        sp->ce[i] = (ce && i < ncaps) ? ce[i] : SIZE_MAX;
    }
    if (cs && ce && ncaps > 0) {
        /* group 0 always mirrors the whole match */
        sp->cs[0] = s;
        sp->ce[0] = e;
    }
}

static void ring_reset(struct search_worker *w) {
    w->ring_head = 0;
    w->ring_count = 0;
}

static void ring_grow(struct search_worker *w, size_t need) {
    uint64_t maxcap64 = w->ctx && w->ctx->opt ? w->ctx->opt->before_ctx : 0;
    size_t maxcap = maxcap64 > SIZE_MAX ? SIZE_MAX : (size_t)maxcap64;
    size_t newcap = w->ring_cap ? w->ring_cap : 1;
    while (newcap < need) {
        if (newcap > SIZE_MAX / 2) {
            newcap = need;
            break;
        }
        newcap *= 2;
    }
    if (newcap > maxcap)
        newcap = maxcap;
    if (newcap < need)
        return;
    struct ctx_line *nr = xcalloc(newcap, sizeof(*nr));
    size_t count = w->ring_count;
    if (w->ring_cap > 0 && count > 0) {
        size_t start = (w->ring_head + w->ring_cap - count) % w->ring_cap;
        for (size_t i = 0; i < count; i++)
            nr[i] = w->ring[(start + i) % w->ring_cap];
    }
    free(w->ring);
    w->ring = nr;
    w->ring_cap = newcap;
    w->ring_count = count;
    w->ring_head = count % newcap;
}

static void ring_push(struct search_worker *w, const char *line, size_t len,
                      uint64_t line_no, uint64_t byte_off) {
    if (w->ring_cap == 0)
        return;
    uint64_t maxcap64 = w->ctx && w->ctx->opt ? w->ctx->opt->before_ctx : 0;
    if (w->ring_count == w->ring_cap && (uint64_t)w->ring_cap < maxcap64) {
        size_t need = w->ring_cap + 1;
        ring_grow(w, need);
    }
    struct ctx_line *cl = &w->ring[w->ring_head];
    if (cl->cap < len + 1) {
        size_t nc = cl->cap ? cl->cap * 2 : len + 64;
        while (nc < len + 1) {
            if (nc > SIZE_MAX / 2)
                abort();
            nc *= 2;
        }
        cl->data = xrealloc(cl->data, nc);
        cl->cap = nc;
    }
    memcpy(cl->data, line, len);
    cl->data[len] = '\0';
    cl->len = len;
    cl->line_no = line_no;
    cl->byte_off = byte_off;
    cl->terminated = w->line_terminated;
    w->ring_head = (w->ring_head + 1) % w->ring_cap;
    if (w->ring_count < w->ring_cap)
        w->ring_count++;
}

static void ensure_linebuf(struct search_worker *w, size_t need) {
    if (w->linecap >= need)
        return;
    size_t nc = w->linecap ? w->linecap : 4096;
    while (nc < need) {
        if (nc > SIZE_MAX / 2) {
            if (need > SIZE_MAX / 2)
                abort();
            nc = need;
            break;
        }
        nc *= 2;
    }
    w->linebuf = xrealloc(w->linebuf, nc);
    w->linecap = nc;
}

static void append_linebuf(struct search_worker *w, const char *p, size_t n) {
    if (n == 0)
        return;
    if (w->linelen > SIZE_MAX - n - 1) {
        fputs("mtgrep: line too long\n", stderr);
        abort();
    }
    ensure_linebuf(w, w->linelen + n + 1);
    memcpy(w->linebuf + w->linelen, p, n);
    w->linelen += n;
}

static void append_num_width_sgr(struct search_worker *w, const char *sgr,
                                 uint64_t v, unsigned width) {
    char tmp[32];
    size_t i = sizeof(tmp);
    do {
        tmp[--i] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    size_t nd = sizeof(tmp) - i;
    if (width > nd) {
        size_t pad = width - nd;
        char spaces[32];
        if (pad > sizeof(spaces))
            pad = sizeof(spaces);
        memset(spaces, ' ', pad);
        out_append(&w->out, w->ctx->out, spaces, pad);
    }
    out_append_sgr(&w->out, w->ctx->out, sgr, tmp + i, nd);
}

static void append_path_sgr(struct search_worker *w, const char *sgr,
                            const char *path, size_t plen) {
    struct output_state *ost = w->ctx->out;
    const struct options *opt = w->ctx->opt;
    char ps = (opt->path_separator && opt->path_separator[0] &&
               opt->path_separator[0] != '/')
                  ? opt->path_separator[0]
                  : 0;
    if (!ps) {
        out_append_sgr(&w->out, ost, sgr, path, plen);
        return;
    }
    bool color = ost->color && sgr;
    if (color)
        out_append_cstr(&w->out, ost, sgr);
    size_t start = 0;
    for (size_t i = 0; i < plen; i++) {
        if (path[i] == '/') {
            if (i > start)
                out_append(&w->out, ost, path + start, i - start);
            out_append(&w->out, ost, &ps, 1);
            start = i + 1;
        }
    }
    if (plen > start)
        out_append(&w->out, ost, path + start, plen - start);
    if (color)
        out_append_cstr(&w->out, ost, ost->sgr_reset ? ost->sgr_reset : "\x1b[0m");
}

static void append_field_sep(struct search_worker *w, bool is_context);

static bool context_mode_active(const struct search_worker *w) {
    const struct options *opt = w->ctx->opt;
    if (opt->quiet || opt->count_only || opt->count_matches ||
        opt->files_with_matches || opt->files_without_match ||
        opt->files_mode || opt->only_matching)
        return false;
    if (opt->before_ctx > 0 || opt->after_ctx > 0)
        return true;
    return opt->mode == MT_MODE_GREP && opt->context_requested;
}

static void ensure_file_group(struct search_worker *w) {
    if (w->ctx->opt->json_output)
        return;
    if (!context_mode_active(w) || w->file_group_started)
        return;
    w->file_group_started = true;
    if (w->ctx->ctx_groups) {
        int old = atomic_fetch_add_explicit(w->ctx->ctx_groups, 1,
                                            memory_order_relaxed);
        if (old > 0 && !w->ctx->opt->no_context_separator) {
            out_append_cstr(&w->out, w->ctx->out,
                            w->ctx->opt->context_separator ? w->ctx->opt->context_separator : "--");
            out_append(&w->out, w->ctx->out, "\n", 1);
        }
    }
}

static void append_record_eol(struct search_worker *w) {
    const struct options *opt = w->ctx->opt;
    if (opt->null_data) {
        out_append(&w->out, w->ctx->out, "\0", 1);
    } else if (opt->crlf && !w->line_terminated) {
        out_append(&w->out, w->ctx->out, "\r\n", 2);
    } else {
        out_append(&w->out, w->ctx->out, "\n", 1);
    }
}

static bool hyperlink_enabled(const struct search_worker *w, bool has_path);
static void emit_hyperlink_url(struct search_worker *w, const char *path,
                               size_t plen, uint64_t line_no, uint64_t col);
static void emit_hyperlink_close(struct search_worker *w);

static void emit_heading(struct search_worker *w, const char *path,
                         size_t plen) {
    struct output_state *ost = w->ctx->out;
    if (w->heading_printed || !w->ctx->opt->print_filename)
        return;
    if (w->ctx->heading_groups) {
        int old = atomic_fetch_add_explicit(w->ctx->heading_groups, 1,
                                            memory_order_relaxed);
        if (old > 0)
            out_append(&w->out, ost, "\n", 1);
    }
    bool link = hyperlink_enabled(w, true);
    if (link)
        emit_hyperlink_url(w, path, plen, 1, 1);
    append_path_sgr(w, ost->sgr_path, path, plen);
    if (link)
        emit_hyperlink_close(w);
    out_append(&w->out, ost, "\n", 1);
    w->heading_printed = true;
    w->file_emitted = true;
}

static void emit_prefix(struct search_worker *w, const char *path,
                        size_t plen, uint64_t line_no, uint64_t col,
                        uint64_t byte_off, bool has_line, bool has_col,
                        bool has_byte, bool is_context) {
    const struct options *opt = w->ctx->opt;
    struct output_state *ost = w->ctx->out;
    if (!path) {
        path = w->cur_path;
        plen = w->cur_plen;
    }
    bool use_heading = opt->display_heading && opt->print_filename;
    if (use_heading && !w->heading_printed)
        emit_heading(w, path, plen);
    bool emit_path = opt->print_filename && !use_heading;
    bool emitted_any = false;
    unsigned fw = (opt->initial_tab && opt->mode == MT_MODE_GREP)
                      ? (w->field_width ? w->field_width : 1)
                      : 0;
    if (hyperlink_enabled(w, emit_path)) {
        emit_hyperlink_url(w, path, plen, has_line ? line_no : 0,
                           has_col ? col : 0);
        append_path_sgr(w, ost->sgr_path, path, plen);
        bool more = has_line || has_col || has_byte;
        if (more)
            append_field_sep(w, is_context);
        if (has_line) {
            append_num_width_sgr(w, ost->sgr_line, line_no, fw);
            if (has_col || has_byte)
                append_field_sep(w, is_context);
        }
        if (has_col) {
            append_num_width_sgr(w, ost->sgr_column, col, 0);
            if (has_byte)
                append_field_sep(w, is_context);
        }
        if (has_byte) {
            append_num_width_sgr(w,
                                 (ost->mode == MT_MODE_RIPGREP
                                      ? ost->sgr_column
                                      : ost->sgr_line),
                                 byte_off, fw);
        }
        emit_hyperlink_close(w);
        append_field_sep(w, is_context);
        emitted_any = true;
        if (emitted_any && opt->initial_tab && opt->mode == MT_MODE_GREP)
            out_append(&w->out, ost, "\t", 1);
        return;
    }
    if (emit_path) {
        append_path_sgr(w, ost->sgr_path, path, plen);
        if (ost->null_sep)
            out_append(&w->out, ost, "\0", 1);
        else
            append_field_sep(w, is_context);
        emitted_any = true;
    }
    if (has_line) {
        append_num_width_sgr(w, ost->sgr_line, line_no, fw);
        append_field_sep(w, is_context);
        emitted_any = true;
    }
    if (has_col) {
        append_num_width_sgr(w, ost->sgr_column, col, 0);
        append_field_sep(w, is_context);
        emitted_any = true;
    }
    if (has_byte) {
        append_num_width_sgr(w,
                             (ost->mode == MT_MODE_RIPGREP ? ost->sgr_column
                                                           : ost->sgr_line),
                             byte_off, fw);
        append_field_sep(w, is_context);
        emitted_any = true;
    }
    if (emitted_any && opt->initial_tab && opt->mode == MT_MODE_GREP)
        out_append(&w->out, ost, "\t", 1);
}

static void emit_content_with_spans(struct search_worker *w, const char *line,
                                    size_t len, size_t nspans, bool color) {
    struct output_state *ost = w->ctx->out;
    if (!color || nspans == 0) {
        out_append(&w->out, ost, line, len);
        return;
    }
    bool use_highlight = ost->sgr_highlight && *ost->sgr_highlight;
    if (use_highlight) {
        size_t pos = 0;
        for (size_t i = 0; i < nspans; i++) {
            size_t s = w->spans[i].s;
            size_t e = w->spans[i].e;
            if (s > len)
                s = len;
            if (e > len)
                e = len;
            if (e < s)
                e = s;
            out_append_cstr(&w->out, ost, ost->sgr_highlight);
            if (s > pos)
                out_append(&w->out, ost, line + pos, s - pos);
            if (e > s || i + 1 < nspans) {
                out_append_cstr(&w->out, ost, ost->sgr_match);
                if (e > s)
                    out_append(&w->out, ost, line + s, e - s);
            }
            pos = e;
        }
        out_append_cstr(&w->out, ost, ost->sgr_highlight);
        if (pos < len)
            out_append(&w->out, ost, line + pos, len - pos);
        out_append_cstr(&w->out, ost,
                        ost->sgr_reset ? ost->sgr_reset : "\x1b[0m");
        return;
    }
    size_t pos = 0;
    for (size_t i = 0; i < nspans; i++) {
        size_t s = w->spans[i].s;
        size_t e = w->spans[i].e;
        if (s > len)
            s = len;
        if (e > len)
            e = len;
        if (e <= s)
            continue;
        if (s > pos)
            out_append(&w->out, ost, line + pos, s - pos);
        out_append_sgr(&w->out, ost, ost->sgr_match, line + s, e - s);
        pos = e;
    }
    if (pos < len)
        out_append(&w->out, ost, line + pos, len - pos);
}

struct jbuf {
    char *p;
    size_t n;
    size_t cap;
};

static void jb_reserve(struct jbuf *j, size_t extra) {
    if (j->n + extra + 1 <= j->cap)
        return;
    size_t nc = j->cap ? j->cap : 256;
    while (nc < j->n + extra + 1)
        nc *= 2;
    j->p = xrealloc(j->p, nc);
    j->cap = nc;
}

static void jb_append(struct jbuf *j, const char *s, size_t n) {
    if (n == 0)
        return;
    if (n > SIZE_MAX - j->n - 1)
        abort();
    jb_reserve(j, n);
    memcpy(j->p + j->n, s, n);
    j->n += n;
    j->p[j->n] = '\0';
}

static void jb_puts(struct jbuf *j, const char *s) {
    jb_append(j, s, strlen(s));
}

static void jb_char(struct jbuf *j, char c) {
    jb_append(j, &c, 1);
}

static void jb_u64(struct jbuf *j, uint64_t v) {
    char tmp[32];
    size_t i = sizeof(tmp);
    do {
        tmp[--i] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    jb_append(j, tmp + i, sizeof(tmp) - i);
}

static bool utf8_valid_bytes(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = s[i];
        if (c < 0x80) {
            i++;
            continue;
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
            return false;
        }
        if (i + need >= n)
            return false;
        for (size_t k = 1; k <= need; k++) {
            unsigned char x = s[i + k];
            if ((x & 0xc0) != 0x80)
                return false;
            cp = (cp << 6) | (x & 0x3f);
        }
        if ((need == 1 && cp < 0x80) ||
            (need == 2 && cp < 0x800) ||
            (need == 3 && cp < 0x10000) ||
            cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
            return false;
        i += need + 1;
    }
    return true;
}

static void json_escape(struct jbuf *j, const char *s, size_t n) {
    static const char hex[] = "0123456789abcdef";
    jb_char(j, '"');
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"': jb_puts(j, "\\\""); break;
        case '\\': jb_puts(j, "\\\\"); break;
        case '\n': jb_puts(j, "\\n"); break;
        case '\r': jb_puts(j, "\\r"); break;
        case '\t': jb_puts(j, "\\t"); break;
        case '\b': jb_puts(j, "\\b"); break;
        case '\f': jb_puts(j, "\\f"); break;
        default:
            if (c < 0x20) {
                char u[7] = {'\\', 'u', '0', '0', hex[c >> 4],
                             hex[c & 15], '\0'};
                jb_puts(j, u);
            } else {
                jb_char(j, (char)c);
            }
            break;
        }
    }
    jb_char(j, '"');
}

static void json_bytes_obj(struct jbuf *j, const char *data, size_t len) {
    if (utf8_valid_bytes((const unsigned char *)data, len)) {
        jb_puts(j, "{\"text\":");
        json_escape(j, data, len);
        jb_char(j, '}');
    } else {
        static const char b64[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        jb_puts(j, "{\"bytes\":\"");
        size_t i = 0;
        while (i + 3 <= len) {
            unsigned v = ((unsigned)(unsigned char)data[i] << 16) |
                         ((unsigned)(unsigned char)data[i + 1] << 8) |
                         (unsigned)(unsigned char)data[i + 2];
            char out[4] = {b64[(v >> 18) & 63], b64[(v >> 12) & 63],
                           b64[(v >> 6) & 63], b64[v & 63]};
            jb_append(j, out, 4);
            i += 3;
        }
        if (i < len) {
            unsigned v = (unsigned)(unsigned char)data[i] << 16;
            if (i + 1 < len)
                v |= (unsigned)(unsigned char)data[i + 1] << 8;
            char out[4];
            out[0] = b64[(v >> 18) & 63];
            out[1] = b64[(v >> 12) & 63];
            out[2] = i + 1 < len ? b64[(v >> 6) & 63] : '=';
            out[3] = '=';
            jb_append(j, out, 4);
        }
        jb_puts(j, "\"}");
    }
}

static void json_append_record(struct search_worker *w, struct jbuf *j) {
    struct output_state *ost = w->ctx->out;
    jb_char(j, '\n');
    out_append(&w->out, ost, j->p, j->n);
    w->json_bytes += (uint64_t)j->n;
    out_buf_maybe_flush(&w->out, ost);
}

static void json_emit_begin(struct search_worker *w, const char *path,
                            size_t plen) {
    if (w->json_begun)
        return;
    w->json_begun = true;
    struct jbuf j = {0};
    jb_puts(&j, "{\"type\":\"begin\",\"data\":{\"path\":");
    json_bytes_obj(&j, path, plen);
    jb_puts(&j, "}}");
    json_append_record(w, &j);
    free(j.p);
}

static void json_emit_replacement(struct search_worker *w, struct jbuf *j,
                                  const struct match_span *sp,
                                  const char *line, size_t len);

static void json_emit_line(struct search_worker *w, const char *path,
                           size_t plen, const char *line, size_t len,
                           uint64_t line_no, uint64_t byte_off,
                           bool has_match, bool is_context) {
    const struct options *opt = w->ctx->opt;
    json_emit_begin(w, path, plen);
    struct jbuf j = {0};
    jb_puts(&j, is_context ? "{\"type\":\"context\",\"data\":{\"path\":"
                           : "{\"type\":\"match\",\"data\":{\"path\":");
    json_bytes_obj(&j, path, plen);
    jb_puts(&j, ",\"lines\":");
    struct jbuf lb = {0};
    if (len > 0)
        jb_append(&lb, line, len);
    if (w->line_terminated) {
        if (opt->null_data)
            jb_char(&lb, '\0');
        else
            jb_char(&lb, '\n');
    }
    json_bytes_obj(&j, lb.p ? lb.p : "", lb.n);
    free(lb.p);
    jb_puts(&j, ",\"line_number\":");
    jb_u64(&j, line_no);
    jb_puts(&j, ",\"absolute_offset\":");
    jb_u64(&j, byte_off);
    jb_puts(&j, ",\"submatches\":[");
    if ((!is_context && !opt->invert_match) || (is_context && has_match)) {
        size_t maxlen = len + (w->line_terminated ? 1u : 0u);
        char *mtmp = NULL;
        const char *mline = line;
        if (maxlen > len) {
            mtmp = (char *)malloc(maxlen);
            if (mtmp) {
                if (len)
                    memcpy(mtmp, line, len);
                mtmp[len] = opt->null_data ? '\0' : '\n';
                mline = mtmp;
            } else {
                maxlen = len;
            }
        }
        for (size_t i = 0; i < w->spans_n; i++) {
            const struct match_span *sp = &w->spans[i];
            size_t s = sp->s > maxlen ? maxlen : sp->s;
            size_t e = sp->e > maxlen ? maxlen : sp->e;
            if (e < s)
                e = s;
            if (i)
                jb_char(&j, ',');
            jb_puts(&j, "{\"match\":");
            json_bytes_obj(&j, mline + s, e - s);
            json_emit_replacement(w, &j, sp, mline, maxlen);
            jb_puts(&j, ",\"start\":");
            jb_u64(&j, (uint64_t)s);
            jb_puts(&j, ",\"end\":");
            jb_u64(&j, (uint64_t)e);
            jb_char(&j, '}');
        }
        free(mtmp);
    }
    (void)has_match;
    jb_puts(&j, "]}}");
    json_append_record(w, &j);
    free(j.p);
}

static void json_emit_end(struct search_worker *w, const char *path,
                          size_t plen, bool matched, uint64_t elapsed_ns) {
    if (!w->json_begun)
        return;
    const struct options *opt = w->ctx->opt;
    struct jbuf j = {0};
    jb_puts(&j, "{\"type\":\"end\",\"data\":{\"path\":");
    json_bytes_obj(&j, path, plen);
    jb_puts(&j, ",\"binary_offset\":");
    if (w->had_nul)
        jb_u64(&j, w->nul_offset);
    else
        jb_puts(&j, "null");
    jb_puts(&j, ",\"stats\":{\"elapsed\":{\"secs\":");
    jb_u64(&j, elapsed_ns / 1000000000ull);
    jb_puts(&j, ",\"nanos\":");
    jb_u64(&j, elapsed_ns % 1000000000ull);
    jb_puts(&j, ",\"human\":\"");
    char human[64];
    snprintf(human, sizeof(human), "%.6fs", (double)elapsed_ns / 1e9);
    jb_puts(&j, human);
    jb_puts(&j, "\"},\"searches\":1,\"searches_with_match\":");
    jb_u64(&j, matched ? 1 : 0);
    jb_puts(&j, ",\"bytes_searched\":");
    uint64_t bsearched = w->file_bytes_searched;
    if (w->had_nul && opt->binary != MT_BIN_TEXT && !opt->null_data &&
        w->nul_offset < bsearched)
        bsearched = w->nul_offset;
    jb_u64(&j, bsearched);
    jb_puts(&j, ",\"bytes_printed\":");
    jb_u64(&j, w->json_bytes);
    jb_puts(&j, ",\"matched_lines\":");
    jb_u64(&j, w->json_matched_lines ? w->json_matched_lines
                                     : w->file_selected);
    jb_puts(&j, ",\"matches\":");
    jb_u64(&j, w->file_matches);
    jb_puts(&j, "}}}");
    if (w->ctx->stats)
        w->ctx->stats->json_bytes += w->json_bytes;
    json_append_record(w, &j);
    free(j.p);
}

static const char *hyperlink_alias(const char *fmt) {
    if (!fmt || !*fmt)
        return NULL;
    if (strcmp(fmt, "none") == 0)
        return NULL;
    if (strcmp(fmt, "default") == 0 || strcmp(fmt, "file") == 0)
        return "file://{host}{path}";
    if (strcmp(fmt, "cursor") == 0)
        return "cursor://file{path}:{line}:{column}";
    if (strcmp(fmt, "grep+") == 0)
        return "grep+://{path}:{line}";
    if (strcmp(fmt, "kitty") == 0)
        return "file://{host}{path}#{line}";
    if (strcmp(fmt, "macvim") == 0)
        return "mvim://open?url=file://{path}&line={line}&column={column}";
    if (strcmp(fmt, "textmate") == 0)
        return "txmt://open?url=file://{path}&line={line}&column={column}";
    if (strcmp(fmt, "vscode") == 0)
        return "vscode://file{path}:{line}:{column}";
    if (strcmp(fmt, "vscode-insiders") == 0)
        return "vscode-insiders://file{path}:{line}:{column}";
    if (strcmp(fmt, "vscodium") == 0)
        return "vscodium://file{path}:{line}:{column}";
    if (strcmp(fmt, "zed") == 0)
        return "zed://file{path}:{line}:{column}";
    return fmt;
}

static pthread_once_t g_host_once = PTHREAD_ONCE_INIT;
static char g_hostname[256];
static const char *g_hostname_cmd;

void search_set_hostname_command(const char *cmd) {
    g_hostname_cmd = cmd;
}

static void host_init(void) {
    g_hostname[0] = '\0';
    if (g_hostname_cmd && *g_hostname_cmd) {
        int pfd[2];
        if (pipe2(pfd, O_CLOEXEC) == 0) {
            pid_t pid = fork();
            if (pid == 0) {
                dup2(pfd[1], STDOUT_FILENO);
                int dn = open("/dev/null", O_RDONLY);
                if (dn >= 0) {
                    dup2(dn, STDIN_FILENO);
                    if (dn > 2)
                        close(dn);
                }
                close(pfd[0]);
                close(pfd[1]);
                execlp(g_hostname_cmd, g_hostname_cmd, (char *)NULL);
                _exit(127);
            }
            if (pid > 0) {
                close(pfd[1]);
                size_t len = 0;
                while (len < sizeof(g_hostname) - 1) {
                    ssize_t n = read(pfd[0], g_hostname + len,
                                     sizeof(g_hostname) - 1 - len);
                    if (n < 0 && errno == EINTR)
                        continue;
                    if (n <= 0)
                        break;
                    len += (size_t)n;
                }
                close(pfd[0]);
                int status = 0;
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                }
                g_hostname[len] = '\0';
                size_t a = 0;
                while (g_hostname[a] == ' ' || g_hostname[a] == '\t' ||
                       g_hostname[a] == '\n' || g_hostname[a] == '\r')
                    a++;
                size_t b = strlen(g_hostname);
                while (b > a && (g_hostname[b - 1] == ' ' ||
                                 g_hostname[b - 1] == '\t' ||
                                 g_hostname[b - 1] == '\n' ||
                                 g_hostname[b - 1] == '\r'))
                    b--;
                memmove(g_hostname, g_hostname + a, b - a);
                g_hostname[b - a] = '\0';
                if (g_hostname[0] != '\0' && WIFEXITED(status) &&
                    WEXITSTATUS(status) == 0)
                    return;
            }
        }
    }
    if (gethostname(g_hostname, sizeof(g_hostname) - 1) != 0)
        g_hostname[0] = '\0';
    g_hostname[sizeof(g_hostname) - 1] = '\0';
}

static void percent_encode_path(struct jbuf *j, const char *s, size_t n) {
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
            c == '~' || c == '/') {
            jb_char(j, (char)c);
        } else {
            char e[3] = {'%', hex[c >> 4], hex[c & 15]};
            jb_append(j, e, 3);
        }
    }
}

static bool hyperlink_enabled(const struct search_worker *w, bool has_path) {
    const struct options *opt = w->ctx->opt;
    const struct output_state *ost = w->ctx->out;
    if (!has_path || !opt->hyperlink_format || !ost->color)
        return false;
    if (ost->null_sep)
        return false;
    return hyperlink_alias(opt->hyperlink_format) != NULL;
}

static void emit_hyperlink_url(struct search_worker *w, const char *path,
                               size_t plen, uint64_t line_no, uint64_t col) {
    const struct options *opt = w->ctx->opt;
    const char *fmt = hyperlink_alias(opt->hyperlink_format);
    if (!fmt)
        return;
    pthread_once(&g_host_once, host_init);
    char *tmp = xstrndup(path, plen);
    char *abs = lexical_abs(tmp);
    free(tmp);
    struct jbuf url = {0};
    const char *wsl = getenv("WSL_DISTRO_NAME");
    for (size_t i = 0; fmt[i]; i++) {
        if (fmt[i] == '{') {
            const char *end = strchr(fmt + i + 1, '}');
            if (end) {
                size_t vl = (size_t)(end - (fmt + i + 1));
                const char *v = fmt + i + 1;
                if (vl == 4 && strncmp(v, "path", 4) == 0) {
                    percent_encode_path(&url, abs, strlen(abs));
                    i = (size_t)(end - fmt);
                    continue;
                }
                if (vl == 4 && strncmp(v, "host", 4) == 0) {
                    jb_puts(&url, g_hostname);
                    i = (size_t)(end - fmt);
                    continue;
                }
                if (vl == 4 && strncmp(v, "line", 4) == 0) {
                    jb_u64(&url, line_no ? line_no : 1);
                    i = (size_t)(end - fmt);
                    continue;
                }
                if (vl == 6 && strncmp(v, "column", 6) == 0) {
                    jb_u64(&url, col ? col : 1);
                    i = (size_t)(end - fmt);
                    continue;
                }
                if (vl == 9 && strncmp(v, "wslprefix", 9) == 0) {
                    if (wsl && *wsl) {
                        jb_puts(&url, "wsl$/");
                        jb_puts(&url, wsl);
                    }
                    i = (size_t)(end - fmt);
                    continue;
                }
            }
        }
        jb_char(&url, fmt[i]);
    }
    free(abs);
    struct output_state *ost = w->ctx->out;
    out_append_cstr(&w->out, ost, "\x1b]8;;");
    if (url.p)
        out_append(&w->out, ost, url.p, url.n);
    out_append_cstr(&w->out, ost, "\x1b\\");
    free(url.p);
}

static void emit_hyperlink_close(struct search_worker *w) {
    out_append_cstr(&w->out, w->ctx->out, "\x1b]8;;\x1b\\");
}

static inline void wbuf_append(struct search_worker *w, const char *p,
                               size_t n) {
    struct out_buf *b = &w->out;
    if (!b->data || b->len + n > b->cap) {
        out_append(b, w->ctx->out, p, n);
        return;
    }
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

static void append_group_bytes(struct search_worker *w,
                               const struct match_span *sp, int idx,
                               const char *line, size_t len) {
    size_t s = SIZE_MAX, e = SIZE_MAX;
    if (idx == 0) {
        s = sp->s;
        e = sp->e;
    } else if (idx > 0 && (unsigned)idx < sp->ncaps &&
               (unsigned)idx < MT_MAX_CAPTURES) {
        s = sp->cs[idx];
        e = sp->ce[idx];
    }
    if (s == SIZE_MAX || e == SIZE_MAX || s > len || e > len || e < s)
        return;
    if (e > s)
        out_append(&w->out, w->ctx->out, line + s, e - s);
}

static int resolve_group(struct search_worker *w, const struct match_span *sp,
                         const char *name, size_t nlen) {
    if (nlen == 0)
        return -1;
    bool digits = true;
    for (size_t i = 0; i < nlen; i++) {
        if (name[i] < '0' || name[i] > '9') {
            digits = false;
            break;
        }
    }
    if (digits) {
        unsigned long v = 0;
        for (size_t i = 0; i < nlen; i++) {
            v = v * 10 + (unsigned long)(name[i] - '0');
            if (v >= MT_MAX_CAPTURES) {
                /* Might still be a named group with numeric name; fall through */
                digits = false;
                break;
            }
        }
        if (digits)
            return (int)v;
    }
    return pattern_group_index(w->ctx->ps, sp->pat, name, nlen);
}

struct sbuf {
    char *p;
    size_t n;
    size_t cap;
};

static void sb_append(struct sbuf *b, const char *s, size_t n) {
    if (n == 0)
        return;
    if (b->n + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 64;
        while (nc < b->n + n + 1)
            nc *= 2;
        b->p = xrealloc(b->p, nc);
        b->cap = nc;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

static void sb_group(struct search_worker *w, const struct match_span *sp,
                     int idx, const char *line, size_t len,
                     struct sbuf *b) {
    size_t s = SIZE_MAX, e = SIZE_MAX;
    if (idx == 0) {
        s = sp->s;
        e = sp->e;
    } else if (idx > 0 && (unsigned)idx < sp->ncaps &&
               (unsigned)idx < MT_MAX_CAPTURES) {
        s = sp->cs[idx];
        e = sp->ce[idx];
    }
    if (s == SIZE_MAX || e == SIZE_MAX || s > len || e > len || e < s)
        return;
    if (e > s)
        sb_append(b, line + s, e - s);
}

static void expand_replacement(struct search_worker *w,
                               const struct match_span *sp, const char *line,
                               size_t len, struct sbuf *b) {
    const struct options *opt = w->ctx->opt;
    const char *repl = opt->replace ? opt->replace : "";
    size_t i = 0;
    while (repl[i]) {
        if (repl[i] != '$') {
            size_t j = i + 1;
            while (repl[j] && repl[j] != '$')
                j++;
            sb_append(b, repl + i, j - i);
            i = j;
            continue;
        }
        if (repl[i + 1] == '$') {
            sb_append(b, "$", 1);
            i += 2;
            continue;
        }
        if (repl[i + 1] == '{') {
            size_t j = i + 2;
            while (repl[j] && repl[j] != '}')
                j++;
            if (repl[j] == '}') {
                int idx = resolve_group(w, sp, repl + i + 2, j - (i + 2));
                if (idx >= 0)
                    sb_group(w, sp, idx, line, len, b);
                i = j + 1;
                continue;
            }
            sb_append(b, "$", 1);
            i++;
            continue;
        }
        size_t j = i + 1;
        while (repl[j] &&
               ((repl[j] >= '0' && repl[j] <= '9') ||
                (repl[j] >= 'A' && repl[j] <= 'Z') ||
                (repl[j] >= 'a' && repl[j] <= 'z') || repl[j] == '_'))
            j++;
        if (j == i + 1) {
            sb_append(b, "$", 1);
            i++;
            continue;
        }
        int idx = resolve_group(w, sp, repl + i + 1, j - (i + 1));
        if (idx >= 0)
            sb_group(w, sp, idx, line, len, b);
        i = j;
    }
}

static void json_emit_replacement(struct search_worker *w, struct jbuf *j,
                                  const struct match_span *sp,
                                  const char *line, size_t len) {
    const struct options *opt = w->ctx->opt;
    if (!opt->replace_set)
        return;
    struct sbuf b = {0};
    expand_replacement(w, sp, line, len, &b);
    jb_puts(j, ",\"replacement\":");
    json_bytes_obj(j, b.p ? b.p : "", b.n);
    free(b.p);
}

static void append_replacement(struct search_worker *w,
                               const struct match_span *sp, const char *line,
                               size_t len, bool color) {
    const struct options *opt = w->ctx->opt;
    struct output_state *ost = w->ctx->out;
    const char *repl = opt->replace ? opt->replace : "";
    if (color)
        out_append_cstr(&w->out, ost, ost->sgr_match);
    size_t i = 0;
    while (repl[i]) {
        if (repl[i] != '$') {
            size_t j = i + 1;
            while (repl[j] && repl[j] != '$')
                j++;
            out_append(&w->out, ost, repl + i, j - i);
            i = j;
            continue;
        }
        if (repl[i + 1] == '$') {
            out_append(&w->out, ost, "$", 1);
            i += 2;
            continue;
        }
        if (repl[i + 1] == '{') {
            size_t j = i + 2;
            while (repl[j] && repl[j] != '}')
                j++;
            if (repl[j] == '}') {
                int idx = resolve_group(w, sp, repl + i + 2, j - (i + 2));
                if (idx >= 0)
                    append_group_bytes(w, sp, idx, line, len);
                i = j + 1;
                continue;
            }
            out_append(&w->out, ost, "$", 1);
            i++;
            continue;
        }
        size_t j = i + 1;
        while (repl[j] &&
               ((repl[j] >= '0' && repl[j] <= '9') ||
                (repl[j] >= 'A' && repl[j] <= 'Z') ||
                (repl[j] >= 'a' && repl[j] <= 'z') || repl[j] == '_'))
            j++;
        if (j == i + 1) {
            out_append(&w->out, ost, "$", 1);
            i++;
            continue;
        }
        int idx = resolve_group(w, sp, repl + i + 1, j - (i + 1));
        if (idx >= 0)
            append_group_bytes(w, sp, idx, line, len);
        i = j;
    }
    if (color)
        out_append_cstr(&w->out, ost,
                        ost->sgr_reset ? ost->sgr_reset : "\x1b[0m");
}

static void emit_replaced_content(struct search_worker *w, const char *line,
                                  size_t len, bool color) {
    struct output_state *ost = w->ctx->out;
    size_t pos = 0;
    for (size_t i = 0; i < w->spans_n; i++) {
        const struct match_span *sp = &w->spans[i];
        size_t s = sp->s > len ? len : sp->s;
        size_t e = sp->e > len ? len : sp->e;
        if (e < s)
            e = s;
        if (s > pos)
            out_append(&w->out, ost, line + pos, s - pos);
        append_replacement(w, sp, line, len, color);
        pos = e;
    }
    if (pos < len)
        out_append(&w->out, ost, line + pos, len - pos);
}

struct ml_rmatch {
    size_t s, e;
};

struct ml_dst {
    unsigned char *data;
    size_t len, cap;
    struct ml_rmatch *rm;
    size_t nrm, rcap;
};

static void line_render_spans(struct search_worker *w, const char *line,
                              size_t len, struct ml_dst *d);
static void mld_free(struct ml_dst *d);
static void ml_emit_line_with_rms(struct search_worker *w,
                                  const unsigned char *data, size_t ls,
                                  size_t ce, const struct ml_dst *d,
                                  const struct ml_rmatch *only, bool color);

static void emit_record_line(struct search_worker *w, const char *path,
                             size_t plen, const char *line, size_t len,
                             uint64_t line_no, uint64_t byte_off,
                             bool has_match, bool is_context) {
    const struct options *opt = w->ctx->opt;
    struct output_state *ost = w->ctx->out;
    if (!path) {
        path = w->cur_path;
        plen = w->cur_plen;
    }
    if (opt->json_output) {
        json_emit_line(w, path, plen, line, len, line_no, byte_off,
                       has_match, is_context);
        w->file_emitted = true;
        return;
    }
    if (opt->vimgrep && has_match && !is_context && !opt->invert_match &&
        w->spans_n > 0) {
        ensure_file_group(w);
        size_t nsp = w->spans_n;
        for (size_t i = 0; i < nsp; i++) {
            const struct match_span *sp = &w->spans[i];
            uint64_t col = (uint64_t)sp->s + 1;
            uint64_t boff = opt->only_matching ? byte_off + (uint64_t)sp->s
                                                : byte_off;
            emit_prefix(w, path, plen, line_no, col, boff, true, true,
                        opt->byte_offset, false);
            if (opt->only_matching) {
                size_t s = sp->s > len ? len : sp->s;
                size_t e = sp->e > len ? len : sp->e;
                if (e > s) {
                    if (ost->color)
                        out_append_sgr(&w->out, ost, ost->sgr_match,
                                       line + s, e - s);
                    else
                        out_append(&w->out, ost, line + s, e - s);
                }
            } else {
                size_t pos = 0;
                for (size_t k = 0; k < nsp; k++) {
                    const struct match_span *sk = &w->spans[k];
                    size_t s = sk->s > len ? len : sk->s;
                    size_t e = sk->e > len ? len : sk->e;
                    if (e <= s)
                        continue;
                    if (s > pos)
                        out_append(&w->out, ost, line + pos, s - pos);
                    if (ost->color && k == i)
                        out_append_sgr(&w->out, ost, ost->sgr_match,
                                       line + s, e - s);
                    else
                        out_append(&w->out, ost, line + s, e - s);
                    pos = e;
                }
                if (pos < len)
                    out_append(&w->out, ost, line + pos, len - pos);
            }
            append_record_eol(w);
            out_buf_maybe_flush(&w->out, ost);
            w->file_emitted = true;
        }
        return;
    }
    if (!ost->color && !is_context && !opt->context_requested &&
        opt->before_ctx == 0 && opt->after_ctx == 0 &&
        opt->max_columns == 0 && !opt->display_heading && !opt->column &&
        !opt->byte_offset && !opt->print_line_number &&
        !opt->replace_set && !opt->initial_tab && !opt->null_data &&
        !opt->trim && !opt->vimgrep &&
        opt->field_match_separator &&
        strcmp(opt->field_match_separator, ":") == 0 &&
        (!opt->path_separator || opt->path_separator[0] == '/')) {
        if (opt->print_filename) {
            wbuf_append(w, path, plen);
            if (ost->null_sep)
                wbuf_append(w, "\0", 1);
            else
                wbuf_append(w, ":", 1);
        }
        wbuf_append(w, line, len);
        if (opt->crlf && !w->line_terminated)
            wbuf_append(w, "\r\n", 2);
        else
            wbuf_append(w, "\n", 1);
        if (ost->line_buffered || w->out.len >= MT_OUT_BUF_CAP)
            out_buf_flush(&w->out, ost);
        w->file_emitted = true;
        return;
    }
    ensure_file_group(w);
    size_t trim_off = 0;
    if (opt->trim) {
        while (trim_off < len &&
               (line[trim_off] == ' ' || line[trim_off] == '\t' ||
                line[trim_off] == '\r' || line[trim_off] == '\n' ||
                line[trim_off] == '\f' || line[trim_off] == '\v'))
            trim_off++;
        line += trim_off;
        len -= trim_off;
        for (size_t si = 0; si < w->spans_n; si++) {
            if (w->spans[si].s >= trim_off)
                w->spans[si].s -= trim_off;
            else
                w->spans[si].s = 0;
            if (w->spans[si].e >= trim_off)
                w->spans[si].e -= trim_off;
            else
                w->spans[si].e = 0;
        }
    }
    if (opt->replace_set && has_match &&
        (!opt->invert_match || is_context)) {
        struct ml_dst rd = {0};
        line_render_spans(w, line, len, &rd);
        if (opt->max_columns > 0 && !is_context &&
            rd.len + (w->line_terminated ? 1u : 0u) > opt->max_columns) {
            bool has_line = opt->print_line_number;
            bool has_col = opt->column && opt->mode == MT_MODE_RIPGREP;
            uint64_t col = 1;
            if (w->spans_n > 0)
                col = (uint64_t)w->spans[0].s + 1;
            emit_prefix(w, path, plen, line_no, col, byte_off, has_line,
                        has_col, opt->byte_offset, is_context);
            if (opt->max_columns_preview) {
                size_t take = rd.len < (size_t)opt->max_columns
                                  ? rd.len
                                  : (size_t)opt->max_columns;
                if (take)
                    out_append(&w->out, ost, (const char *)rd.data, take);
                size_t rem = 0;
                for (size_t i = 0; i < rd.nrm; i++)
                    if (rd.rm[i].s >= (size_t)opt->max_columns)
                        rem++;
                char tailbuf[96];
                snprintf(tailbuf, sizeof(tailbuf),
                         " [... %zu more %s]", rem,
                         rem == 1 ? "match" : "matches");
                out_append_cstr(&w->out, ost, tailbuf);
            } else {
                char tailbuf[96];
                snprintf(tailbuf, sizeof(tailbuf),
                         "[Omitted long line with %zu matches]", rd.nrm);
                out_append_cstr(&w->out, ost, tailbuf);
            }
            append_record_eol(w);
            out_buf_maybe_flush(&w->out, ost);
            w->file_emitted = true;
            mld_free(&rd);
            return;
        }
        {
            bool has_line = opt->print_line_number;
            bool has_col = opt->column && opt->mode == MT_MODE_RIPGREP &&
                           (!is_context || (has_match && w->spans_n > 0));
            uint64_t col = 1;
            if (w->spans_n > 0)
                col = (uint64_t)w->spans[0].s + 1;
            emit_prefix(w, path, plen, line_no, col, byte_off, has_line,
                        has_col, opt->byte_offset, is_context);
            bool color = ost->color &&
                         (!opt->invert_match || is_context);
            if (color)
                ml_emit_line_with_rms(w, rd.data, 0, rd.len, &rd, NULL,
                                      true);
            else if (rd.len)
                out_append(&w->out, ost, (const char *)rd.data, rd.len);
            append_record_eol(w);
            out_buf_maybe_flush(&w->out, ost);
            w->file_emitted = true;
            mld_free(&rd);
            return;
        }
    }
    if (opt->max_columns > 0 &&
        len + (w->line_terminated ? 1u : 0u) > opt->max_columns &&
        !is_context) {
        bool has_line = opt->print_line_number;
        bool has_col = opt->column && opt->mode == MT_MODE_RIPGREP;
        uint64_t col = 1;
        if (has_match && w->spans_n > 0)
            col = (uint64_t)w->spans[0].s + 1;
        emit_prefix(w, path, plen, line_no, col, byte_off, has_line, has_col,
                    opt->byte_offset, is_context);
        if (opt->max_columns_preview) {
            out_append(&w->out, ost, line, opt->max_columns);
            out_append_cstr(&w->out, ost,
                            " [... omitted end of long line]");
        } else {
            out_append_cstr(&w->out, ost, "[Omitted long matching line]");
        }
        append_record_eol(w);
        out_buf_maybe_flush(&w->out, ost);
        w->file_emitted = true;
        return;
    }
    bool has_line = opt->print_line_number;
    bool has_col = opt->column && opt->mode == MT_MODE_RIPGREP &&
                   (!is_context || (has_match && w->spans_n > 0));
    uint64_t col = 1;
    if (has_match && w->spans_n > 0)
        col = (uint64_t)w->spans[0].s + 1;
    emit_prefix(w, path, plen, line_no, col, byte_off, has_line, has_col,
                opt->byte_offset, is_context);
    bool color = ost->color && has_match &&
                 (!opt->invert_match || is_context);
    /* GNU grep includes the line delimiter in the match span for -x -w.
     * Its colored output therefore puts the newline inside the match SGR. */
    bool grep_xw = opt->mode == MT_MODE_GREP && opt->line_regexp &&
                   opt->word_regexp && has_match && !is_context &&
                   !opt->invert_match && !opt->replace_set &&
                   !opt->json_output && !opt->vimgrep &&
                   w->spans_n == 1 && w->spans[0].s == 0 &&
                   w->spans[0].e == len;
    if (grep_xw && color) {
        out_append_cstr(&w->out, ost, ost->sgr_match);
        out_append(&w->out, ost, line, len);
        append_record_eol(w);
        out_append_cstr(&w->out, ost,
                        ost->sgr_reset ? ost->sgr_reset : "\x1b[0m");
        out_buf_maybe_flush(&w->out, ost);
        w->file_emitted = true;
        return;
    }
    if (opt->replace_set && has_match &&
        (!opt->invert_match || is_context)) {
        emit_replaced_content(w, line, len, color);
    } else {
        emit_content_with_spans(w, line, len, color ? w->spans_n : 0, color);
    }
    append_record_eol(w);
    out_buf_maybe_flush(&w->out, ost);
    w->file_emitted = true;
}

static void emit_only_match(struct search_worker *w, const char *path,
                            size_t plen, const char *line, size_t len,
                            uint64_t line_no, uint64_t byte_off) {
    const struct options *opt = w->ctx->opt;
    struct output_state *ost = w->ctx->out;
    if (!path) {
        path = w->cur_path;
        plen = w->cur_plen;
    }
    if (opt->json_output) {
        json_emit_line(w, path, plen, line, len, line_no, byte_off, true,
                       false);
        w->file_emitted = true;
        return;
    }
    ensure_file_group(w);
    if (opt->invert_match) {
        if (opt->mode == MT_MODE_GREP)
            return;
        emit_prefix(w, path, plen, line_no, 1, byte_off,
                    opt->print_line_number,
                    (opt->column || opt->vimgrep) &&
                        opt->mode == MT_MODE_RIPGREP,
                    opt->byte_offset, false);
        out_append(&w->out, ost, line, len);
        append_record_eol(w);
        out_buf_maybe_flush(&w->out, ost);
        w->file_emitted = true;
        return;
    }
    for (size_t i = 0; i < w->spans_n; i++) {
        size_t s = w->spans[i].s, e = w->spans[i].e;
        if (e <= s && opt->mode == MT_MODE_GREP)
            continue;
        uint64_t col = w->forced_vimgrep_col
                           ? w->vimgrep_col
                           : (uint64_t)s + 1;
        uint64_t boff = byte_off + (uint64_t)s;
        emit_prefix(w, path, plen, line_no, col, boff,
                    opt->print_line_number,
                    (opt->column || opt->vimgrep) &&
                        opt->mode == MT_MODE_RIPGREP,
                    opt->byte_offset, false);
        bool grep_xw = opt->mode == MT_MODE_GREP && opt->line_regexp &&
                       opt->word_regexp && !opt->replace_set && s == 0 &&
                       e == len;
        if (grep_xw) {
            /* GNU grep's -x -w match includes the line delimiter, so -o
             * emits that delimiter plus its own record newline. */
            if (ost->color) {
                out_append_cstr(&w->out, ost, ost->sgr_match);
                out_append(&w->out, ost, line + s, e - s);
                append_record_eol(w);
                out_append_cstr(&w->out, ost,
                                ost->sgr_reset ? ost->sgr_reset : "\x1b[0m");
            } else {
                out_append(&w->out, ost, line + s, e - s);
                append_record_eol(w);
            }
            append_record_eol(w);
        } else {
            if (opt->replace_set) {
                append_replacement(w, &w->spans[i], line, len, ost->color);
            } else if (e > s) {
                if (ost->color)
                    out_append_sgr(&w->out, ost, ost->sgr_match, line + s,
                                   e - s);
                else
                    out_append(&w->out, ost, line + s, e - s);
            }
            append_record_eol(w);
        }
        out_buf_maybe_flush(&w->out, ost);
        w->file_emitted = true;
    }
}

static void emit_path_line(struct search_worker *w, const char *path,
                           size_t plen) {
    struct output_state *ost = w->ctx->out;
    append_path_sgr(w, ost->sgr_path, path, plen);
    if (ost->null_sep)
        out_append(&w->out, ost, "\0", 1);
    else
        out_append(&w->out, ost, "\n", 1);
    out_buf_maybe_flush(&w->out, ost);
    w->file_emitted = true;
}

static void append_field_sep(struct search_worker *w, bool is_context) {
    const struct options *opt = w->ctx->opt;
    struct output_state *ost = w->ctx->out;
    if (!is_context && opt->field_match_separator &&
        strcmp(opt->field_match_separator, ":") != 0) {
        out_append_cstr(&w->out, ost, opt->field_match_separator);
        return;
    }
    if (is_context && opt->field_context_separator &&
        strcmp(opt->field_context_separator, "-") != 0) {
        out_append_cstr(&w->out, ost, opt->field_context_separator);
        return;
    }
    out_append_sep(&w->out, ost, is_context ? '-' : ':');
}

static void emit_count_line(struct search_worker *w, const char *path,
                            size_t plen, uint64_t count) {
    const struct options *opt = w->ctx->opt;
    struct output_state *ost = w->ctx->out;
    if (opt->print_filename) {
        append_path_sgr(w, ost->sgr_path, path, plen);
        if (ost->null_sep)
            out_append(&w->out, ost, "\0", 1);
        else if (opt->field_match_separator &&
                 strcmp(opt->field_match_separator, ":") != 0)
            out_append_cstr(&w->out, ost, opt->field_match_separator);
        else
            out_append_sep(&w->out, ost, ':');
    }
    out_append_u64(&w->out, ost, count);
    out_append(&w->out, ost, "\n", 1);
    out_buf_maybe_flush(&w->out, ost);
    w->file_emitted = true;
}

static void maybe_context_separator(struct search_worker *w, uint64_t next_no) {
    const struct options *opt = w->ctx->opt;
    if (opt->json_output)
        return;
    if (opt->before_ctx == 0 && opt->after_ctx == 0) {
        if (!(opt->mode == MT_MODE_GREP && opt->context_requested))
            return;
    }
    if (opt->no_context_separator)
        return;
    if (w->any_output && w->last_printed_line > 0 &&
        next_no > w->last_printed_line + 1) {
        out_append_cstr(&w->out, w->ctx->out,
                        opt->context_separator ? opt->context_separator : "--");
        out_append(&w->out, w->ctx->out, "\n", 1);
    }
}

static void emit_context_ring_line(struct search_worker *w,
                                   const struct ctx_line *cl,
                                   const char *path, size_t plen) {
    bool saved = w->line_terminated;
    w->line_terminated = cl->terminated;
    maybe_context_separator(w, cl->line_no);
    emit_record_line(w, path, plen, cl->data, cl->len, cl->line_no,
                     cl->byte_off, false, true);
    w->line_terminated = saved;
    w->last_printed_line = cl->line_no;
    w->any_output = true;
}

static bool collect_spans(struct search_worker *w, const char *line,
                          size_t len) {
    w->spans_n = 0;
    bool any = false;
    bool prev_nonempty = false;
    size_t pos = 0;
    bool want_caps = w->ctx->opt->replace_set;
    while (pos <= len) {
        size_t ms = 0, me = 0;
        size_t cs[MT_MAX_CAPTURES], ce[MT_MAX_CAPTURES];
        unsigned ncaps = 0, pat_idx = 0;
        bool found;
        if (want_caps) {
            found = line_find_next_caps(w->ctx->ps, &w->rx, line, len, pos,
                                        &ms, &me, cs, ce, &ncaps, &pat_idx);
        } else {
            found = line_find_next(w->ctx->ps, &w->rx, line, len, pos, &ms,
                                   &me);
            if (found) {
                ncaps = 1;
                cs[0] = ms;
                ce[0] = me;
            }
        }
        if (!found)
            break;
        if (ms == me && prev_nonempty && ms == pos) {
            if (ms < len) {
                pos = ms + 1;
                prev_nonempty = false;
                continue;
            }
            break;
        }
        if (ms == me && ms == len && !w->line_terminated)
            break;
        any = true;
        spans_add(w, ms, me, pat_idx, ncaps, cs, ce);
        if (me > ms) {
            prev_nonempty = true;
            pos = me;
        } else {
            prev_nonempty = false;
            if (ms < len)
                pos = ms + 1;
            else
                break;
        }
    }
    return any;
}

static bool line_selected_and_spans(struct search_worker *w, const char *line,
                                    size_t len, bool *has_match_out) {
    const struct options *opt = w->ctx->opt;
    struct output_state *ost = w->ctx->out;
    bool binary_suppress = w->had_nul && opt->binary != MT_BIN_TEXT &&
                           !opt->json_output;
    bool need_spans = !opt->invert_match &&
                      (opt->only_matching || opt->count_matches || opt->column ||
                       opt->replace_set || opt->stats_requested ||
                       opt->json_output || opt->vimgrep ||
                       (ost->color && !binary_suppress));
    bool has = false;
    if (need_spans) {
        has = collect_spans(w, line, len);
    } else {
        w->spans_n = 0;
        has = line_has_match(w->ctx->ps, &w->rx, line, len);
    }
    *has_match_out = has;
    if (w->limit_reached)
        return false;
    return opt->invert_match ? !has : has;
}

static void reset_file_state(struct search_worker *w) {
    w->file_selected = 0;
    w->file_matches = 0;
    w->last_printed_line = 0;
    w->nul_offset = 0;
    w->after_left = 0;
    w->any_output = false;
    w->heading_printed = false;
    w->file_emitted = false;
    w->limit_reached = false;
    w->had_nul = false;
    w->skip_binary_grep = false;
    w->stop_file = false;
    w->aborted = false;
    w->file_group_started = false;
    w->is_explicit_root = false;
    w->line_terminated = true;
    w->binary_checked = false;
    w->binary_error_reported = false;
    w->field_width = 1;
    w->json_begun = false;
    w->json_bytes = 0;
    w->json_matched_lines = 0;
    w->file_bytes_searched = 0;
    w->byte_limit = w->ctx->opt->max_bytes_set
                        ? w->ctx->opt->max_bytes
                        : UINT64_MAX;
    w->byte_limit_hit = (w->byte_limit == 0);
    w->linelen = 0;
    w->forced_vimgrep_col = false;
    w->vimgrep_col = 0;
    w->capture_limit_hit = false;
    w->decompress_limit_hit = false;
    w->decompress_len = 0;
    w->in_decompress = false;
    ring_reset(w);
}

static void finalize_file(struct search_worker *w, const char *path,
                          size_t plen) {
    struct search_ctx *ctx = w->ctx;
    const struct options *opt = ctx->opt;
    struct output_state *ost = ctx->out;
    bool matched = w->file_selected > 0 ||
                   (opt->count_matches && w->file_matches > 0);
    if (w->skip_binary_grep)
        matched = false;
    bool binary_skip_dir = w->had_nul && opt->binary != MT_BIN_TEXT &&
                           opt->mode == MT_MODE_RIPGREP &&
                           opt->binary == MT_BIN_SKIP &&
                           !w->is_explicit_root && !opt->binary_search;
    if (binary_skip_dir)
        matched = false;
    if (ctx->stats && matched)
        ctx->stats->files_matched++;
    if (matched && ctx->found)
        atomic_store_explicit(ctx->found, true, memory_order_relaxed);
    if (w->had_nul && opt->binary != MT_BIN_TEXT && !opt->null_data &&
        w->nul_offset < w->file_bytes_searched && ctx->stats) {
        uint64_t diff = w->file_bytes_searched - w->nul_offset;
        if (ctx->stats->bytes_read >= diff)
            ctx->stats->bytes_read -= diff;
    }
    if (opt->json_output) {
        if (w->json_begun)
            json_emit_end(w, path, plen, matched, 0);
        return;
    }
    if (opt->quiet)
        return;
    if (opt->files_with_matches) {
        if (matched)
            emit_path_line(w, path, plen);
        return;
    }
    if (opt->files_without_match) {
        if (!matched)
            emit_path_line(w, path, plen);
        return;
    }
    if (opt->count_only || opt->count_matches) {
        uint64_t cnt = opt->count_matches ? w->file_matches : w->file_selected;
        if (binary_skip_dir)
            cnt = 0;
        if (opt->mode == MT_MODE_RIPGREP && !opt->include_zero && cnt == 0)
            return;
        emit_count_line(w, path, plen, cnt);
        return;
    }
    if (w->had_nul && opt->binary != MT_BIN_TEXT) {
        if (matched && (opt->mode == MT_MODE_GREP || w->is_explicit_root ||
                        opt->binary_search)) {
            if (opt->mode == MT_MODE_GREP &&
                opt->binary == MT_BIN_REPORT) {
                if (!opt->no_messages)
                    fprintf(stderr, "mtgrep: %.*s: binary file matches\n",
                            (int)plen, path);
            } else if (opt->mode == MT_MODE_RIPGREP &&
                       opt->binary == MT_BIN_SKIP) {
                if (opt->print_filename) {
                    append_path_sgr(w, ost->sgr_path, path, plen);
                    out_append(&w->out, ost, ": ", 2);
                }
                char buf[160];
                int n = snprintf(buf, sizeof(buf),
                                 "binary file matches (found \"\\0\" byte around offset %llu)\n",
                                 (unsigned long long)w->nul_offset);
                if (n > 0)
                    out_append(&w->out, ost, buf,
                               (size_t)n < sizeof(buf) ? (size_t)n
                                                       : sizeof(buf) - 1);
                out_buf_maybe_flush(&w->out, ost);
                w->file_emitted = true;
            }
        }
        return;
    }
}

static bool stop_requested(struct search_ctx *ctx) {
    return atomic_load_explicit(ctx->stop, memory_order_relaxed) ||
           atomic_load_explicit(&mtgrep_signal_stop, memory_order_relaxed);
}

static bool grep_line_encoding_error(struct search_worker *w,
                                     const char *line, size_t len) {
    const struct options *opt = w->ctx->opt;
    if (opt->mode != MT_MODE_GREP || opt->binary == MT_BIN_TEXT ||
        opt->null_data || !mt_locale_utf8())
        return false;
    if (opt->only_matching || opt->count_only || opt->count_matches ||
        opt->files_with_matches || opt->files_without_match ||
        opt->files_mode || opt->quiet || opt->json_output)
        return false;
    return !mt_utf8_valid(line, len);
}

static void report_binary_error(struct search_worker *w) {
    if (w->binary_error_reported)
        return;
    w->binary_error_reported = true;
    const struct options *opt = w->ctx->opt;
    if (opt->no_messages)
        return;
    const char *path = w->cur_path ? w->cur_path : "(standard input)";
    size_t plen = w->cur_path ? w->cur_plen : strlen(path);
    fprintf(stderr, "mtgrep: %.*s: binary file matches\n", (int)plen, path);
}

static int process_line(struct search_worker *w, const char *line, size_t len,
                        uint64_t line_no, uint64_t byte_off) {
    struct search_ctx *ctx = w->ctx;
    const struct options *opt = ctx->opt;
    if (stop_requested(ctx))
        return 2;
    if (ctx->stats)
        ctx->stats->lines_scanned++;
    bool binary_suppress = w->had_nul && opt->binary != MT_BIN_TEXT &&
                           !opt->json_output;
    bool quiet_or_list = opt->quiet || opt->count_only || opt->count_matches ||
                         opt->files_with_matches || opt->files_without_match ||
                         opt->files_mode;
    bool context_enabled = (opt->before_ctx > 0 || opt->after_ctx > 0 ||
                            (opt->mode == MT_MODE_GREP &&
                             opt->context_requested)) &&
                           !quiet_or_list && !opt->only_matching;
    size_t match_len = len;
    if (opt->crlf && !opt->null_data && match_len > 0 &&
        line[match_len - 1] == '\r')
        match_len--;
    bool has_match = false;
    bool selected = false;
    if (!(opt->max_count_set && opt->max_count == 0)) {
        selected = line_selected_and_spans(w, line, match_len, &has_match);
    }
    if (w->limit_reached)
        selected = false;

    bool enc_error = false;
    if (selected) {
        enc_error = grep_line_encoding_error(w, line, len);
        if (enc_error)
            report_binary_error(w);
        w->file_selected++;
        if (ctx->stats) {
            ctx->stats->lines_matched++;
            if (!opt->invert_match)
                ctx->stats->matches += (uint64_t)w->spans_n;
        }
        if (!opt->invert_match)
            w->file_matches += (uint64_t)w->spans_n;
        if (opt->quiet && !opt->json_output) {
            if (ctx->found)
                atomic_store_explicit(ctx->found, true, memory_order_relaxed);
            atomic_store_explicit(ctx->stop, true, memory_order_relaxed);
            return 2;
        }
        if (opt->quiet && opt->json_output) {
            if (ctx->found)
                atomic_store_explicit(ctx->found, true, memory_order_relaxed);
        }
        w->json_matched_lines++;
        if (opt->files_with_matches || opt->files_without_match) {
            w->stop_file = true;
            return 1;
        }
        if (opt->max_count_set && w->file_selected >= opt->max_count) {
            w->limit_reached = true;
        }
        bool suppress = binary_suppress || enc_error || opt->count_only ||
                        opt->count_matches || opt->files_mode || opt->quiet;
        if (!suppress) {
            if (context_enabled) {
                /* emit buffered before-context lines not yet printed */
                if (w->ring_count > 0) {
                    size_t start = (w->ring_head + w->ring_cap - w->ring_count) %
                                   w->ring_cap;
                    for (size_t i = 0; i < w->ring_count; i++) {
                        const struct ctx_line *cl =
                            &w->ring[(start + i) % w->ring_cap];
                        if (cl->line_no <= w->last_printed_line)
                            continue;
                        emit_context_ring_line(w, cl, NULL, 0);
                    }
                }
                maybe_context_separator(w, line_no);
                if (opt->only_matching) {
                    /* not reached (context disabled for only_matching) */
                }
                emit_record_line(w, NULL, 0, line, len, line_no, byte_off,
                                 true, false);
                w->last_printed_line = line_no;
                w->any_output = true;
                w->after_left = opt->after_ctx;
            } else {
                if (opt->only_matching) {
                    emit_only_match(w, NULL, 0, line, len, line_no, byte_off);
                } else {
                    emit_record_line(w, NULL, 0, line, len, line_no, byte_off,
                                     true, false);
                }
            }
        }
        if (context_enabled && opt->before_ctx > 0 && !binary_suppress &&
            !enc_error)
            ring_push(w, line, len, line_no, byte_off);
        if (w->limit_reached) {
            if (opt->after_ctx == 0 && !opt->passthru &&
                !opt->files_mode)
                return 1;
        }
        return 0;
    }

    /* unselected line */
    if (opt->stop_on_nonmatch && w->file_selected > 0)
        return 1;
    bool emitted_after = false;
    if (w->after_left > 0 && !quiet_or_list) {
        if (context_enabled && !binary_suppress &&
            line_no > w->last_printed_line) {
            emit_record_line(w, NULL, 0, line, len, line_no, byte_off, false,
                             true);
            w->last_printed_line = line_no;
            w->any_output = true;
            emitted_after = true;
        }
        w->after_left--;
    }
    if (opt->passthru && !binary_suppress && !quiet_or_list &&
        !opt->only_matching && !emitted_after) {
        emit_record_line(w, NULL, 0, line, len, line_no, byte_off, false,
                         true);
    }
    if (context_enabled && opt->before_ctx > 0 && !binary_suppress)
        ring_push(w, line, len, line_no, byte_off);
    if (w->limit_reached && w->after_left == 0 && !opt->passthru)
        return 1;
    return 0;
}

static void process_chunk(struct search_worker *w, const char *buf,
                          size_t chunk, uint64_t file_off,
                          uint64_t *line_no_p, uint64_t *partial_off_p,
                          bool *stop_p, bool *aborted_p) {
    struct search_ctx *ctx = w->ctx;
    const struct options *opt = ctx->opt;
    bool stop = *stop_p;
    bool aborted = *aborted_p;
    uint64_t line_no = *line_no_p;
    uint64_t partial_off = *partial_off_p;
    int delim = opt->null_data ? '\0' : '\n';
    size_t orig_chunk = chunk;
    if (w->byte_limit_hit) {
        if (ctx->stats && orig_chunk > 0) {
            if (ctx->stats->bytes_read >= orig_chunk)
                ctx->stats->bytes_read -= orig_chunk;
            else
                ctx->stats->bytes_read = 0;
        }
        return;
    }
    if (w->byte_limit != UINT64_MAX) {
        if (chunk > w->byte_limit)
            chunk = (size_t)w->byte_limit;
        w->byte_limit -= chunk;
        if (w->byte_limit == 0)
            w->byte_limit_hit = true;
        if (chunk == 0) {
            if (ctx->stats && orig_chunk > 0) {
                if (ctx->stats->bytes_read >= orig_chunk)
                    ctx->stats->bytes_read -= orig_chunk;
                else
                    ctx->stats->bytes_read = 0;
            }
            return;
        }
    }
    if (ctx->stats && chunk < orig_chunk) {
        size_t excess = orig_chunk - chunk;
        if (ctx->stats->bytes_read >= excess)
            ctx->stats->bytes_read -= excess;
        else
            ctx->stats->bytes_read = 0;
    }
    w->file_bytes_searched += (uint64_t)chunk;
    if (opt->null_data) {
        w->binary_checked = true;
    }
    if (!w->binary_checked) {
        w->binary_checked = true;
        if (opt->binary != MT_BIN_TEXT && !w->had_nul) {
            size_t scan = chunk < READ_CHUNK ? chunk : READ_CHUNK;
            const char *nul = memchr(buf, '\0', scan);
            if (nul) {
                w->had_nul = true;
                w->nul_offset = file_off + (uint64_t)(nul - buf);
                if (opt->mode == MT_MODE_GREP &&
                    opt->binary == MT_BIN_SKIP) {
                    w->skip_binary_grep = true;
                    stop = true;
                    *stop_p = true;
                    *aborted_p = false;
                    *line_no_p = line_no;
                    *partial_off_p = partial_off;
                    return;
                }
            }
        }
    }
    bool quiet_or_list = opt->quiet || opt->count_only || opt->count_matches ||
                         opt->files_with_matches || opt->files_without_match ||
                         opt->files_mode;
    bool binary_passthru_first_line =
        w->had_nul && opt->binary != MT_BIN_TEXT && opt->passthru &&
        !opt->json_output && !quiet_or_list && !opt->only_matching &&
        file_off == 0;
    size_t pos = 0;
    bool fast_skip_eligible =
        ctx->ps && ctx->ps->n == 1 && ctx->ps->pats[0].pref_lit &&
        ctx->ps->pats[0].pref_len > 0 && !opt->invert_match &&
        !opt->passthru && !opt->context_requested &&
        opt->before_ctx == 0 && opt->after_ctx == 0 &&
        !opt->stop_on_nonmatch;
    if (fast_skip_eligible && chunk > 0) {
        const struct pattern *pp = &ctx->ps->pats[0];
        if (!simd_find(buf, chunk, pp->pref_lit, pp->pref_len,
                       pp->pref_ci)) {
            if (w->linelen > 0) {
                const char *nl = memchr(buf, delim, chunk);
                if (!nl) {
                    append_linebuf(w, buf, chunk);
                    pos = chunk;
                } else {
                    size_t seglen = (size_t)(nl - buf);
                    append_linebuf(w, buf, seglen);
                    const char *lp = w->linebuf;
                    size_t ll = w->linelen;
                    uint64_t line_off = partial_off;
                    w->linelen = 0;
                    w->line_terminated = true;
                    int pr = process_line(w, lp, ll, line_no, line_off);
                    if (pr == 2) {
                        aborted = true;
                        stop = true;
                    } else if (pr == 1 || w->stop_file) {
                        stop = true;
                    } else {
                        line_no++;
                        pos = seglen + 1;
                    }
                }
            }
            if (!stop && pos < chunk) {
                const char *last = NULL;
                size_t probe = chunk < 512 ? chunk : 512;
                for (size_t k = 0; k < probe; k++) {
                    if ((unsigned char)buf[chunk - 1 - k] ==
                        (unsigned char)delim) {
                        last = buf + chunk - 1 - k;
                        break;
                    }
                }
                if (!last && chunk > probe) {
                    last = memrchr(buf + pos, delim,
                                   chunk - probe - pos);
                }
                if (last && last >= buf + pos) {
                    size_t upto = (size_t)(last - buf) + 1;
                    if (opt->print_line_number) {
                        size_t nlcount =
                            simd_count_byte(buf + pos, upto - pos,
                                            (unsigned char)delim);
                        line_no += nlcount;
                    }
                    if (upto < chunk) {
                        if (w->linelen == 0)
                            partial_off = file_off + upto;
                        append_linebuf(w, buf + upto, chunk - upto);
                    }
                    pos = chunk;
                    if (ctx->stats)
                        ctx->stats->prefilter_skips++;
                } else {
                    if (w->linelen == 0)
                        partial_off = file_off + pos;
                    append_linebuf(w, buf + pos, chunk - pos);
                    pos = chunk;
                }
            }
        }
    }
    while (pos < chunk && !stop) {
        if (fast_skip_eligible && w->linelen == 0) {
            const struct pattern *pp = &ctx->ps->pats[0];
            const char *cand = simd_find(buf + pos, chunk - pos,
                                         pp->pref_lit, pp->pref_len,
                                         pp->pref_ci);
            if (!cand) {
                const char *last = memrchr(buf + pos, delim,
                                           chunk - pos);
                if (last) {
                    size_t upto = (size_t)(last - buf) + 1;
                    line_no += simd_count_byte(buf + pos, upto - pos,
                                               (unsigned char)delim);
                    if (upto < chunk) {
                        partial_off = file_off + upto;
                        append_linebuf(w, buf + upto, chunk - upto);
                    }
                } else {
                    partial_off = file_off + pos;
                    append_linebuf(w, buf + pos, chunk - pos);
                }
                if (ctx->stats)
                    ctx->stats->prefilter_skips++;
                pos = chunk;
                break;
            }
            size_t coff = (size_t)(cand - buf);
            const char *nl_before = coff > pos
                ? memrchr(buf + pos, delim, coff - pos)
                : NULL;
            size_t line_start = nl_before
                ? (size_t)(nl_before - buf) + 1
                : pos;
            if (line_start > pos)
                line_no += simd_count_byte(buf + pos, line_start - pos,
                                           (unsigned char)delim);
            const char *nl_after = memchr(buf + coff, delim,
                                          chunk - coff);
            if (!nl_after) {
                partial_off = file_off + line_start;
                append_linebuf(w, buf + line_start, chunk - line_start);
                pos = chunk;
                break;
            }
            size_t line_end = (size_t)(nl_after - buf);
            w->line_terminated = true;
            int pr = process_line(w, buf + line_start,
                                  line_end - line_start, line_no,
                                  file_off + line_start);
            if (pr == 2) {
                aborted = true;
                stop = true;
                break;
            }
            if (pr == 1 || w->stop_file) {
                stop = true;
                break;
            }
            line_no++;
            pos = line_end + 1;
            continue;
        }
        const char *nl = memchr(buf + pos, delim, chunk - pos);
        if (nl) {
            size_t seglen = (size_t)(nl - (buf + pos));
            uint64_t line_off;
            const char *lp;
            size_t ll;
            if (w->linelen > 0) {
                append_linebuf(w, buf + pos, seglen);
                lp = w->linebuf;
                ll = w->linelen;
                line_off = partial_off;
                w->linelen = 0;
            } else {
                lp = buf + pos;
                ll = seglen;
                line_off = file_off + pos;
            }
            w->line_terminated = true;
            int pr = process_line(w, lp, ll, line_no, line_off);
            if (pr == 2) {
                aborted = true;
                stop = true;
                break;
            }
            if (pr == 1 || w->stop_file || binary_passthru_first_line) {
                stop = true;
                break;
            }
            line_no++;
            pos += seglen + 1;
        } else {
            if (w->linelen == 0)
                partial_off = file_off + pos;
            append_linebuf(w, buf + pos, chunk - pos);
            pos = chunk;
        }
    }
    *stop_p = stop;
    *aborted_p = aborted;
    *line_no_p = line_no;
    *partial_off_p = partial_off;
}


static int search_fd_internal(struct search_worker *w, int fd, bool close_fd,
                              const char *path, size_t plen, bool is_stdin,
                              bool is_explicit_root, bool allow_nonregular);

struct search_stream {
    uint64_t line_no;
    uint64_t partial_off;
    uint64_t file_off;
    bool stop;
    bool aborted;
};

static void stream_feed(struct search_worker *w, struct search_stream *st,
                        const char *buf, size_t n) {
    if (n == 0 || st->stop || st->aborted)
        return;
    if (stop_requested(w->ctx)) {
        st->aborted = true;
        return;
    }
    size_t orig_n = n;
    if (w->ctx->stats)
        w->ctx->stats->bytes_read += (uint64_t)n;
    if (w->capture_mode) {
        size_t allowed = n;
        if (w->byte_limit != UINT64_MAX) {
            if ((uint64_t)allowed > w->byte_limit)
                allowed = (size_t)w->byte_limit;
            w->byte_limit -= allowed;
            if (w->byte_limit == 0)
                w->byte_limit_hit = true;
        }
        size_t remain = w->capture_len < w->capture_limit
                            ? w->capture_limit - w->capture_len
                            : 0;
        if (allowed > remain) {
            allowed = remain;
            w->capture_limit_hit = true;
        }
        if (w->in_decompress) {
            uint64_t drem = w->decompress_len < w->decompress_limit
                                ? (uint64_t)w->decompress_limit - w->decompress_len
                                : 0;
            if ((uint64_t)allowed > drem) {
                allowed = (size_t)drem;
                w->decompress_limit_hit = true;
            }
            w->decompress_len += allowed;
        }
        if (allowed != orig_n && w->ctx->stats &&
            w->ctx->stats->bytes_read >= orig_n - allowed)
            w->ctx->stats->bytes_read -= (uint64_t)(orig_n - allowed);
        if (allowed) {
            if (w->capture_len + allowed > w->capture_cap) {
                size_t nc = w->capture_cap ? w->capture_cap : 65536;
                while (nc < w->capture_len + allowed)
                    nc *= 2;
                if (nc > w->capture_limit && w->capture_len + allowed <= w->capture_limit)
                    nc = w->capture_limit;
                w->capture_buf = xrealloc(w->capture_buf, nc);
                w->capture_cap = nc;
            }
            memcpy(w->capture_buf + w->capture_len, buf, allowed);
            w->capture_len += allowed;
        }
        st->file_off += (uint64_t)allowed;
        if (w->capture_limit_hit || w->decompress_limit_hit ||
            w->byte_limit_hit)
            st->aborted = true;
        return;
    }
    if (w->in_decompress) {
        uint64_t drem = w->decompress_len < w->decompress_limit
                            ? (uint64_t)w->decompress_limit - w->decompress_len
                            : 0;
        if ((uint64_t)n > drem) {
            n = (size_t)drem;
            w->decompress_limit_hit = true;
            if (w->ctx->stats && w->ctx->stats->bytes_read >= orig_n - n)
                w->ctx->stats->bytes_read -= (uint64_t)(orig_n - n);
        }
        w->decompress_len += n;
        if (w->decompress_limit_hit)
            st->aborted = true;
    }
    if (n == 0)
        return;
    process_chunk(w, buf, n, st->file_off, &st->line_no, &st->partial_off,
                  &st->stop, &st->aborted);
    st->file_off += (uint64_t)n;
}

static void stream_finish(struct search_worker *w, struct search_stream *st,
                          const char *path, size_t plen) {
    if (w->capture_mode)
        return;
    if (!st->aborted && !st->stop && w->linelen > 0) {
        size_t ll = w->linelen;
        w->line_terminated = false;
        int pr = process_line(w, w->linebuf, ll, st->line_no, st->partial_off);
        if (pr == 2)
            st->aborted = true;
        st->line_no++;
    }
    if (!st->aborted)
        finalize_file(w, path, plen);
}

static const char *encoding_iconv_name(const char *enc) {
    if (!enc)
        return "UTF-8";
    if (strcasecmp(enc, "utf-8") == 0 || strcasecmp(enc, "utf8") == 0 ||
        strcasecmp(enc, "utf_8") == 0)
        return "UTF-8";
    if (strcasecmp(enc, "latin1") == 0 ||
        strcasecmp(enc, "iso-8859-1") == 0 ||
        strcasecmp(enc, "iso8859-1") == 0)
        return "ISO-8859-1";
    if (strcasecmp(enc, "windows-1252") == 0 ||
        strcasecmp(enc, "cp1252") == 0)
        return "WINDOWS-1252";
    if (strcasecmp(enc, "utf-16le") == 0 || strcasecmp(enc, "utf16le") == 0)
        return "UTF-16LE";
    if (strcasecmp(enc, "utf-16be") == 0 || strcasecmp(enc, "utf16be") == 0)
        return "UTF-16BE";
    if (strcasecmp(enc, "utf-16") == 0 || strcasecmp(enc, "utf16") == 0)
        return "UTF-16";
    if (strcasecmp(enc, "utf-32le") == 0)
        return "UTF-32LE";
    if (strcasecmp(enc, "utf-32be") == 0)
        return "UTF-32BE";
    if (strcasecmp(enc, "utf-32") == 0)
        return "UTF-32";
    return enc;
}

bool search_validate_encoding(const char *enc) {
    if (!enc || strcasecmp(enc, "none") == 0 ||
        strcasecmp(enc, "auto") == 0)
        return true;
    const char *name = encoding_iconv_name(enc);
    iconv_t cd = iconv_open("UTF-8", name);
    if (cd == (iconv_t)-1)
        return false;
    iconv_close(cd);
    return true;
}

struct enc_plan {
    bool active;
    bool identity;
    const char *iconv_name;
    size_t skip;
};

static void decide_encoding(const struct options *opt,
                            const unsigned char *hdr, size_t hn,
                            struct enc_plan *p) {
    memset(p, 0, sizeof(*p));
    p->iconv_name = "UTF-8";
    if (opt->mode != MT_MODE_RIPGREP)
        return;
    if (opt->encoding && strcasecmp(opt->encoding, "none") == 0)
        return;
    if (opt->encoding && strcasecmp(opt->encoding, "auto") != 0) {
        p->active = true;
        p->iconv_name = encoding_iconv_name(opt->encoding);
        if (strcasecmp(p->iconv_name, "UTF-8") == 0) {
            p->identity = true;
            if (hn >= 3 && hdr[0] == 0xef && hdr[1] == 0xbb &&
                hdr[2] == 0xbf)
                p->skip = 3;
        } else if (strcasecmp(p->iconv_name, "UTF-16LE") == 0) {
            if (hn >= 2 && hdr[0] == 0xff && hdr[1] == 0xfe)
                p->skip = 2;
        } else if (strcasecmp(p->iconv_name, "UTF-16BE") == 0) {
            if (hn >= 2 && hdr[0] == 0xfe && hdr[1] == 0xff)
                p->skip = 2;
        } else if (strcasecmp(p->iconv_name, "UTF-32LE") == 0) {
            if (hn >= 4 && hdr[0] == 0xff && hdr[1] == 0xfe &&
                hdr[2] == 0 && hdr[3] == 0)
                p->skip = 4;
        } else if (strcasecmp(p->iconv_name, "UTF-32BE") == 0) {
            if (hn >= 4 && hdr[0] == 0 && hdr[1] == 0 && hdr[2] == 0xfe &&
                hdr[3] == 0xff)
                p->skip = 4;
        }
        return;
    }
    /* default: auto BOM sniff */
    if (hn >= 4 && hdr[0] == 0xff && hdr[1] == 0xfe && hdr[2] == 0 &&
        hdr[3] == 0) {
        p->active = true;
        p->iconv_name = "UTF-32LE";
        p->skip = 4;
    } else if (hn >= 4 && hdr[0] == 0 && hdr[1] == 0 && hdr[2] == 0xfe &&
               hdr[3] == 0xff) {
        p->active = true;
        p->iconv_name = "UTF-32BE";
        p->skip = 4;
    } else if (hn >= 2 && hdr[0] == 0xff && hdr[1] == 0xfe) {
        p->active = true;
        p->iconv_name = "UTF-16LE";
        p->skip = 2;
    } else if (hn >= 2 && hdr[0] == 0xfe && hdr[1] == 0xff) {
        p->active = true;
        p->iconv_name = "UTF-16BE";
        p->skip = 2;
    } else if (hn >= 3 && hdr[0] == 0xef && hdr[1] == 0xbb &&
               hdr[2] == 0xbf) {
        p->active = true;
        p->identity = true;
        p->skip = 3;
    }
}

static void stream_identity_bytes(struct search_worker *w,
                                  struct search_stream *st, const char *buf,
                                  size_t n, size_t *skip_left) {
    size_t off = 0;
    if (*skip_left > 0) {
        size_t drop = n < *skip_left ? n : *skip_left;
        *skip_left -= drop;
        off = drop;
    }
    if (off < n)
        stream_feed(w, st, buf + off, n - off);
}

static void stream_identity(struct search_worker *w, int fd,
                            const char *initial, size_t initial_len,
                            size_t skip, struct search_stream *st) {
    size_t skip_left = skip;
    if (initial && initial_len)
        stream_identity_bytes(w, st, initial, initial_len, &skip_left);
    char buf[65536];
    while (!st->stop && !st->aborted && !w->byte_limit_hit) {
        if (stop_requested(w->ctx)) {
            st->aborted = true;
            break;
        }
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        stream_identity_bytes(w, st, buf, (size_t)n, &skip_left);
    }
}

static void stream_iconv_feed(struct search_worker *w, struct search_stream *st,
                              iconv_t cd, const char *data, size_t len,
                              size_t *skip_left, char *pending,
                              size_t *pending_len) {
    if (*skip_left > 0) {
        size_t drop = len < *skip_left ? len : *skip_left;
        *skip_left -= drop;
        data += drop;
        len -= drop;
    }
    if (len == 0)
        return;
    char work[65536 + 64];
    size_t total = *pending_len + len;
    if (total > sizeof(work)) {
        /* feed pending separately first */
        if (*pending_len > 0) {
            char *inp = pending;
            size_t inleft = *pending_len;
            char out[65536];
            char *outp = out;
            size_t outleft = sizeof(out);
            while (inleft > 0) {
                size_t r = iconv(cd, &inp, &inleft, &outp, &outleft);
                if (outp > out) {
                    stream_feed(w, st, out, (size_t)(outp - out));
                    outp = out;
                    outleft = sizeof(out);
                }
                if (r == (size_t)-1 && errno == E2BIG)
                    continue;
                if (r == (size_t)-1 && errno == EINVAL)
                    break;
                if (r == (size_t)-1 && errno == EILSEQ) {
                    if (outleft < 3) {
                        stream_feed(w, st, out, (size_t)(outp - out));
                        outp = out;
                        outleft = sizeof(out);
                    }
                    memcpy(outp, "\xef\xbf\xbd", 3);
                    outp += 3;
                    outleft -= 3;
                    inp++;
                    inleft--;
                    continue;
                }
                if (inleft == 0)
                    break;
                break;
            }
            if (outp > out)
                stream_feed(w, st, out, (size_t)(outp - out));
            if (inleft > 0) {
                memmove(pending, inp, inleft);
                *pending_len = inleft;
            } else {
                *pending_len = 0;
            }
        }
        total = *pending_len + len;
        if (total > sizeof(work))
            return;
    }
    if (*pending_len > 0) {
        memcpy(work, pending, *pending_len);
        memcpy(work + *pending_len, data, len);
        *pending_len = 0;
    } else {
        memcpy(work, data, len);
    }
    char *inp = work;
    size_t inleft = total;
    char out[65536];
    char *outp = out;
    size_t outleft = sizeof(out);
    while (inleft > 0) {
        size_t r = iconv(cd, &inp, &inleft, &outp, &outleft);
        if (outp > out) {
            stream_feed(w, st, out, (size_t)(outp - out));
            outp = out;
            outleft = sizeof(out);
        }
        if (r == (size_t)-1 && errno == E2BIG)
            continue;
        if (r == (size_t)-1 && errno == EINVAL)
            break;
        if (r == (size_t)-1 && errno == EILSEQ) {
            if (outleft < 3) {
                stream_feed(w, st, out, (size_t)(outp - out));
                outp = out;
                outleft = sizeof(out);
            }
            memcpy(outp, "\xef\xbf\xbd", 3);
            outp += 3;
            outleft -= 3;
            inp++;
            inleft--;
            continue;
        }
        if (inleft == 0)
            break;
        break;
    }
    if (outp > out)
        stream_feed(w, st, out, (size_t)(outp - out));
    if (inleft > 0) {
        memcpy(pending, inp, inleft);
        *pending_len = inleft;
    }
}

static void stream_iconv(struct search_worker *w, int fd,
                         const char *initial, size_t initial_len,
                         const struct enc_plan *plan,
                         struct search_stream *st, const char *path,
                         size_t plen) {
    iconv_t cd = iconv_open("UTF-8", plan->iconv_name);
    if (cd == (iconv_t)-1) {
        if (!w->ctx->opt->no_messages)
            fprintf(stderr, "mtgrep: %.*s: unsupported encoding '%s'\n",
                    (int)plen, path, plan->iconv_name);
        return;
    }
    size_t skip_left = plan->skip;
    char pending[64];
    size_t pending_len = 0;
    if (initial && initial_len)
        stream_iconv_feed(w, st, cd, initial, initial_len, &skip_left,
                          pending, &pending_len);
    char buf[65536];
    while (!st->stop && !st->aborted && !w->byte_limit_hit &&
           !stop_requested(w->ctx)) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        stream_iconv_feed(w, st, cd, buf, (size_t)n, &skip_left, pending,
                          &pending_len);
    }
    if (!st->stop && !st->aborted) {
        if (pending_len > 0) {
            stream_feed(w, st, "\xef\xbf\xbd", 3);
            pending_len = 0;
        }
        char out[256];
        char *outp = out;
        size_t outleft = sizeof(out);
        iconv(cd, NULL, NULL, &outp, &outleft);
        if (outp > out)
            stream_feed(w, st, out, (size_t)(outp - out));
    }
    iconv_close(cd);
}

static int stream_gzip(struct search_worker *w, int fd,
                       struct search_stream *st) {
    int dfd = dup(fd);
    if (dfd < 0)
        return -1;
    unsigned char sig[2];
    if (pread(fd, sig, sizeof(sig), 0) != (ssize_t)sizeof(sig) ||
        sig[0] != 0x1f || sig[1] != 0x8b) {
        close(dfd);
        return -1;
    }
    gzFile gz = gzdopen(dfd, "rb");
    if (!gz) {
        close(dfd);
        return -1;
    }
    char buf[65536];
    int rc = 0;
    for (;;) {
        if (st->stop || st->aborted || w->byte_limit_hit ||
            stop_requested(w->ctx)) {
            if (stop_requested(w->ctx))
                st->aborted = true;
            break;
        }
        int n = gzread(gz, buf, sizeof(buf));
        if (n < 0) {
            rc = -1;
            break;
        }
        if (n == 0)
            break;
        stream_feed(w, st, buf, (size_t)n);
    }
    gzclose(gz);
    return rc;
}

static int stream_xz(struct search_worker *w, int fd,
                     struct search_stream *st) {
    lzma_stream strm = LZMA_STREAM_INIT;
    if (lzma_stream_decoder(&strm, UINT64_MAX, 0) != LZMA_OK)
        return -1;
    unsigned char in[65536];
    unsigned char out[65536];
    int rc = 0;
    bool eof = false;
    for (;;) {
        if (st->stop || st->aborted || w->byte_limit_hit ||
            stop_requested(w->ctx)) {
            if (stop_requested(w->ctx))
                st->aborted = true;
            break;
        }
        ssize_t n = 0;
        if (!eof) {
            n = read(fd, in, sizeof(in));
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                rc = -1;
                break;
            }
            if (n == 0)
                eof = true;
        }
        strm.next_in = in;
        strm.avail_in = (size_t)(n > 0 ? n : 0);
        lzma_action action = eof ? LZMA_FINISH : LZMA_RUN;
        do {
            strm.next_out = out;
            strm.avail_out = sizeof(out);
            lzma_ret ret = lzma_code(&strm, action);
            size_t have = sizeof(out) - strm.avail_out;
            if (have > 0)
                stream_feed(w, st, (const char *)out, have);
            if (ret == LZMA_STREAM_END) {
                eof = true;
                goto done;
            }
            if (ret != LZMA_OK) {
                rc = -1;
                goto done;
            }
            if (st->stop || st->aborted)
                goto done;
            if (eof && have == 0 && strm.avail_in == 0 && ret == LZMA_OK)
                break;
        } while (strm.avail_in > 0 || eof);
        if (eof)
            break;
    }
done:
    lzma_end(&strm);
    return rc;
}

static int stream_external(struct search_worker *w, int fd,
                           struct search_stream *st, const char *cmd) {
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0)
        return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        if (lseek(fd, 0, SEEK_SET) < 0)
            _exit(127);
        if (dup2(fd, STDIN_FILENO) < 0)
            _exit(127);
        if (dup2(pfd[1], STDOUT_FILENO) < 0)
            _exit(127);
        close(pfd[0]);
        close(pfd[1]);
        execlp(cmd, cmd, "-dc", (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    char buf[65536];
    int rc = 0;
    for (;;) {
        ssize_t n = read(pfd[0], buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            rc = -1;
            break;
        }
        if (n == 0)
            break;
        stream_feed(w, st, buf, (size_t)n);
        if (st->stop || st->aborted || w->byte_limit_hit ||
            stop_requested(w->ctx)) {
            if (stop_requested(w->ctx))
                st->aborted = true;
            break;
        }
    }
    close(pfd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        rc = -1;
    return rc;
}

typedef struct LZ4F_dctx_s LZ4F_dctx;
typedef struct BrotliDecoderStateStruct BrotliDecoderState;

typedef unsigned long LZ4F_errorCode_t;
typedef LZ4F_errorCode_t (*fn_lz4f_create)(LZ4F_dctx **, unsigned);
typedef LZ4F_errorCode_t (*fn_lz4f_free)(LZ4F_dctx *);
typedef size_t (*fn_lz4f_decompress)(LZ4F_dctx *, void *, size_t *, const void *,
                                     size_t *, const void *);
typedef unsigned (*fn_lz4f_iserror)(size_t);
typedef BrotliDecoderState *(*fn_br_create)(void *, void *, void *);
typedef void (*fn_br_destroy)(BrotliDecoderState *);
typedef int (*fn_br_stream)(BrotliDecoderState *, size_t *, const unsigned char **,
                            size_t *, unsigned char **, size_t *);

static int stream_lz4_lib(struct search_worker *w, int fd,
                          struct search_stream *st) {
    void *h = dlopen("liblz4.so.1", RTLD_LAZY);
    if (!h)
        h = dlopen("liblz4.so", RTLD_LAZY);
    if (!h)
        return -2;
    fn_lz4f_create f_create = (fn_lz4f_create)dlsym(h, "LZ4F_createDecompressionContext");
    fn_lz4f_free f_free = (fn_lz4f_free)dlsym(h, "LZ4F_freeDecompressionContext");
    fn_lz4f_decompress f_dec = (fn_lz4f_decompress)dlsym(h, "LZ4F_decompress");
    fn_lz4f_iserror f_iserr = (fn_lz4f_iserror)dlsym(h, "LZ4F_isError");
    if (!f_create || !f_free || !f_dec || !f_iserr) {
        dlclose(h);
        return -2;
    }
    LZ4F_dctx *dctx = NULL;
    if (f_iserr(f_create(&dctx, 100)) || !dctx) {
        dlclose(h);
        return -1;
    }
    unsigned char inbuf[65536];
    unsigned char outbuf[65536];
    size_t have = 0;
    bool eof = false;
    int rc = 0;
    while (!st->stop && !st->aborted && !w->byte_limit_hit &&
           !stop_requested(w->ctx)) {
        if (have == 0 && !eof) {
            ssize_t n = read(fd, inbuf, sizeof(inbuf));
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                rc = -1;
                break;
            }
            if (n == 0)
                eof = true;
            else
                have = (size_t)n;
        }
        if (have == 0)
            break;
        while (have > 0) {
            const unsigned char *src = inbuf;
            size_t src_size = have;
            size_t dst_size = sizeof(outbuf);
            size_t r = f_dec(dctx, outbuf, &dst_size, src, &src_size, NULL);
            if (f_iserr(r)) {
                rc = -1;
                break;
            }
            if (src_size < have) {
                memmove(inbuf, inbuf + src_size, have - src_size);
                have -= src_size;
            } else {
                have = 0;
            }
            if (dst_size > 0)
                stream_feed(w, st, (const char *)outbuf, dst_size);
            if (st->stop || st->aborted || w->byte_limit_hit ||
                stop_requested(w->ctx))
                break;
            if (r == 0)
                break;
            if (src_size == 0 && have == 0)
                break;
        }
        if (rc < 0)
            break;
    }
    f_free(dctx);
    dlclose(h);
    return rc;
}

static int stream_brotli_lib(struct search_worker *w, int fd,
                             struct search_stream *st) {
    void *h = dlopen("libbrotlidec.so.1", RTLD_LAZY);
    if (!h)
        h = dlopen("libbrotlidec.so", RTLD_LAZY);
    if (!h)
        return -2;
    fn_br_create f_create = (fn_br_create)dlsym(h, "BrotliDecoderCreateInstance");
    fn_br_destroy f_destroy = (fn_br_destroy)dlsym(h, "BrotliDecoderDestroyInstance");
    fn_br_stream f_stream = (fn_br_stream)dlsym(h, "BrotliDecoderDecompressStream");
    if (!f_create || !f_destroy || !f_stream) {
        dlclose(h);
        return -2;
    }
    BrotliDecoderState *bs = f_create(NULL, NULL, NULL);
    if (!bs) {
        dlclose(h);
        return -1;
    }
    unsigned char inbuf[65536];
    unsigned char outbuf[65536];
    size_t avail_in = 0;
    const unsigned char *next_in = NULL;
    int rc = 0;
    for (;;) {
        if (st->stop || st->aborted || w->byte_limit_hit ||
            stop_requested(w->ctx))
            break;
        if (avail_in == 0) {
            ssize_t n = read(fd, inbuf, sizeof(inbuf));
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                rc = -1;
                break;
            }
            if (n == 0) {
                if (avail_in == 0)
                    rc = -1;
                break;
            }
            next_in = inbuf;
            avail_in = (size_t)n;
        }
        unsigned char *next_out = outbuf;
        size_t avail_out = sizeof(outbuf);
        size_t total_out = 0;
        int r = f_stream(bs, &avail_in, &next_in, &avail_out, &next_out,
                         &total_out);
        size_t produced = sizeof(outbuf) - avail_out;
        if (produced > 0)
            stream_feed(w, st, (const char *)outbuf, produced);
        if (r == 1)
            break;
        if (r == 0) {
            rc = -1;
            break;
        }
    }
    f_destroy(bs);
    dlclose(h);
    return rc;
}

enum zip_kind { ZIP_NONE = 0, ZIP_GZIP, ZIP_XZ, ZIP_BZIP2, ZIP_ZSTD,
                ZIP_LZ4, ZIP_BROTLI };

static enum zip_kind detect_zip(const unsigned char *h, size_t n,
                                const char *path) {
    if (n >= 2 && h[0] == 0x1f && h[1] == 0x8b)
        return ZIP_GZIP;
    if (n >= 6 && h[0] == 0xfd && h[1] == 0x37 && h[2] == 0x7a &&
        h[3] == 0x58 && h[4] == 0x5a && h[5] == 0x00)
        return ZIP_XZ;
    if (n >= 3 && h[0] == 'B' && h[1] == 'Z' && h[2] == 'h')
        return ZIP_BZIP2;
    if (n >= 4 && h[0] == 0x28 && h[1] == 0xb5 && h[2] == 0x2f &&
        h[3] == 0xfd)
        return ZIP_ZSTD;
    if (n >= 4 && h[0] == 0x04 && h[1] == 0x22 && h[2] == 0x4d &&
        h[3] == 0x18)
        return ZIP_LZ4;
    if (path) {
        size_t pl = strlen(path);
        const char *dot = strrchr(path, '.');
        if (pl >= 3 && strcasecmp(path + pl - 3, ".br") == 0)
            return ZIP_BROTLI;
        if (dot) {
            if (strcasecmp(dot, ".gz") == 0 ||
                strcasecmp(dot, ".tgz") == 0)
                return ZIP_GZIP;
            if (strcasecmp(dot, ".xz") == 0 ||
                strcasecmp(dot, ".txz") == 0)
                return ZIP_XZ;
            if (strcasecmp(dot, ".bz2") == 0 ||
                strcasecmp(dot, ".tbz") == 0 ||
                strcasecmp(dot, ".tbz2") == 0)
                return ZIP_BZIP2;
            if (strcasecmp(dot, ".zst") == 0 ||
                strcasecmp(dot, ".zstd") == 0 ||
                strcasecmp(dot, ".tzst") == 0)
                return ZIP_ZSTD;
            if (strcasecmp(dot, ".lz4") == 0)
                return ZIP_LZ4;
        }
    }
    return ZIP_NONE;
}

int search_preprocessed(struct search_worker *w, const char *fs_path,
                        const char *disp_path, size_t disp_len, bool is_root) {
    const struct options *opt = w->ctx->opt;
    if (!opt->pre_command)
        return -1;
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) {
        if (!opt->no_messages)
            fprintf(stderr, "mtgrep: %s: %s\n", fs_path, strerror(errno));
        atomic_store_explicit(w->ctx->had_error, true, memory_order_relaxed);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        if (!opt->no_messages)
            fprintf(stderr, "mtgrep: %s: %s\n", fs_path, strerror(errno));
        atomic_store_explicit(w->ctx->had_error, true, memory_order_relaxed);
        return -1;
    }
    if (pid == 0) {
        int in = mt_open_path_retry(AT_FDCWD, fs_path, O_RDONLY | O_CLOEXEC);
        if (in < 0)
            in = open("/dev/null", O_RDONLY);
        if (in >= 0) {
            dup2(in, STDIN_FILENO);
            if (in > 2)
                close(in);
        }
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        execl(opt->pre_command, opt->pre_command, fs_path, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    w->cur_path = disp_path;
    w->cur_plen = disp_len;
    reset_file_state(w);
    w->is_explicit_root = is_root;
    int rc = search_fd_internal(w, pfd[0], true, disp_path, disp_len, false,
                                is_root, true);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
        if (!opt->no_messages)
            fprintf(stderr,
                    "mtgrep: %s: preprocessor command could not start: '%s'\n",
                    disp_path, opt->pre_command);
        atomic_store_explicit(w->ctx->had_error, true, memory_order_relaxed);
        return -1;
    }
    return rc;
}


struct ml_matches {
    struct match_span *v;
    size_t n;
    size_t cap;
};

static void ml_add(struct ml_matches *mm, size_t s, size_t e,
                   unsigned pat, unsigned ncaps, const size_t *cs,
                   const size_t *ce) {
    if (mm->n == mm->cap) {
        size_t nc = mm->cap ? mm->cap * 2 : 16;
        mm->v = xreallocarray(mm->v, nc, sizeof(*mm->v));
        mm->cap = nc;
    }
    struct match_span *sp = &mm->v[mm->n++];
    sp->s = s;
    sp->e = e;
    sp->pat = pat;
    sp->ncaps = ncaps;
    for (unsigned i = 0; i < MT_MAX_CAPTURES; i++) {
        sp->cs[i] = (cs && i < ncaps) ? cs[i] : SIZE_MAX;
        sp->ce[i] = (ce && i < ncaps) ? ce[i] : SIZE_MAX;
    }
}

struct line_starts {
    size_t *v;
    size_t n;
    size_t cap;
};

static void ls_push(struct line_starts *ls, size_t v) {
    if (ls->n == ls->cap) {
        size_t nc = ls->cap ? ls->cap * 2 : 256;
        ls->v = xreallocarray(ls->v, nc, sizeof(*ls->v));
        ls->cap = nc;
    }
    ls->v[ls->n++] = v;
}

static size_t ls_line_of(const struct line_starts *ls, size_t pos) {
    size_t lo = 0, hi = ls->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (ls->v[mid] <= pos)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo > 0 ? lo - 1 : 0;
}

static size_t ml_line_content_end(const unsigned char *buf, size_t len,
                                  const struct line_starts *ls, size_t i,
                                  unsigned char delim) {
    size_t start = ls->v[i];
    size_t end;
    if (i + 1 < ls->n)
        end = ls->v[i + 1] > 0 ? ls->v[i + 1] - 1 : start;
    else {
        end = len;
        if (end > 0 && buf[end - 1] == delim)
            end--;
    }
    if (end < start)
        end = start;
    if (end > len)
        end = len;
    return end;
}

static void ml_fill_spans(struct search_worker *w, const struct ml_matches *mm,
                          size_t *mi, size_t line_start, size_t line_end) {
    w->spans_n = 0;
    while (*mi < mm->n && mm->v[*mi].e <= line_start)
        (*mi)++;
    for (size_t j = *mi; j < mm->n && mm->v[j].s < line_end; j++) {
        size_t s = mm->v[j].s < line_start ? line_start : mm->v[j].s;
        size_t e = mm->v[j].e > line_end ? line_end : mm->v[j].e;
        if (e > s)
            spans_add(w, s - line_start, e - line_start, mm->v[j].pat, 0,
                      NULL, NULL);
    }
}

static void ml_free(struct ml_matches *mm, struct line_starts *ls) {
    free(mm->v);
    free(ls->v);
    mm->v = NULL;
    mm->n = mm->cap = 0;
    ls->v = NULL;
    ls->n = ls->cap = 0;
}

/* ---- multiline pattern newline capability (mimics ripgrep RegexMatcher) ---- */

static void ml_set_range(unsigned char set[256], unsigned lo, unsigned hi) {
    if (lo > 255)
        return;
    if (hi > 255)
        hi = 255;
    for (unsigned c = lo; c <= hi; c++)
        set[c] = 1;
}

static void ml_add_escape_to_set(unsigned char set[256], const char **pp,
                                 bool *single, unsigned char *sv) {
    const char *p = *pp; /* points after backslash */
    *single = false;
    if (!*p)
        return;
    char c = *p++;
    switch (c) {
    case 'n': ml_set_range(set, '\n', '\n'); if (single) *sv = '\n'; *single = true; break;
    case 'r': ml_set_range(set, '\r', '\r'); *single = true; *sv = '\r'; break;
    case 't': ml_set_range(set, '\t', '\t'); *single = true; *sv = '\t'; break;
    case 'f': ml_set_range(set, '\f', '\f'); *single = true; *sv = '\f'; break;
    case 'a': ml_set_range(set, 7, 7); *single = true; *sv = 7; break;
    case 'e': ml_set_range(set, 27, 27); *single = true; *sv = 27; break;
    case 'v': ml_set_range(set, 0, 0); ml_set_range(set, '\n', '\r');
              *single = false; break;
    case 's': ml_set_range(set, 0, 0); ml_set_range(set, ' ', ' ');
              ml_set_range(set, '\t', '\r'); *single = false; break;
    case 'S': ml_set_range(set, 0, 255); ml_set_range(set, 0, 0);
              ml_set_range(set, ' ', ' '); ml_set_range(set, '\t', '\r');
              for (unsigned x = 0; x < 256; x++) {
                  if (x == ' ' || (x >= 9 && x <= 13)) set[x] = 0;
              }
              *single = false; break;
    case 'd': ml_set_range(set, '0', '9'); *single = false; break;
    case 'D': ml_set_range(set, 0, 255);
              for (unsigned x = '0'; x <= '9'; x++) set[x] = 0;
              *single = false; break;
    case 'w': ml_set_range(set, '0', '9'); ml_set_range(set, 'A', 'Z');
              ml_set_range(set, 'a', 'z'); ml_set_range(set, '_', '_');
              *single = false; break;
    case 'W': ml_set_range(set, 0, 255);
              for (unsigned x = '0'; x <= '9'; x++) set[x] = 0;
              for (unsigned x = 'A'; x <= 'Z'; x++) set[x] = 0;
              for (unsigned x = 'a'; x <= 'z'; x++) set[x] = 0;
              set['_'] = 0; *single = false; break;
    case 'h': ml_set_range(set, '\t', '\t'); ml_set_range(set, ' ', ' ');
              *single = false; break;
    case 'H': ml_set_range(set, 0, 255);
              set['\t'] = 0; set[' '] = 0;
              *single = false; break;
    case 'R': ml_set_range(set, '\n', '\n'); ml_set_range(set, '\v', '\r');
              *single = false; break;
    case 'N': ml_set_range(set, 0, 255); set['\n'] = 0; *single = false; break;
    case 'x': case 'u': case 'U': case 'o': {
        unsigned long v = 0;
        if (*p == '{') {
            p++;
            while (*p && *p != '}') {
                int d;
                if (*p >= '0' && *p <= '9') d = *p - '0';
                else if (*p >= 'a' && *p <= 'f') d = *p - 'a' + 10;
                else if (*p >= 'A' && *p <= 'F') d = *p - 'A' + 10;
                else break;
                v = v * 16 + (unsigned)d;
                p++;
            }
            if (*p == '}') p++;
        } else if (c == 'o') {
            while (*p >= '0' && *p <= '7') { v = v * 8 + (unsigned)(*p - '0'); p++; }
        } else {
            int nd = (c == 'x' && *p == '{') ? 0 : (c == 'U' ? 8 : (c == 'u' ? 4 : 2));
            if (*p == '{') {
                p++;
                while (*p && *p != '}') {
                    int d;
                    if (*p >= '0' && *p <= '9') d = *p - '0';
                    else if (*p >= 'a' && *p <= 'f') d = *p - 'a' + 10;
                    else if (*p >= 'A' && *p <= 'F') d = *p - 'A' + 10;
                    else break;
                    v = v * 16 + (unsigned)d; p++;
                }
                if (*p == '}') p++;
            } else {
                for (int i = 0; i < nd; i++) {
                    int d;
                    if (*p >= '0' && *p <= '9') d = *p - '0';
                    else if (*p >= 'a' && *p <= 'f') d = *p - 'a' + 10;
                    else if (*p >= 'A' && *p <= 'F') d = *p - 'A' + 10;
                    else break;
                    v = v * 16 + (unsigned)d; p++;
                }
            }
        }
        if (v <= 255) {
            set[v] = 1;
            *single = true;
            *sv = (unsigned char)v;
        }
        break;
    }
    case '0': case '1': case '2': case '3': case '4':
    case '5': case '6': case '7': {
        unsigned long v = (unsigned)(c - '0');
        for (int i = 0; i < 2 && *p >= '0' && *p <= '7'; i++, p++)
            v = v * 8 + (unsigned)(*p - '0');
        if (v <= 255) { set[v] = 1; *single = true; *sv = (unsigned char)v; }
        break;
    }
    case 'p': case 'P':
        ml_set_range(set, 0, 0); ml_set_range(set, '\n', '\n');
        ml_set_range(set, 0x80, 0xff);
        *single = false;
        if (*p == '{') { p++; while (*p && *p != '}') p++; if (*p == '}') p++; }
        else if (*p) p++;
        break;
    case 'c':
        if (*p) {
            unsigned char x = (unsigned char)*p++;
            if (x >= 'a' && x <= 'z') x -= 32;
            unsigned char ctl = (unsigned char)(x ^ 64);
            set[ctl] = 1; *single = true; *sv = ctl;
        }
        break;
    default:
        set[(unsigned char)c] = 1;
        *single = true;
        *sv = (unsigned char)c;
        break;
    }
    *pp = p;
}

static bool ml_class_can_match_newline(const char **pp) {
    const char *p = *pp; /* points after '[' */
    bool neg = false;
    bool first = true;
    unsigned char set[256];
    memset(set, 0, sizeof(set));
    if (*p == '^') { neg = true; p++; }
    while (*p) {
        if (*p == ']' && !first)
            break;
        first = false;
        /* POSIX class [:name:] */
        if (*p == '[' && p[1] == ':') {
            const char *q = p + 2;
            while (*q && *q != ':' && q - p < 32) q++;
            if (q[0] == ':' && q[1] == ']') {
                size_t n = (size_t)(q - (p + 2));
                const char *nm = p + 2;
                bool has_nl = false;
                if ((n == 5 && !memcmp(nm, "space", 5)) ||
                    (n == 5 && !memcmp(nm, "cntrl", 5)) ||
                    (n == 5 && !memcmp(nm, "ascii", 5)))
                    has_nl = true;
                if (has_nl) set['\n'] = 1;
                if (n == 5 && !memcmp(nm, "ascii", 5))
                    for (unsigned x = 0; x < 128; x++) set[x] = 1;
                p = q + 2;
                if (*p == '-') p++; /* ignore range with class */
                continue;
            }
        }
        unsigned char item[256];
        memset(item, 0, sizeof(item));
        bool single = false;
        unsigned char sv = 0;
        const char *after = NULL;
        if (*p == '\\') {
            p++;
            ml_add_escape_to_set(item, &p, &single, &sv);
            after = p;
        } else if (*p == '[' && p[1] == '.') {
            p += 2;
            while (*p && !(p[0] == '.' && p[1] == ']')) {
                if (*p == '\n') item['\n'] = 1;
                p++;
            }
            if (*p) p += 2;
            after = p;
        } else if (*p == '[' && p[1] == '=') {
            p += 2;
            while (*p && !(p[0] == '=' && p[1] == ']')) p++;
            if (*p) p += 2;
            ml_set_range(item, '\n', '\n');
            after = p;
        } else {
            sv = (unsigned char)*p++;
            item[sv] = 1;
            single = true;
            after = p;
        }
        if (single && after && *after == '-' && after[1] != ']' && after[1]) {
            const char *q = after + 1;
            unsigned char item2[256];
            memset(item2, 0, sizeof(item2));
            bool single2 = false;
            unsigned char sv2 = 0;
            if (*q == '\\') {
                q++;
                ml_add_escape_to_set(item2, &q, &single2, &sv2);
            } else {
                sv2 = (unsigned char)*q++;
                item2[sv2] = 1;
                single2 = true;
            }
            if (single2) {
                unsigned lo = sv < sv2 ? sv : sv2;
                unsigned hi = sv < sv2 ? sv2 : sv;
                ml_set_range(item, lo, hi);
                p = q;
            } else {
                for (int i = 0; i < 256; i++) if (item2[i]) item[i] = 1;
                p = q;
            }
        } else {
            for (int i = 0; i < 256; i++) if (item[i]) set[i] = 1;
        }
    }
    if (*p == ']') p++;
    *pp = p;
    bool inner = set['\n'] != 0;
    return neg ? !inner : inner;
}

static bool ml_pattern_can_match_nl(const char *pat, bool fixed, bool dotall) {
    if (!pat)
        return false;
    if (fixed) {
        for (const char *q = pat; *q; q++)
            if (*q == '\n')
                return true;
        return false;
    }
    bool doto = dotall;
    const char *p = pat;
    while (*p) {
        char c = *p++;
        if (c == '\\') {
            if (!*p)
                return false;
            char e = *p++;
            switch (e) {
            case 'Q':
                while (*p && !(p[0] == '\\' && p[1] == 'E')) {
                    if (*p == '\n') return true;
                    p++;
                }
                if (*p == '\\' && p[1] == 'E') p += 2;
                break;
            case 'n': case 's': case 'v': case 'R':
            case 'D': case 'W': case 'H': case 'p': case 'P':
            case 'A': case 'z': case 'Z':
                return true;
            case 'x': case 'u': case 'U': case 'o': case '0':
            case '1': case '2': case '3': case '4':
            case '5': case '6': case '7': case 'c': {
                unsigned char set[256];
                memset(set, 0, sizeof(set));
                bool single = false;
                unsigned char sv = 0;
                const char *q = p - 1; /* points at escape letter */
                if (e >= '1' && e <= '7') {
                    /* octal possibly; for \1 backref in PCRE2 conservative true */
                    const char *r = q;
                    unsigned long v = 0;
                    int cnt = 0;
                    while (cnt < 3 && *r >= '0' && *r <= '7') {
                        v = v * 8 + (unsigned)(*r - '0'); r++; cnt++;
                    }
                    if (cnt == 3 && v <= 255) {
                        p = r;
                        if (v == 0x0A) return true;
                    } else {
                        return true; /* backreference may capture newline */
                    }
                    break;
                }
                ml_add_escape_to_set(set, &q, &single, &sv);
                (void)single;
                p = q;
                if (set['\n']) return true;
                break;
            }
            default:
                if ((unsigned char)e == '\n') return true;
                break;
            }
            continue;
        }
        if (c == '[') {
            if (ml_class_can_match_newline(&p))
                return true;
            continue;
        }
        if (c == '(') {
            if (*p == '?') {
                const char *q = p + 1;
                bool negflag = false;
                while (*q) {
                    if (*q == 's') doto = !negflag;
                    else if (*q == '-') negflag = true;
                    else if (*q == ':' || *q == ')' || *q == '#' ||
                             *q == 'P' || *q == '<' || *q == '=' ||
                             *q == '!' || *q == '(')
                        break;
                    else if (*q >= 'a' && *q <= 'z') { /* ignore other flags */ }
                    else break;
                    q++;
                }
                if (*q == '#') {
                    p = q + 1;
                }
            }
            continue;
        }
        if (c == '.') {
            if (doto)
                return true;
            continue;
        }
        if (c == '^' || c == '$')
            return true;
        if (c == '\n')
            return true;
    }
    return false;
}

static bool ml_pattern_can_match_nul(const char *pat, bool fixed,
                                     bool dotall) {
    if (!pat)
        return false;
    if (fixed)
        return strchr(pat, '\0') != NULL;
    (void)dotall;
    const char *p = pat;
    while (*p) {
        char c = *p++;
        if (c == '\\') {
            if (!*p)
                return false;
            char e = *p++;
            switch (e) {
            case 'D': case 'W': case 'S': case 'H': case 'N':
            case 'P': case 'p':
                return true;
            case 's': case 'd': case 'w': case 'h':
            case 'n': case 'r': case 't': case 'f': case 'a': case 'e':
            case 'v': case 'R':
                break;
            case 'x': case 'u': case 'U': case 'o':
            case '0': case '1': case '2': case '3':
            case '4': case '5': case '6': case '7':
            case 'c': {
                unsigned char set[256];
                memset(set, 0, sizeof(set));
                bool single = false;
                unsigned char sv = 0;
                const char *q = p - 1;
                ml_add_escape_to_set(set, &q, &single, &sv);
                p = q;
                if (set[0])
                    return true;
                break;
            }
            default:
                if ((unsigned char)e == 0)
                    return true;
                break;
            }
            continue;
        }
        if (c == '.')
            return true;
        if (c == '^' || c == '$')
            return true;
        if (c == '[') {
            bool neg = false;
            if (*p == '^') { neg = true; p++; }
            bool has0 = false;
            bool first = true;
            while (*p) {
                if (*p == ']' && !first)
                    break;
                first = false;
                if (*p == '[' && p[1] == ':') {
                    const char *q = p + 2;
                    while (*q && *q != ':' && q - p < 32) q++;
                    if (q[0] == ':' && q[1] == ']') {
                        size_t n = (size_t)(q - (p + 2));
                        const char *nm = p + 2;
                        if ((n == 5 && !memcmp(nm, "cntrl", 5)) ||
                            (n == 5 && !memcmp(nm, "ascii", 5)))
                            has0 = true;
                        p = q + 2;
                        if (*p == '-') p++;
                        continue;
                    }
                }
                unsigned char item[256];
                memset(item, 0, sizeof(item));
                bool single = false;
                unsigned char sv = 0;
                const char *after = NULL;
                if (*p == '\\') {
                    p++;
                    ml_add_escape_to_set(item, &p, &single, &sv);
                    after = p;
                } else {
                    sv = (unsigned char)*p++;
                    item[sv] = 1;
                    single = true;
                    after = p;
                }
                if (single && after && *after == '-' && after[1] != ']' && after[1]) {
                    const char *q = after + 1;
                    unsigned char item2[256];
                    memset(item2, 0, sizeof(item2));
                    bool single2 = false;
                    unsigned char sv2 = 0;
                    if (*q == '\\') {
                        q++;
                        ml_add_escape_to_set(item2, &q, &single2, &sv2);
                    } else {
                        sv2 = (unsigned char)*q++;
                        item2[sv2] = 1;
                        single2 = true;
                    }
                    if (single2) {
                        unsigned lo = sv < sv2 ? sv : sv2;
                        unsigned hi = sv < sv2 ? sv2 : sv;
                        if (lo == 0) item[0] = 1;
                        (void)hi;
                        p = q;
                    } else {
                        if (item2[0]) item[0] = 1;
                        p = q;
                    }
                }
                if (item[0])
                    has0 = true;
            }
            if (*p == ']') p++;
            if (neg ? !has0 : has0)
                return true;
            continue;
        }
        if (c == '\n' || c == '\0')
            return true;
    }
    return false;
}

static bool multiline_pattern_active(const struct search_ctx *ctx) {
    const struct options *opt = ctx->opt;
    if (!ctx->ps || ctx->ps->n == 0)
        return false;
    if (opt->line_regexp)
        return true;
    for (size_t i = 0; i < ctx->ps->n; i++) {
        const struct pattern *p = &ctx->ps->pats[i];
        if (opt->null_data) {
            if (ml_pattern_can_match_nul(p->orig, p->fixed,
                                         opt->multiline_dotall))
                return true;
        } else if (ml_pattern_can_match_nl(p->orig, p->fixed,
                                           opt->multiline_dotall)) {
            return true;
        }
    }
    return false;
}

/* Process a decoded buffer through the ordinary line-oriented pipeline. */
static void search_lines_memory(struct search_worker *w,
                                const unsigned char *buf, size_t len,
                                const char *path, size_t plen) {
    const struct options *opt = w->ctx->opt;
    unsigned char delim = opt->null_data ? '\0' : '\n';
    w->file_bytes_searched = len;
    if (opt->binary != MT_BIN_TEXT && !opt->null_data) {
        size_t scan = len < READ_CHUNK ? len : READ_CHUNK;
        const char *nul = memchr(buf, '\0', scan);
        if (nul) {
            w->had_nul = true;
            w->nul_offset = (uint64_t)(nul - (const char *)buf);
        }
    }
    bool quiet_or_list = opt->quiet || opt->count_only || opt->count_matches ||
                         opt->files_with_matches || opt->files_without_match ||
                         opt->files_mode;
    if (w->had_nul && opt->binary != MT_BIN_TEXT && opt->passthru &&
        !opt->json_output && !quiet_or_list && !opt->only_matching) {
        /* ripgrep's standard printer stops on the first line of a binary
         * file under --passthru; only that line affects match/exit state. */
        const unsigned char *nl = memchr(buf, '\n', len);
        len = nl ? (size_t)(nl - buf) + 1 : len;
    }
    uint64_t line_no = 1;
    size_t pos = 0;
    bool stop = false, aborted = false;
    while (pos < len && !stop) {
        if (stop_requested(w->ctx)) {
            aborted = true;
            break;
        }
        const unsigned char *nl = memchr(buf + pos, delim, len - pos);
        size_t seglen = nl ? (size_t)(nl - (buf + pos)) : len - pos;
        w->line_terminated = nl != NULL;
        int pr = process_line(w, (const char *)buf + pos, seglen, line_no,
                              (uint64_t)pos);
        if (pr == 2) {
            aborted = true;
            stop = true;
            break;
        }
        if (pr == 1 || w->stop_file) {
            stop = true;
            break;
        }
        line_no++;
        if (nl)
            pos += seglen + 1;
        else
            pos = len;
    }
    if (!aborted)
        finalize_file(w, path, plen);
}

/* ---- multiline block rendering helpers ---- */

struct ml_block {
    size_t start, end;
    size_t first, count;
};

struct ml_blocks {
    struct ml_block *v;
    size_t n, cap;
};

static void ml_blocks_add(struct ml_blocks *bs, size_t start, size_t end,
                          size_t first) {
    if (bs->n && bs->v[bs->n - 1].end >= start) {
        if (end > bs->v[bs->n - 1].end)
            bs->v[bs->n - 1].end = end;
        bs->v[bs->n - 1].count++;
        return;
    }
    if (bs->n == bs->cap) {
        size_t nc = bs->cap ? bs->cap * 2 : 16;
        bs->v = xreallocarray(bs->v, nc, sizeof(*bs->v));
        bs->cap = nc;
    }
    bs->v[bs->n++] = (struct ml_block){start, end, first, 1};
}

static void ml_build_blocks(const unsigned char *buf, size_t len,
                            unsigned char delim, const struct line_starts *ls,
                            const struct ml_matches *mm, struct ml_blocks *bs) {
    for (size_t i = 0; i < mm->n; i++) {
        size_t ms = mm->v[i].s, me = mm->v[i].e;
        size_t l0 = ls_line_of(ls, ms < len ? ms : (len ? len - 1 : 0));
        size_t line_start = ls->n ? ls->v[l0] : 0;
        size_t line_end;
        if (me > line_start && me <= len && buf[me - 1] == delim) {
            line_end = me;
        } else {
            size_t q = me;
            while (q < len && buf[q] != delim)
                q++;
            line_end = (q < len) ? q + 1 : len;
        }
        ml_blocks_add(bs, line_start, line_end, i);
    }
}

static void mld_append(struct ml_dst *d, const void *p, size_t n) {
    if (n == 0)
        return;
    if (d->len + n > d->cap) {
        size_t nc = d->cap ? d->cap : 256;
        while (nc < d->len + n)
            nc *= 2;
        d->data = xrealloc(d->data, nc);
        d->cap = nc;
    }
    memcpy(d->data + d->len, p, n);
    d->len += n;
}

static void mld_add_rm(struct ml_dst *d, size_t s, size_t e) {
    if (d->nrm == d->rcap) {
        size_t nc = d->rcap ? d->rcap * 2 : 16;
        d->rm = xreallocarray(d->rm, nc, sizeof(*d->rm));
        d->rcap = nc;
    }
    d->rm[d->nrm].s = s;
    d->rm[d->nrm].e = e;
    d->nrm++;
}

static void mld_free(struct ml_dst *d) {
    free(d->data);
    free(d->rm);
    memset(d, 0, sizeof(*d));
}

static void line_render_spans(struct search_worker *w, const char *line,
                              size_t len, struct ml_dst *d) {
    d->len = 0;
    d->nrm = 0;
    size_t pos = 0;
    for (size_t i = 0; i < w->spans_n; i++) {
        const struct match_span *sp = &w->spans[i];
        size_t s = sp->s > len ? len : sp->s;
        size_t e = sp->e > len ? len : sp->e;
        if (e < s)
            e = s;
        if (s < pos)
            s = pos;
        if (e < pos)
            e = pos;
        if (s > pos)
            mld_append(d, line + pos, s - pos);
        size_t rs = d->len;
        struct sbuf sb = {0};
        expand_replacement(w, sp, line, len, &sb);
        mld_append(d, sb.p, sb.n);
        free(sb.p);
        mld_add_rm(d, rs, d->len);
        pos = e;
    }
    if (len > pos)
        mld_append(d, line + pos, len - pos);
}

static void mld_render(struct search_worker *w, const unsigned char *buf,
                       size_t len, const struct ml_matches *mm,
                       const struct ml_block *b, struct ml_dst *d) {
    d->len = 0;
    d->nrm = 0;
    size_t pos = b->start;
    for (size_t j = 0; j < b->count; j++) {
        const struct match_span *m = &mm->v[b->first + j];
        if (m->s > pos)
            mld_append(d, buf + pos, m->s - pos);
        size_t rs = d->len;
        struct sbuf sb = {0};
        expand_replacement(w, m, (const char *)buf, len, &sb);
        mld_append(d, sb.p, sb.n);
        free(sb.p);
        mld_add_rm(d, rs, d->len);
        pos = m->e;
    }
    if (b->end > pos)
        mld_append(d, buf + pos, b->end - pos);
}

static bool ml_next_line(const unsigned char *data, size_t len,
                         unsigned char delim, size_t *pos, size_t *ls,
                         size_t *le, bool *has_term) {
    if (*pos >= len)
        return false;
    *ls = *pos;
    const unsigned char *nl = memchr(data + *pos, delim, len - *pos);
    if (nl) {
        *le = (size_t)(nl - data) + 1;
        *has_term = true;
    } else {
        *le = len;
        *has_term = false;
    }
    *pos = *le;
    return true;
}

static void ml_emit_line_eol(struct search_worker *w, bool ht) {
    const struct options *opt = w->ctx->opt;
    if (opt->crlf && !opt->null_data) {
        out_append(&w->out, w->ctx->out, "\r\n", 2);
    } else {
        w->line_terminated = ht;
        append_record_eol(w);
    }
}

static void ml_emit_colored_slice(struct search_worker *w,
                                  const unsigned char *data, size_t s,
                                  size_t e, bool color) {
    if (e <= s)
        return;
    struct output_state *ost = w->ctx->out;
    if (color)
        out_append_sgr(&w->out, ost, ost->sgr_match, (const char *)data + s,
                       e - s);
    else
        out_append(&w->out, ost, (const char *)data + s, e - s);
}

static void ml_emit_line_with_rms(struct search_worker *w,
                                  const unsigned char *data, size_t ls,
                                  size_t ce, const struct ml_dst *d,
                                  const struct ml_rmatch *only, bool color) {
    struct output_state *ost = w->ctx->out;
    size_t n = only ? 1 : d->nrm;
    size_t pos = ls;
    bool in_sgr = false;
    for (size_t i = 0; i < n; i++) {
        const struct ml_rmatch *m = only ? only : &d->rm[i];
        if (m->e <= pos || m->s >= ce)
            continue;
        size_t s = m->s > pos ? m->s : pos;
        size_t e = m->e < ce ? m->e : ce;
        if (e <= s)
            continue;
        if (s > pos) {
            if (in_sgr) {
                out_append_cstr(&w->out, ost,
                                ost->sgr_reset ? ost->sgr_reset : "\x1b[0m");
                in_sgr = false;
            }
            out_append(&w->out, ost, (const char *)data + pos, s - pos);
        }
        if (color) {
            if (!in_sgr) {
                out_append_cstr(&w->out, ost, ost->sgr_match);
                in_sgr = true;
            }
            out_append(&w->out, ost, (const char *)data + s, e - s);
        } else {
            out_append(&w->out, ost, (const char *)data + s, e - s);
        }
        pos = e;
    }
    if (in_sgr)
        out_append_cstr(&w->out, ost,
                        ost->sgr_reset ? ost->sgr_reset : "\x1b[0m");
    if (pos < ce)
        out_append(&w->out, ost, (const char *)data + pos, ce - pos);
}

static bool ml_trim_space(unsigned char b, unsigned char delim) {
    if (b == delim)
        return false;
    return b == '\t' || b == '\n' || b == '\v' || b == '\f' ||
           b == '\r' || b == ' ';
}

static void ml_emit_block_normal(struct search_worker *w, const char *path,
                                 size_t plen, uint64_t block_line,
                                 uint64_t block_abs, const struct ml_dst *d,
                                 size_t orig_matches) {
    const struct options *opt = w->ctx->opt;
    struct output_state *ost = w->ctx->out;
    unsigned char delim = opt->null_data ? '\0' : '\n';
    ensure_file_group(w);
    size_t pos = 0, ls, le;
    bool ht;
    uint64_t li = 0;
    while (ml_next_line(d->data, d->len, delim, &pos, &ls, &le, &ht)) {
        size_t ce = ht ? le - 1 : le;
        if (opt->crlf && !opt->null_data && ce > ls &&
            d->data[ce - 1] == '\r')
            ce--;
        size_t cs = ls;
        if (opt->trim) {
            while (cs < ce && ml_trim_space(d->data[cs], delim))
                cs++;
        }
        bool omit = opt->max_columns > 0 && opt->replace_set &&
                    (ce - cs) + (ht ? 1u : 0u) >
                        (size_t)opt->max_columns;
        uint64_t col = d->nrm ? (uint64_t)d->rm[0].s + 1 : 1;
        emit_prefix(w, path, plen, block_line + li, col,
                    block_abs + (uint64_t)ls, opt->print_line_number,
                    opt->column && opt->mode == MT_MODE_RIPGREP,
                    opt->byte_offset, false);
        if (omit) {
            if (opt->max_columns_preview) {
                size_t llen = ce - cs;
                size_t take = llen < (size_t)opt->max_columns
                                  ? llen
                                  : (size_t)opt->max_columns;
                if (take)
                    out_append(&w->out, ost,
                               (const char *)d->data + cs, take);
                size_t rem = 0;
                for (size_t ri = 0; ri < d->nrm; ri++) {
                    const struct ml_rmatch *rm = &d->rm[ri];
                    if (rm->s >= cs + take && rm->s < le)
                        rem++;
                }
                char tailbuf[96];
                snprintf(tailbuf, sizeof(tailbuf),
                         " [... %zu more %s]", rem,
                         rem == 1 ? "match" : "matches");
                out_append_cstr(&w->out, ost, tailbuf);
            } else {
                char tailbuf[96];
                snprintf(tailbuf, sizeof(tailbuf),
                         "[Omitted long line with %zu matches]",
                         orig_matches);
                out_append_cstr(&w->out, ost, tailbuf);
            }
        } else {
            ml_emit_line_with_rms(w, d->data, cs, ce, d, NULL,
                                  ost->color);
        }
        ml_emit_line_eol(w, ht);
        out_buf_maybe_flush(&w->out, ost);
        w->file_emitted = true;
        li++;
    }
}

static void ml_emit_block_only(struct search_worker *w, const char *path,
                               size_t plen, uint64_t block_line,
                               uint64_t block_abs, const struct ml_dst *d) {
    const struct options *opt = w->ctx->opt;
    struct output_state *ost = w->ctx->out;
    unsigned char delim = opt->null_data ? '\0' : '\n';
    ensure_file_group(w);
    size_t midx = 0;
    uint64_t count = 0;
    size_t lpos = 0, lstart, le;
    bool ht;
    while (ml_next_line(d->data, d->len, delim, &lpos, &lstart, &le, &ht)) {
        size_t ce = ht ? le - 1 : le;
        if (opt->crlf && !opt->null_data && ce > lstart &&
            d->data[ce - 1] == '\r')
            ce--;
        size_t lp = lstart;
        while (lp < ce && d->nrm > 0) {
            while (midx < d->nrm && d->rm[midx].e <= lp) {
                if (midx + 1 < d->nrm)
                    midx++;
                else
                    break;
            }
            if (midx >= d->nrm || d->rm[midx].e <= lp)
                break;
            struct ml_rmatch m = d->rm[midx];
            if (lp < m.s) {
                size_t upto = m.s < ce ? m.s : ce;
                lp = upto;
                continue;
            }
            size_t upto = m.e < ce ? m.e : ce;
            uint64_t col = (uint64_t)m.s + 1;
            bool has_col = (opt->column || opt->vimgrep) &&
                           opt->mode == MT_MODE_RIPGREP;
            emit_prefix(w, path, plen, block_line + count, col,
                        block_abs + (uint64_t)m.s, opt->print_line_number,
                        has_col, opt->byte_offset, false);
            ml_emit_colored_slice(w, d->data, lp, upto, ost->color);
            ml_emit_line_eol(w, ht);
            out_buf_maybe_flush(&w->out, ost);
            w->file_emitted = true;
            if (upto <= lp) {
                if (midx + 1 < d->nrm)
                    midx++;
                else
                    break;
            } else {
                lp = upto;
            }
        }
        count++;
    }
}

static void ml_emit_block_vimgrep(struct search_worker *w, const char *path,
                                  size_t plen, uint64_t block_line,
                                  uint64_t block_abs, const struct ml_dst *d) {
    const struct options *opt = w->ctx->opt;
    struct output_state *ost = w->ctx->out;
    unsigned char delim = opt->null_data ? '\0' : '\n';
    ensure_file_group(w);
    for (size_t i = 0; i < d->nrm; i++) {
        const struct ml_rmatch *m = &d->rm[i];
        uint64_t count = 0;
        size_t lpos = 0, ls, le;
        bool ht;
        while (ml_next_line(d->data, d->len, delim, &lpos, &ls, &le, &ht)) {
            if (ls >= m->e)
                break;
            if (le <= m->s) {
                count++;
                continue;
            }
            uint64_t col = (m->s >= ls ? (uint64_t)(m->s - ls) : 0) + 1;
            emit_prefix(w, path, plen, block_line + count, col,
                        block_abs + (uint64_t)ls, true, true,
                        opt->byte_offset, false);
            size_t ce = ht ? le - 1 : le;
            if (opt->crlf && !opt->null_data && ce > ls &&
                d->data[ce - 1] == '\r')
                ce--;
            ml_emit_line_with_rms(w, d->data, ls, ce, d, m, ost->color);
            ml_emit_line_eol(w, ht);
            out_buf_maybe_flush(&w->out, ost);
            w->file_emitted = true;
            break; /* per_match_one_line */
        }
    }
}

static void ml_emit_block_json(struct search_worker *w, const char *path,
                               size_t plen, const unsigned char *buf,
                               size_t len, const struct line_starts *ls,
                               const struct ml_matches *mm,
                               const struct ml_block *b) {
    const struct options *opt = w->ctx->opt;
    unsigned char delim = opt->null_data ? '\0' : '\n';
    uint64_t block_line = (uint64_t)ls_line_of(ls, b->start) + 1;
    const unsigned char *bb = buf + b->start;
    size_t blen = b->end - b->start;
    size_t lpos = 0, ls0, le0;
    bool ht;
    size_t end_rel = 0, start_rel = 0;
    size_t sub_start = 0, sub_end = 0, line_idx = 0, chunk_line_idx = 0;
    while (ml_next_line(bb, blen, delim, &lpos, &ls0, &le0, &ht)) {
        (void)ls0;
        end_rel = le0;
        while (sub_end < b->count &&
               (mm->v[b->first + sub_end].s - b->start) < end_rel)
            sub_end++;
        if (sub_end > 0 &&
            (mm->v[b->first + sub_end - 1].e - b->start) > end_rel) {
            line_idx++;
            continue;
        }
        json_emit_begin(w, path, plen);
        struct jbuf j = {0};
        jb_puts(&j, "{\"type\":\"match\",\"data\":{\"path\":");
        json_bytes_obj(&j, path, plen);
        jb_puts(&j, ",\"lines\":");
        json_bytes_obj(&j, (const char *)bb + start_rel,
                       end_rel - start_rel);
        jb_puts(&j, ",\"line_number\":");
        jb_u64(&j, block_line + chunk_line_idx);
        jb_puts(&j, ",\"absolute_offset\":");
        jb_u64(&j, (uint64_t)(b->start + start_rel));
        jb_puts(&j, ",\"submatches\":[");
        for (size_t k = sub_start; k < sub_end; k++) {
            const struct match_span *m = &mm->v[b->first + k];
            if (k > sub_start)
                jb_char(&j, ',');
            jb_puts(&j, "{\"match\":");
            json_bytes_obj(&j, (const char *)buf + m->s, m->e - m->s);
            json_emit_replacement(w, &j, m, (const char *)buf, len);
            jb_puts(&j, ",\"start\":");
            jb_u64(&j, (uint64_t)(m->s - b->start - start_rel));
            jb_puts(&j, ",\"end\":");
            jb_u64(&j, (uint64_t)(m->e - b->start - start_rel));
            jb_char(&j, '}');
        }
        jb_puts(&j, "]}}");
        json_append_record(w, &j);
        free(j.p);
        w->file_emitted = true;
        start_rel = end_rel;
        sub_start = sub_end;
        chunk_line_idx = line_idx + 1;
        line_idx++;
    }
}

static void ml_block_line_range(const struct line_starts *ls,
                                const struct ml_block *b,
                                size_t *l0, size_t *l1) {
    if (!ls->n) {
        *l0 = *l1 = 0;
        return;
    }
    size_t a = b->start < b->end ? b->start : 0;
    *l0 = ls_line_of(ls, a);
    if (b->end > b->start)
        *l1 = ls_line_of(ls, b->end - 1);
    else
        *l1 = *l0;
    if (*l1 >= ls->n)
        *l1 = ls->n - 1;
    if (*l0 > *l1)
        *l0 = *l1;
}

static size_t ml_collect_contained_spans(struct search_worker *w,
                                         const struct ml_matches *mm,
                                         size_t line_s, size_t line_e,
                                         size_t full_end) {
    w->spans_n = 0;
    for (size_t i = 0; i < mm->n; i++) {
        const struct match_span *m = &mm->v[i];
        if (m->s < line_s || m->s > line_e || m->e > full_end ||
            m->e < m->s)
            continue;
        size_t cs[MT_MAX_CAPTURES], ce[MT_MAX_CAPTURES];
        unsigned nc = m->ncaps;
        for (unsigned k = 0; k < MT_MAX_CAPTURES; k++) {
            cs[k] = ce[k] = SIZE_MAX;
            if (k < nc && m->cs[k] != SIZE_MAX && m->ce[k] != SIZE_MAX &&
                m->cs[k] >= line_s && m->ce[k] <= full_end) {
                cs[k] = m->cs[k] - line_s;
                ce[k] = m->ce[k] - line_s;
            }
        }
        spans_add(w, m->s - line_s, m->e - line_s, m->pat, nc,
                  nc ? cs : NULL, nc ? ce : NULL);
    }
    return w->spans_n;
}

static void ml_build_line_flags(const struct line_starts *ls, size_t nlines,
                                const struct ml_blocks *bs,
                                const struct options *opt,
                                unsigned char *mlines, unsigned char *plines) {
    for (size_t bi = 0; bi < bs->n; bi++) {
        size_t l0, l1;
        ml_block_line_range(ls, &bs->v[bi], &l0, &l1);
        for (size_t k = l0; k <= l1 && k < nlines; k++)
            mlines[k] = 1;
        size_t ea = 0;
        if (opt->before_ctx < (uint64_t)l0)
            ea = l0 - (size_t)opt->before_ctx;
        size_t eb;
        if (nlines == 0 || opt->after_ctx >= (uint64_t)(nlines - 1 - l1))
            eb = nlines ? nlines - 1 : 0;
        else
            eb = l1 + (size_t)opt->after_ctx;
        for (size_t k = ea; k <= eb && k < nlines; k++)
            plines[k] = 1;
    }
    if (opt->passthru && nlines)
        memset(plines, 1, nlines);
}

static int decode_content_utf8(struct search_worker *w,
                               const unsigned char *in, size_t len,
                               const char *path, size_t plen,
                               unsigned char **out, size_t *out_len) {
    const struct options *opt = w->ctx->opt;
    struct enc_plan plan;
    decide_encoding(opt, in, len < 8 ? len : 8, &plan);
    size_t start = plan.skip <= len ? plan.skip : len;
    size_t n = len - start;
    *out = NULL;
    *out_len = 0;
    if (n > w->capture_limit) {
        w->capture_limit_hit = true;
        return -1;
    }
    if (!plan.active || plan.identity) {
        unsigned char *b = xmalloc(n + 1);
        if (n)
            memcpy(b, in + start, n);
        b[n] = 0;
        *out = b;
        *out_len = n;
        return 0;
    }
    iconv_t cd = iconv_open("UTF-8", plan.iconv_name);
    if (cd == (iconv_t)-1) {
        if (!opt->no_messages)
            fprintf(stderr, "mtgrep: %.*s: unsupported encoding '%s'\n",
                    (int)plen, path, plan.iconv_name);
        unsigned char *b = xmalloc(n + 1);
        if (n)
            memcpy(b, in + start, n);
        b[n] = 0;
        *out = b;
        *out_len = n;
        return 0;
    }
    size_t cap_limit = w->capture_limit <= SIZE_MAX - 16
                           ? w->capture_limit + 16
                           : w->capture_limit;
    size_t cap = n <= (SIZE_MAX - 64) / 4 ? n * 4 + 64 : n + 64;
    if (cap > cap_limit)
        cap = cap_limit;
    if (cap < 64)
        cap = 64;
    if (cap > cap_limit)
        cap = cap_limit;
    unsigned char *b = xmalloc(cap + 1);
    char *inp = (char *)in + start;
    size_t inleft = n;
    char *outp = (char *)b;
    size_t outleft = cap;
    bool overflow = false;
    while (inleft > 0) {
        size_t r = iconv(cd, &inp, &inleft, &outp, &outleft);
        size_t used = (size_t)(outp - (char *)b);
        if (used > w->capture_limit) {
            overflow = true;
            break;
        }
        if (outleft < 8) {
            size_t nc = cap * 2 + 64;
            if (nc > cap_limit)
                nc = cap_limit;
            if (nc <= cap) {
                overflow = true;
                break;
            }
            cap = nc;
            b = xrealloc(b, cap + 1);
            outp = (char *)b + used;
            outleft = cap - used;
        }
        if (r == (size_t)-1 && errno == E2BIG)
            continue;
        if (r == (size_t)-1 && errno == EINVAL) {
            if (used + 3 > w->capture_limit) {
                overflow = true;
                break;
            }
            memcpy(outp, "\xef\xbf\xbd", 3);
            outp += 3;
            outleft -= 3;
            inleft = 0;
            break;
        }
        if (r == (size_t)-1 && errno == EILSEQ) {
            if (used + 3 > w->capture_limit) {
                overflow = true;
                break;
            }
            memcpy(outp, "\xef\xbf\xbd", 3);
            outp += 3;
            outleft -= 3;
            inp++;
            inleft--;
            continue;
        }
        if (inleft == 0)
            break;
        break;
    }
    iconv_close(cd);
    size_t produced = (size_t)(outp - (char *)b);
    if (produced > w->capture_limit)
        overflow = true;
    if (overflow) {
        free(b);
        w->capture_limit_hit = true;
        return -1;
    }
    *out = b;
    *out_len = produced;
    b[produced] = 0;
    return 0;
}

static int search_multiline_content(struct search_worker *w,
                                    const unsigned char *buf, size_t len,
                                    const char *path, size_t plen,
                                    bool is_explicit_root) {
    struct search_ctx *ctx = w->ctx;
    const struct options *opt = ctx->opt;
    struct output_state *ost = ctx->out;
    struct ml_matches mm = {0};
    struct line_starts ls = {0};
    unsigned char delim = opt->null_data ? '\0' : '\n';
    w->file_bytes_searched = len;
    if (opt->binary != MT_BIN_TEXT && !opt->null_data) {
        size_t scan = len < READ_CHUNK ? len : READ_CHUNK;
        const char *nul = memchr(buf, '\0', scan);
        if (nul) {
            w->had_nul = true;
            w->nul_offset = (uint64_t)(nul - (const char *)buf);
            if (opt->mode == MT_MODE_GREP && opt->binary == MT_BIN_SKIP) {
                w->skip_binary_grep = true;
                finalize_file(w, path, plen);
                return 0;
            }
        }
    }
    bool want_caps = opt->replace_set;
    size_t pos = 0;
    bool prev_nonempty = false;
    size_t last_start_line = SIZE_MAX;
    size_t matched_start_lines = 0;
    while (pos <= len) {
        if (stop_requested(ctx)) {
            ml_free(&mm, &ls);
            return 0;
        }
        if (opt->max_count_set && opt->max_count == 0)
            break;
        size_t ms = 0, me = 0;
        size_t cs[MT_MAX_CAPTURES], ce[MT_MAX_CAPTURES];
        unsigned nc = 0, pat = 0;
        bool found;
        if (want_caps) {
            found = line_find_next_caps(ctx->ps, &w->rx, (const char *)buf,
                                        len, pos, &ms, &me, cs, ce, &nc,
                                        &pat);
        } else {
            found = line_find_next(ctx->ps, &w->rx, (const char *)buf, len,
                                   pos, &ms, &me);
            if (found) {
                nc = 1;
                cs[0] = ms;
                ce[0] = me;
            }
        }
        if (!found)
            break;
        if (ms == me && ms == len)
            break;
        if (ms == me && prev_nonempty && ms == pos) {
            if (ms < len) {
                pos = ms + 1;
                prev_nonempty = false;
                continue;
            }
            break;
        }
        if (opt->max_count_set && opt->max_count > 0) {
            size_t line_idx = 0;
            for (size_t k = 0; k < ms; k++)
                if (buf[k] == delim)
                    line_idx++;
            if (line_idx != last_start_line) {
                last_start_line = line_idx;
                matched_start_lines++;
            }
            if (matched_start_lines > (size_t)opt->max_count)
                break;
        }
        ml_add(&mm, ms, me, pat, nc, cs, ce);
        if (me > ms) {
            prev_nonempty = true;
            pos = me;
        } else {
            prev_nonempty = false;
            if (ms < len)
                pos = ms + 1;
            else
                break;
        }
    }
    /* build line start index (do not add a phantom line after trailing NL) */
    if (len > 0) {
        ls_push(&ls, 0);
        for (size_t i = 0; i < len; i++) {
            if (buf[i] == delim && i + 1 < len)
                ls_push(&ls, i + 1);
        }
    }
    size_t nlines = ls.n;
    bool quiet_or_list = opt->quiet || opt->count_only || opt->count_matches ||
                         opt->files_with_matches || opt->files_without_match ||
                         opt->files_mode;
    if (w->had_nul && opt->binary != MT_BIN_TEXT && opt->passthru &&
        !opt->json_output && !quiet_or_list && !opt->only_matching) {
        size_t first_end = len;
        const unsigned char *nl = memchr(buf, delim, len);
        if (nl)
            first_end = (size_t)(nl - buf) + 1;
        bool touched = false;
        for (size_t i = 0; i < mm.n; i++) {
            if (mm.v[i].s < first_end) {
                touched = true;
                break;
            }
        }
        bool selected = opt->invert_match ? !touched : touched;
        w->file_selected = selected ? 1 : 0;
        w->file_matches = (selected && !opt->invert_match) ? mm.n : 0;
        ml_free(&mm, &ls);
        finalize_file(w, path, plen);
        return 0;
    }
    if (opt->invert_match) {
        unsigned char *covered = xcalloc(nlines ? nlines : 1, 1);
        for (size_t i = 0; i < mm.n; i++) {
            size_t a = ls_line_of(&ls, mm.v[i].s);
            size_t b = mm.v[i].e > mm.v[i].s
                           ? ls_line_of(&ls, mm.v[i].e - 1)
                           : a;
            for (size_t k = a; k <= b && k < nlines; k++)
                covered[k] = 1;
        }
        size_t sel = 0;
        for (size_t i = 0; i < nlines; i++)
            if (!covered[i])
                sel++;
        w->file_selected = (uint64_t)sel;
        w->file_matches = 0;
        w->json_matched_lines = (uint64_t)sel;
        if (ctx->stats)
            ctx->stats->lines_matched += (uint64_t)sel;
        if (opt->quiet) {
            if (sel > 0) {
                if (ctx->found)
                    atomic_store_explicit(ctx->found, true,
                                          memory_order_relaxed);
                atomic_store_explicit(ctx->stop, true,
                                      memory_order_relaxed);
            }
            free(covered);
            ml_free(&mm, &ls);
            return 0;
        }
        if (opt->files_with_matches || opt->files_without_match ||
            opt->count_only || opt->count_matches) {
            finalize_file(w, path, plen);
            free(covered);
            ml_free(&mm, &ls);
            return 0;
        }
        if (w->had_nul && opt->binary != MT_BIN_TEXT && !opt->json_output) {
            finalize_file(w, path, plen);
            free(covered);
            ml_free(&mm, &ls);
            return 0;
        }
        for (size_t i = 0; i < nlines; i++) {
            bool cov = covered[i] != 0;
            if (cov && !opt->passthru)
                continue;
            size_t line_s = ls.v[i];
            size_t line_e = ml_line_content_end(buf, len, &ls, i, delim);
            w->spans_n = 0;
            w->line_terminated = (line_e < len && buf[line_e] == delim);
            if (cov) {
                size_t full_end = line_e;
                if (line_e < len && buf[line_e] == delim)
                    full_end++;
                size_t nsp = ml_collect_contained_spans(
                    w, &mm, line_s, line_e, full_end);
                emit_record_line(w, path, plen, (const char *)buf + line_s,
                                 line_e - line_s, (uint64_t)i + 1,
                                 (uint64_t)line_s, nsp > 0, true);
                continue;
            }
            if (opt->only_matching) {
                emit_only_match(w, path, plen, (const char *)buf + line_s,
                                line_e - line_s, (uint64_t)i + 1,
                                (uint64_t)line_s);
            } else {
                emit_record_line(w, path, plen, (const char *)buf + line_s,
                                 line_e - line_s, (uint64_t)i + 1,
                                 (uint64_t)line_s, false, false);
            }
        }
        finalize_file(w, path, plen);
        free(covered);
        ml_free(&mm, &ls);
        return 0;
    }
    if (mm.n == 0) {
        w->file_selected = 0;
        bool passthru_show = opt->passthru && !opt->only_matching && nlines > 0;
        bool binary_suppress = w->had_nul && opt->binary != MT_BIN_TEXT &&
                               !opt->json_output;
        bool quiet_or_list = opt->quiet || opt->count_only ||
                             opt->count_matches || opt->files_with_matches ||
                             opt->files_without_match || opt->files_mode;
        if (passthru_show && !quiet_or_list && !binary_suppress) {
            for (size_t i = 0; i < nlines; i++) {
                size_t line_s = ls.v[i];
                size_t line_e = ml_line_content_end(buf, len, &ls, i, delim);
                w->spans_n = 0;
                w->line_terminated = (line_e < len && buf[line_e] == delim);
                if (opt->json_output) {
                    json_emit_line(w, path, plen,
                                   (const char *)buf + line_s,
                                   line_e - line_s, (uint64_t)i + 1,
                                   (uint64_t)line_s, false, true);
                    w->file_emitted = true;
                } else {
                    emit_record_line(w, path, plen,
                                     (const char *)buf + line_s,
                                     line_e - line_s, (uint64_t)i + 1,
                                     (uint64_t)line_s, false, true);
                }
            }
        }
        ml_free(&mm, &ls);
        finalize_file(w, path, plen);
        return 0;
    }
    w->file_selected = (uint64_t)mm.n;
    w->file_matches = (uint64_t)mm.n;
    if (ctx->stats) {
        ctx->stats->matches += (uint64_t)mm.n;
        size_t touched = 0;
        size_t last = SIZE_MAX;
        for (size_t i = 0; i < mm.n; i++) {
            size_t a = ls_line_of(&ls, mm.v[i].s);
            size_t b = mm.v[i].e > mm.v[i].s
                           ? ls_line_of(&ls, mm.v[i].e - 1)
                           : a;
            if (b != last) {
                /* approximate count; may count per match range */
            }
            (void)touched;
        }
        /* count unique lines covered */
        unsigned char *seen = xcalloc(nlines ? nlines : 1, 1);
        for (size_t i = 0; i < mm.n; i++) {
            size_t a = ls_line_of(&ls, mm.v[i].s);
            size_t b = mm.v[i].e > mm.v[i].s
                           ? ls_line_of(&ls, mm.v[i].e - 1)
                           : a;
            for (size_t k = a; k <= b && k < nlines; k++)
                seen[k] = 1;
        }
        for (size_t i = 0; i < nlines; i++)
            touched += seen[i];
        free(seen);
        ctx->stats->lines_matched += (uint64_t)touched;
        w->json_matched_lines = (uint64_t)touched;
    }
    if (opt->quiet) {
        if (ctx->found)
            atomic_store_explicit(ctx->found, true, memory_order_relaxed);
        atomic_store_explicit(ctx->stop, true, memory_order_relaxed);
        ml_free(&mm, &ls);
        return 0;
    }
    if (opt->files_with_matches || opt->files_without_match ||
        opt->count_only || opt->count_matches) {
        finalize_file(w, path, plen);
        ml_free(&mm, &ls);
        return 0;
    }
    if (w->had_nul && opt->binary != MT_BIN_TEXT && !opt->json_output) {
        finalize_file(w, path, plen);
        ml_free(&mm, &ls);
        return 0;
    }
    if (opt->json_output) {
        struct ml_blocks bs = {0};
        ml_build_blocks(buf, len, delim, &ls, &mm, &bs);
        bool passthru_active = opt->passthru && !opt->only_matching;
        bool context = opt->context_requested || opt->before_ctx > 0 ||
                       opt->after_ctx > 0 || passthru_active;
        if (context && nlines) {
            unsigned char *mlines = xcalloc(nlines, 1);
            unsigned char *plines = xcalloc(nlines, 1);
            ml_build_line_flags(&ls, nlines, &bs, opt, mlines, plines);
            size_t bi = 0;
            for (size_t i = 0; i < nlines; i++) {
                if (!plines[i])
                    continue;
                size_t bl0 = SIZE_MAX, bl1 = SIZE_MAX;
                while (bi < bs.n) {
                    ml_block_line_range(&ls, &bs.v[bi], &bl0, &bl1);
                    if (bl1 < i) {
                        bi++;
                        continue;
                    }
                    break;
                }
                if (bi < bs.n && bl0 == i) {
                    ml_emit_block_json(w, path, plen, buf, len, &ls, &mm,
                                       &bs.v[bi]);
                    bi++;
                } else if (!mlines[i]) {
                    size_t line_s = ls.v[i];
                    size_t line_e = ml_line_content_end(buf, len, &ls, i,
                                                        delim);
                    w->spans_n = 0;
                    w->line_terminated = (line_e < len &&
                                          buf[line_e] == delim);
                    json_emit_line(w, path, plen,
                                   (const char *)buf + line_s,
                                   line_e - line_s, (uint64_t)i + 1,
                                   (uint64_t)line_s, false, true);
                    w->file_emitted = true;
                }
            }
            free(mlines);
            free(plines);
        } else {
            for (size_t bi = 0; bi < bs.n; bi++)
                ml_emit_block_json(w, path, plen, buf, len, &ls, &mm,
                                   &bs.v[bi]);
        }
        free(bs.v);
        finalize_file(w, path, plen);
        ml_free(&mm, &ls);
        return 0;
    }
    if (opt->replace_set) {
        struct ml_blocks bs = {0};
        ml_build_blocks(buf, len, delim, &ls, &mm, &bs);
        bool passthru_active = opt->passthru && !opt->only_matching;
        bool context = opt->context_requested || opt->before_ctx > 0 ||
                       opt->after_ctx > 0 || passthru_active;
        bool emit_only = opt->only_matching;
        bool emit_vimg = !emit_only && opt->vimgrep;
        if (!context) {
            for (size_t bi = 0; bi < bs.n; bi++) {
                const struct ml_block *b = &bs.v[bi];
                size_t l0, l1;
                ml_block_line_range(&ls, b, &l0, &l1);
                (void)l1;
                uint64_t block_line = (uint64_t)l0 + 1;
                uint64_t block_abs = (uint64_t)b->start;
                struct ml_dst d = {0};
                mld_render(w, buf, len, &mm, b, &d);
                if (emit_only)
                    ml_emit_block_only(w, path, plen, block_line, block_abs,
                                       &d);
                else if (emit_vimg)
                    ml_emit_block_vimgrep(w, path, plen, block_line,
                                          block_abs, &d);
                else
                    ml_emit_block_normal(w, path, plen, block_line,
                                         block_abs, &d, b->count);
                mld_free(&d);
            }
        } else if (nlines) {
            unsigned char *mlines = xcalloc(nlines, 1);
            unsigned char *plines = xcalloc(nlines, 1);
            ml_build_line_flags(&ls, nlines, &bs, opt, mlines, plines);
            size_t bi = 0;
            size_t prev_line = SIZE_MAX;
            for (size_t i = 0; i < nlines; i++) {
                if (!plines[i])
                    continue;
                size_t bl0 = SIZE_MAX, bl1 = SIZE_MAX;
                while (bi < bs.n) {
                    ml_block_line_range(&ls, &bs.v[bi], &bl0, &bl1);
                    if (bl1 < i) {
                        bi++;
                        continue;
                    }
                    break;
                }
                if (bi < bs.n && bl0 == i) {
                    if (prev_line != SIZE_MAX && i > prev_line + 1) {
                        out_append_cstr(&w->out, ost,
                                        opt->context_separator
                                            ? opt->context_separator
                                            : "--");
                        out_append(&w->out, ost, "\n", 1);
                    }
                    const struct ml_block *b = &bs.v[bi];
                    uint64_t block_line = (uint64_t)bl0 + 1;
                    uint64_t block_abs = (uint64_t)b->start;
                    struct ml_dst d = {0};
                    mld_render(w, buf, len, &mm, b, &d);
                    if (emit_only)
                        ml_emit_block_only(w, path, plen, block_line,
                                           block_abs, &d);
                    else if (emit_vimg)
                        ml_emit_block_vimgrep(w, path, plen, block_line,
                                              block_abs, &d);
                    else
                        ml_emit_block_normal(w, path, plen, block_line,
                                             block_abs, &d, b->count);
                    mld_free(&d);
                    prev_line = bl1;
                    bi++;
                } else if (!mlines[i]) {
                    if (prev_line != SIZE_MAX && i > prev_line + 1) {
                        out_append_cstr(&w->out, ost,
                                        opt->context_separator
                                            ? opt->context_separator
                                            : "--");
                        out_append(&w->out, ost, "\n", 1);
                    }
                    size_t line_s = ls.v[i];
                    size_t line_e = ml_line_content_end(buf, len, &ls, i,
                                                        delim);
                    w->spans_n = 0;
                    w->line_terminated = (line_e < len &&
                                          buf[line_e] == delim);
                    emit_record_line(w, path, plen,
                                     (const char *)buf + line_s,
                                     line_e - line_s, (uint64_t)i + 1,
                                     (uint64_t)line_s, false, true);
                    prev_line = i;
                }
            }
            free(mlines);
            free(plines);
        }
        free(bs.v);
        finalize_file(w, path, plen);
        ml_free(&mm, &ls);
        return 0;
    }
    if (opt->only_matching) {
        for (size_t i = 0; i < mm.n; i++) {
            struct match_span *m = &mm.v[i];
            size_t p = m->s;
            if (m->e == m->s) {
                size_t l0 = ls_line_of(&ls, p);
                size_t line_s = ls.v[l0];
                size_t line_e = ml_line_content_end(buf, len, &ls, l0, delim);
                size_t rel = p - line_s;
                if (rel > line_e - line_s)
                    rel = line_e - line_s;
                w->spans_n = 0;
                spans_add(w, rel, rel, m->pat, 0, NULL, NULL);
                w->line_terminated = (line_e < len && buf[line_e] == delim);
                if (opt->vimgrep) {
                    w->forced_vimgrep_col = true;
                    w->vimgrep_col = (uint64_t)m->s + 1;
                }
                emit_only_match(w, path, plen, (const char *)buf + line_s,
                                line_e - line_s, (uint64_t)l0 + 1,
                                (uint64_t)line_s);
                w->forced_vimgrep_col = false;
                continue;
            }
            while (p < m->e) {
                const unsigned char *nl = memchr(buf + p, delim, m->e - p);
                size_t seg_end = nl ? (size_t)(nl - buf) : m->e;
                size_t l0 = ls_line_of(&ls, p);
                size_t line_s = ls.v[l0];
                size_t line_e = ml_line_content_end(buf, len, &ls, l0, delim);
                size_t rel_s = p - line_s;
                size_t rel_e = seg_end > line_e ? line_e - line_s
                                                : seg_end - line_s;
                if (rel_s > line_e - line_s)
                    rel_s = line_e - line_s;
                if (rel_e < rel_s)
                    rel_e = rel_s;
                w->spans_n = 0;
                spans_add(w, rel_s, rel_e, m->pat, 0, NULL, NULL);
                w->line_terminated = (line_e < len && buf[line_e] == delim);
                if (opt->vimgrep) {
                    w->forced_vimgrep_col = true;
                    w->vimgrep_col = (uint64_t)m->s + 1;
                }
                emit_only_match(w, path, plen, (const char *)buf + line_s,
                                line_e - line_s, (uint64_t)l0 + 1,
                                (uint64_t)line_s);
                w->forced_vimgrep_col = false;
                if (!nl)
                    break;
                p = seg_end + 1;
            }
        }
        finalize_file(w, path, plen);
        ml_free(&mm, &ls);
        return 0;
    }
    bool passthru_active = opt->passthru && !opt->only_matching;
    bool context = opt->context_requested || opt->before_ctx > 0 ||
                   opt->after_ctx > 0 || passthru_active;
    size_t last_printed = SIZE_MAX;
    size_t mi = 0;
    size_t prev_out_line = SIZE_MAX;
    if (context) {
        unsigned char *mlines = xcalloc(nlines ? nlines : 1, 1);
        unsigned char *plines = xcalloc(nlines ? nlines : 1, 1);
        for (size_t i = 0; i < mm.n; i++) {
            size_t a = ls_line_of(&ls, mm.v[i].s);
            size_t b = mm.v[i].e > mm.v[i].s
                           ? ls_line_of(&ls, mm.v[i].e - 1)
                           : a;
            for (size_t k = a; k <= b && k < nlines; k++)
                mlines[k] = 1;
            size_t ea = 0;
            if (opt->before_ctx < (uint64_t)a)
                ea = a - (size_t)opt->before_ctx;
            size_t eb;
            if (opt->after_ctx >= (uint64_t)(nlines - 1 - b))
                eb = nlines - 1;
            else
                eb = b + (size_t)opt->after_ctx;
            for (size_t k = ea; k <= eb && k < nlines; k++)
                plines[k] = 1;
        }
        if (passthru_active)
            memset(plines, 1, nlines);
        for (size_t i = 0; i < nlines; i++) {
            if (!plines[i])
                continue;
            if (prev_out_line != SIZE_MAX && i > prev_out_line + 1) {
                out_append_cstr(&w->out, ost,
                                opt->context_separator ? opt->context_separator : "--");
                out_append(&w->out, ost, "\n", 1);
            }
            size_t line_s = ls.v[i];
            size_t line_e = ml_line_content_end(buf, len, &ls, i, delim);
            bool is_ctx = !mlines[i];
            if (!is_ctx) {
                w->spans_n = 0;
                if (ost->color) {
                    size_t jmi = mi;
                    ml_fill_spans(w, &mm, &jmi, line_s, line_e);
                }
            } else {
                w->spans_n = 0;
            }
            w->line_terminated = (line_e < len && buf[line_e] == delim);
            emit_record_line(w, path, plen, (const char *)buf + line_s,
                             line_e - line_s, (uint64_t)i + 1,
                             (uint64_t)line_s, !is_ctx, is_ctx);
            prev_out_line = i;
        }
        free(mlines);
        free(plines);
    } else if (opt->vimgrep && mm.n > 0) {
        size_t last_vline = SIZE_MAX;
        for (size_t i = 0; i < mm.n; i++) {
            struct match_span *m = &mm.v[i];
            size_t l0 = ls_line_of(&ls, m->s);
            if (l0 == last_vline)
                continue;
            size_t line_s = ls.v[l0];
            size_t line_e = ml_line_content_end(buf, len, &ls, l0, delim);
            size_t s = m->s > line_s ? m->s - line_s : 0;
            size_t e = m->e > line_s ? m->e - line_s : s;
            if (e > line_e - line_s)
                e = line_e - line_s;
            if (e < s)
                e = s;
            w->spans_n = 0;
            spans_add(w, s, e, m->pat, 0, NULL, NULL);
            w->line_terminated = (line_e < len && buf[line_e] == delim);
            emit_record_line(w, path, plen, (const char *)buf + line_s,
                             line_e - line_s, (uint64_t)l0 + 1,
                             (uint64_t)line_s, true, false);
            last_vline = l0;
        }
    } else {
        for (size_t i = 0; i < mm.n; i++) {
            size_t a = ls_line_of(&ls, mm.v[i].s);
            size_t b = mm.v[i].e > mm.v[i].s
                           ? ls_line_of(&ls, mm.v[i].e - 1)
                           : a;
            size_t start = a;
            if (last_printed != SIZE_MAX && start <= last_printed)
                start = last_printed + 1;
            for (size_t k = start; k <= b && k < nlines; k++) {
                size_t line_s = ls.v[k];
                size_t line_e = ml_line_content_end(buf, len, &ls, k, delim);
                w->spans_n = 0;
                if (ost->color) {
                    size_t jmi = mi;
                    ml_fill_spans(w, &mm, &jmi, line_s, line_e);
                }
                w->line_terminated = (line_e < len && buf[line_e] == delim);
                emit_record_line(w, path, plen, (const char *)buf + line_s,
                                 line_e - line_s, (uint64_t)k + 1,
                                 (uint64_t)line_s, true, false);
                last_printed = k;
                if (ost->color)
                    ml_fill_spans(w, &mm, &mi, line_s, line_e);
            }
            if (b > last_printed)
                last_printed = b;
        }
    }
    finalize_file(w, path, plen);
    ml_free(&mm, &ls);
    return 0;
}

static void report_memory_limit(const struct options *opt, const char *path,
                                size_t plen, const char *what, size_t limit) {
    if (opt->no_messages)
        return;
    fprintf(stderr, "mtgrep: %.*s: %s exceeds limit (%zu bytes)\n",
            (int)plen, path, what, limit);
}

static bool report_stream_limit(struct search_worker *w,
                                const struct options *opt, const char *path,
                                size_t plen) {
    if (w->decompress_limit_hit) {
        report_memory_limit(opt, path, plen, "decompressed data",
                            w->decompress_limit);
        return true;
    }
    if (w->capture_limit_hit) {
        report_memory_limit(opt, path, plen, "decompressed data",
                            w->capture_limit);
        return true;
    }
    return false;
}

static int read_all_into(const char *initial, size_t initial_len, int fd,
                         unsigned char **out, size_t *out_len,
                         size_t limit, bool *limit_hit,
                         struct search_worker *w) {
    *limit_hit = false;
    size_t cap = initial_len + 4096;
    size_t maxcap = limit <= SIZE_MAX - 4096 ? limit + 4096 : limit;
    if (cap > maxcap)
        cap = maxcap;
    if (cap < initial_len)
        cap = initial_len;
    if (cap < 1)
        cap = 1;
    size_t len = 0;
    unsigned char *buf = xmalloc(cap);
    if (initial && initial_len) {
        memcpy(buf, initial, initial_len);
        len = initial_len;
    }
    char tmp[65536];
    for (;;) {
        if (stop_requested(w->ctx))
            break;
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        if ((uint64_t)len + (uint64_t)n > (uint64_t)limit) {
            size_t room = limit > len ? limit - len : 0;
            if (room) {
                if (len + room > cap) {
                    size_t nc = cap ? cap : 1;
                    while (nc < len + room)
                        nc *= 2;
                    if (nc > maxcap && len + room <= maxcap)
                        nc = maxcap;
                    buf = xrealloc(buf, nc);
                    cap = nc;
                }
                memcpy(buf + len, tmp, room);
                len += room;
            }
            *limit_hit = true;
            break;
        }
        if (len + (size_t)n > cap) {
            size_t nc = cap * 2;
            while (nc < len + (size_t)n)
                nc *= 2;
            if (nc > maxcap && len + (size_t)n <= maxcap)
                nc = maxcap;
            buf = xrealloc(buf, nc);
            cap = nc;
        }
        memcpy(buf + len, tmp, (size_t)n);
        len += (size_t)n;
    }
    *out = buf;
    *out_len = len;
    return 0;
}

#define MMAP_THRESHOLD (256 * 1024)

static int search_fd_internal(struct search_worker *w, int fd, bool close_fd,
                              const char *path, size_t plen, bool is_stdin,
                              bool is_explicit_root, bool allow_nonregular) {
    struct search_ctx *ctx = w->ctx;
    const struct options *opt = ctx->opt;
    w->cur_path = path;
    w->cur_plen = plen;
    reset_file_state(w);
    w->is_explicit_root = is_explicit_root;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        if (!opt->no_messages)
            fprintf(stderr, "mtgrep: %.*s: %s\n", (int)plen, path,
                    strerror(errno));
        if (close_fd)
            close(fd);
        return -1;
    }
    if (!is_stdin && !allow_nonregular && !S_ISREG(st.st_mode)) {
        if (close_fd)
            close(fd);
        return 0;
    }
    if (opt->max_filesize_set && S_ISREG(st.st_mode) &&
        (uint64_t)st.st_size > opt->max_filesize) {
        if (close_fd)
            close(fd);
        return 0;
    }
    if (opt->max_count_set && opt->max_count == 0) {
        finalize_file(w, path, plen);
        if (close_fd)
            close(fd);
        return 0;
    }
    {
        uint64_t v = S_ISREG(st.st_mode) && st.st_size > 0
                         ? (uint64_t)st.st_size
                         : 1;
        unsigned digits = 1;
        while (v >= 10) {
            v /= 10;
            digits++;
        }
        w->field_width = digits;
    }
    if (ctx->stats)
        ctx->stats->files_searched++;
    bool regular = S_ISREG(st.st_mode);
    unsigned char hdr[8];
    size_t hn = 0;
    if (regular) {
        ssize_t pr = pread(fd, hdr, sizeof(hdr), 0);
        hn = pr > 0 ? (size_t)pr : 0;
    } else {
        /* For pipes/FIFOs do not block waiting to fill the 8-byte header:
         * stream whatever is currently available so --line-buffered output
         * can be flushed as soon as a complete line arrives. */
        while (hn < sizeof(hdr)) {
            if (stop_requested(ctx)) {
                if (close_fd)
                    close(fd);
                return 0;
            }
            ssize_t r = read(fd, hdr + hn, sizeof(hdr) - hn);
            if (r < 0 && errno == EINTR)
                continue;
            if (r <= 0)
                break;
            hn += (size_t)r;
            break;
        }
    }
    if (opt->multiline && opt->mode == MT_MODE_RIPGREP) {
        unsigned char *content = NULL;
        size_t clen = 0;
        enum zip_kind zk = ZIP_NONE;
        if (opt->search_zip && regular)
            zk = detect_zip(hdr, hn, path);
        if (zk != ZIP_NONE) {
            if (lseek(fd, 0, SEEK_SET) < 0) {
                if (close_fd)
                    close(fd);
                return -1;
            }
            struct search_stream st = {1, 0, 0, false, false};
            w->capture_mode = true;
            w->capture_len = 0;
            w->in_decompress = true;
            w->decompress_len = 0;
            w->capture_limit_hit = false;
            w->decompress_limit_hit = false;
            int zrc = -1;
            if (zk == ZIP_GZIP)
                zrc = stream_gzip(w, fd, &st);
            else if (zk == ZIP_XZ)
                zrc = stream_xz(w, fd, &st);
            else if (zk == ZIP_BZIP2)
                zrc = stream_external(w, fd, &st, "bzip2");
            else if (zk == ZIP_ZSTD)
                zrc = stream_external(w, fd, &st, "zstd");
            else if (zk == ZIP_LZ4) {
                zrc = stream_lz4_lib(w, fd, &st);
                if (zrc == -2) {
                    if (lseek(fd, 0, SEEK_SET) < 0)
                        zrc = -1;
                    else {
                        w->capture_len = 0;
                        w->decompress_len = 0;
                        w->capture_limit_hit = false;
                        w->decompress_limit_hit = false;
                        zrc = stream_external(w, fd, &st, "lz4");
                    }
                }
            } else if (zk == ZIP_BROTLI) {
                zrc = stream_brotli_lib(w, fd, &st);
                if (zrc == -2) {
                    if (lseek(fd, 0, SEEK_SET) < 0)
                        zrc = -1;
                    else {
                        w->capture_len = 0;
                        w->decompress_len = 0;
                        w->capture_limit_hit = false;
                        w->decompress_limit_hit = false;
                        zrc = stream_external(w, fd, &st, "brotli");
                    }
                }
            }
            w->in_decompress = false;
            w->capture_mode = false;
            if (report_stream_limit(w, opt, path, plen)) {
                atomic_store_explicit(ctx->had_error, true,
                                      memory_order_relaxed);
                free(w->capture_buf);
                w->capture_buf = NULL;
                w->capture_len = w->capture_cap = 0;
                if (close_fd)
                    close(fd);
                return 0;
            }
            if (zrc < 0) {
                if (!opt->no_messages)
                    fprintf(stderr, "mtgrep: %.*s: decompression failed\n",
                            (int)plen, path);
                atomic_store_explicit(ctx->had_error, true,
                                      memory_order_relaxed);
                free(w->capture_buf);
                w->capture_buf = NULL;
                w->capture_len = w->capture_cap = 0;
                if (close_fd)
                    close(fd);
                return 0;
            }
            content = w->capture_buf;
            clen = w->capture_len;
            w->capture_buf = NULL;
            w->capture_len = w->capture_cap = 0;
        } else {
            if (regular && lseek(fd, 0, SEEK_SET) < 0) {
                if (close_fd)
                    close(fd);
                return -1;
            }
            bool limit_hit = false;
            bool byte_trunc = opt->max_bytes_set &&
                              (uint64_t)opt->max_bytes <=
                                  (uint64_t)w->capture_limit;
            size_t read_lim = w->capture_limit;
            if (opt->max_bytes_set && opt->max_bytes < (uint64_t)read_lim)
                read_lim = (size_t)opt->max_bytes;
            read_all_into(regular ? NULL : (const char *)hdr,
                          regular ? 0 : hn, fd, &content, &clen, read_lim,
                          &limit_hit, w);
            if (limit_hit && !byte_trunc) {
                report_memory_limit(opt, path, plen, "input",
                                    w->capture_limit);
                atomic_store_explicit(ctx->had_error, true,
                                      memory_order_relaxed);
                free(content);
                if (close_fd)
                    close(fd);
                return 0;
            }
            if (ctx->stats)
                ctx->stats->bytes_read += (uint64_t)clen;
        }
        if (opt->max_bytes_set && (uint64_t)clen > opt->max_bytes)
            clen = (size_t)opt->max_bytes;
        if (!stop_requested(ctx)) {
            unsigned char *decoded = NULL;
            size_t dlen = 0;
            if (decode_content_utf8(w, content, clen, path, plen, &decoded,
                                    &dlen) != 0) {
                report_memory_limit(opt, path, plen, "decoded input",
                                    w->capture_limit);
                atomic_store_explicit(ctx->had_error, true,
                                      memory_order_relaxed);
                free(content);
                if (close_fd)
                    close(fd);
                return 0;
            }
            if (multiline_pattern_active(ctx))
                search_multiline_content(w, decoded, dlen, path, plen,
                                         is_explicit_root);
            else
                search_lines_memory(w, decoded, dlen, path, plen);
            free(decoded);
        }
        free(content);
        if (close_fd)
            close(fd);
        return 0;
    }
    if (opt->search_zip && regular && opt->mode == MT_MODE_RIPGREP) {
        enum zip_kind zk = detect_zip(hdr, hn, path);
        if (zk != ZIP_NONE) {
            if (lseek(fd, 0, SEEK_SET) < 0) {
                if (close_fd)
                    close(fd);
                return -1;
            }
            struct search_stream st = {1, 0, 0, false, false};
            w->in_decompress = true;
            w->decompress_len = 0;
            w->decompress_limit_hit = false;
            int zrc = -1;
            if (zk == ZIP_GZIP)
                zrc = stream_gzip(w, fd, &st);
            else if (zk == ZIP_XZ)
                zrc = stream_xz(w, fd, &st);
            else if (zk == ZIP_BZIP2)
                zrc = stream_external(w, fd, &st, "bzip2");
            else if (zk == ZIP_ZSTD)
                zrc = stream_external(w, fd, &st, "zstd");
            else if (zk == ZIP_LZ4) {
                zrc = stream_lz4_lib(w, fd, &st);
                if (zrc == -2) {
                    if (lseek(fd, 0, SEEK_SET) < 0)
                        zrc = -1;
                    else {
                        w->decompress_len = 0;
                        w->decompress_limit_hit = false;
                        zrc = stream_external(w, fd, &st, "lz4");
                    }
                }
            } else if (zk == ZIP_BROTLI) {
                zrc = stream_brotli_lib(w, fd, &st);
                if (zrc == -2) {
                    if (lseek(fd, 0, SEEK_SET) < 0)
                        zrc = -1;
                    else {
                        w->decompress_len = 0;
                        w->decompress_limit_hit = false;
                        zrc = stream_external(w, fd, &st, "brotli");
                    }
                }
            }
            w->in_decompress = false;
            if (report_stream_limit(w, opt, path, plen)) {
                atomic_store_explicit(ctx->had_error, true,
                                      memory_order_relaxed);
            } else if (zrc < 0) {
                if (!opt->no_messages)
                    fprintf(stderr, "mtgrep: %.*s: decompression failed\n",
                            (int)plen, path);
                atomic_store_explicit(ctx->had_error, true,
                                      memory_order_relaxed);
            }
            stream_finish(w, &st, path, plen);
            if (close_fd)
                close(fd);
            return 0;
        }
    }
    struct enc_plan plan;
    decide_encoding(opt, hdr, hn, &plan);
    if (plan.active || !regular) {
        struct search_stream st = {1, 0, 0, false, false};
        if (regular) {
            if (plan.active && !plan.identity)
                stream_iconv(w, fd, NULL, 0, &plan, &st, path, plen);
            else if (plan.active && plan.identity)
                stream_identity(w, fd, NULL, 0, plan.skip, &st);
        } else {
            if (plan.active && !plan.identity)
                stream_iconv(w, fd, (const char *)hdr, hn, &plan, &st, path,
                             plen);
            else
                stream_identity(w, fd, (const char *)hdr, hn,
                                plan.active ? plan.skip : 0, &st);
        }
        stream_finish(w, &st, path, plen);
        if (close_fd)
            close(fd);
        return 0;
    }
    uint64_t line_no = 1;
    uint64_t partial_off = 0;
    bool stop = false;
    bool aborted = false;
    const char *no_mmap = getenv("MTGREP_NO_MMAP");
    bool mmap_allowed = !opt->mmap_disable &&
                        !(no_mmap && strcmp(no_mmap, "1") == 0);
    bool use_mmap = opt->mmap_force;
    if (mmap_allowed && use_mmap && S_ISREG(st.st_mode) && st.st_size > 0 &&
        (uint64_t)st.st_size <= (uint64_t)SIZE_MAX) {
        size_t mlen = (size_t)st.st_size;
        void *map = mmap(NULL, mlen, PROT_READ, MAP_SHARED, fd, 0);
        if (map != MAP_FAILED) {
            if (ctx->stats)
                ctx->stats->bytes_read += (uint64_t)mlen;
            size_t mchunk = read_chunk_size();
            for (size_t off = 0; off < mlen && !stop && !aborted &&
                                !w->byte_limit_hit;) {
                if (stop_requested(ctx)) {
                    aborted = true;
                    break;
                }
                size_t cn = mlen - off;
                if (cn > mchunk)
                    cn = mchunk;
                process_chunk(w, (const char *)map + off, cn,
                              (uint64_t)off, &line_no, &partial_off, &stop,
                              &aborted);
                off += cn;
            }
            if (!aborted && !stop && w->linelen > 0) {
                size_t ll = w->linelen;
                w->line_terminated = false;
                int pr = process_line(w, w->linebuf, ll, line_no, partial_off);
                if (pr == 2)
                    aborted = true;
                line_no++;
            }
            if (!aborted)
                finalize_file(w, path, plen);
            munmap(map, mlen);
            if (close_fd)
                close(fd);
            return 0;
        }
    }
    if (!w->readbuf) {
        w->readcap = read_chunk_size();
        w->readbuf = xmalloc(w->readcap);
    }
    uint64_t file_off = 0;
    while (!stop) {
        if (stop_requested(ctx)) {
            aborted = true;
            break;
        }
        ssize_t n = read(fd, w->readbuf, w->readcap);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (!opt->no_messages)
                fprintf(stderr, "mtgrep: %.*s: %s\n", (int)plen, path,
                        strerror(errno));
            break;
        }
        if (n == 0)
            break;
        if (ctx->stats)
            ctx->stats->bytes_read += (uint64_t)n;
        process_chunk(w, w->readbuf, (size_t)n, file_off, &line_no,
                      &partial_off, &stop, &aborted);
        if (stop || aborted || w->byte_limit_hit)
            break;
        file_off += (uint64_t)n;
    }
    if (!aborted && !stop && w->linelen > 0) {
        size_t ll = w->linelen;
        w->line_terminated = false;
        int pr = process_line(w, w->linebuf, ll, line_no, partial_off);
        if (pr == 2)
            aborted = true;
        line_no++;
    }
    if (!aborted)
        finalize_file(w, path, plen);
    if (close_fd)
        close(fd);
    return 0;
}

int search_open_fd(struct search_worker *w, int fd, const char *disp_path,
                   size_t disp_len, bool is_stdin) {
    return search_fd_internal(w, fd, false, disp_path, disp_len, is_stdin,
                              false, false);
}

int search_file_at(struct search_worker *w, int dirfd, const char *name,
                   const char *disp_path, size_t disp_len, bool is_root) {
    const struct options *opt = w->ctx->opt;
    int fd = dirfd >= 0
                 ? mt_openat_retry(dirfd, name, O_RDONLY | O_CLOEXEC | O_NOCTTY)
                 : mt_open_path_retry(AT_FDCWD, name,
                                      O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        if (!opt->no_messages)
            fprintf(stderr, "mtgrep: %.*s: %s\n", (int)disp_len, disp_path,
                    strerror(errno));
        return -1;
    }
    if (w->ctx->stats)
        w->ctx->stats->files_opened++;
    bool allow_nr = opt->mode == MT_MODE_GREP &&
                    opt->devices_action != 1;
    return search_fd_internal(w, fd, true, disp_path, disp_len, false,
                              is_root, allow_nr);
}

int search_stdin(struct search_worker *w) {
    const struct options *opt = w->ctx->opt;
    const char *p = opt->label && *opt->label
                        ? opt->label
                        : ((opt->mode == MT_MODE_RIPGREP)
                               ? "<stdin>"
                               : "(standard input)");
    return search_fd_internal(w, STDIN_FILENO, false, p, strlen(p), true,
                              true, false);
}
