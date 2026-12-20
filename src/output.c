#include "mtgrep.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <strings.h>

static bool parse_ansi256_color(const char *val, int *out) {
    if (val[0] == '0' && val[1] == 'x') {
        if (!val[2])
            return false;
        unsigned long n = strtoul(val + 2, NULL, 16);
        if (n > 255 || val[2 + strspn(val + 2, "0123456789abcdefABCDEF")] != '\0')
            return false;
        *out = (int)n;
        return true;
    }
    if (!*val)
        return false;
    for (const char *p = val; *p; p++)
        if (*p < '0' || *p > '9')
            return false;
    unsigned long n = strtoul(val, NULL, 10);
    if (n > 255)
        return false;
    *out = (int)n;
    return true;
}

void out_buf_init(struct out_buf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void out_buf_free(struct out_buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

void output_init(struct output_state *st, const struct options *opt,
                 atomic_bool *stop_flag) {
    memset(st, 0, sizeof(*st));
    st->fd = STDOUT_FILENO;
    pthread_mutex_init(&st->lock, NULL);
    st->mode = opt->mode;
    st->color_when = opt->color;
    atomic_init(&st->pipe_error, false);
    atomic_init(&st->bytes_printed, 0);
    st->stop_flag = stop_flag;
    st->null_sep = opt->null_sep;
    st->line_buffered = opt->line_buffered;
    bool color = false;
    if (opt->color == MT_COLOR_ALWAYS)
        color = true;
    else if (opt->color == MT_COLOR_AUTO)
        color = isatty(STDOUT_FILENO) != 0 && !opt->null_sep;
    st->color = color;
    if (!color)
        return;
    if (opt->mode == MT_MODE_GREP) {
        st->sgr_path = xstrdup("\x1b[35m\x1b[K");
        st->sgr_line = xstrdup("\x1b[32m\x1b[K");
        st->sgr_column = xstrdup("\x1b[32m\x1b[K");
        st->sgr_match = xstrdup("\x1b[01;31m\x1b[K");
        st->sgr_sep = xstrdup("\x1b[36m\x1b[K");
        st->sgr_reset = xstrdup("\x1b[m\x1b[K");
    } else {
        enum { SLOT_PATH = 0, SLOT_LINE, SLOT_COLUMN, SLOT_MATCH, SLOT_HIGHLIGHT, NSLOT };
        struct color_slot {
            bool none;
            bool has_fg, has_bg;
            bool bold, intense, underline, italic;
            bool fg256, bg256;
            int fg, bg;
        };
        struct color_slot slots[NSLOT];
        memset(slots, 0, sizeof(slots));
        /* Defaults matching ripgrep. */
        slots[SLOT_PATH].has_fg = true;
        slots[SLOT_PATH].fg = 5;       /* magenta */
        slots[SLOT_LINE].has_fg = true;
        slots[SLOT_LINE].fg = 2;       /* green */
        slots[SLOT_COLUMN].none = true;
        slots[SLOT_MATCH].has_fg = true;
        slots[SLOT_MATCH].fg = 1;      /* red */
        slots[SLOT_MATCH].bold = true;
        slots[SLOT_HIGHLIGHT].none = true;

        static const char *color_names[] = {"black", "red", "green",
                                            "yellow", "blue", "magenta",
                                            "cyan", "white"};
        for (size_t si = 0; si < opt->color_specs.n; si++) {
            const char *spec = opt->color_specs.v[si];
            const char *c1 = strchr(spec, ':');
            if (!c1)
                continue;
            size_t tl = (size_t)(c1 - spec);
            int slot = -1;
            if (tl == 4 && strncmp(spec, "path", 4) == 0)
                slot = SLOT_PATH;
            else if (tl == 4 && strncmp(spec, "line", 4) == 0)
                slot = SLOT_LINE;
            else if (tl == 6 && strncmp(spec, "column", 6) == 0)
                slot = SLOT_COLUMN;
            else if (tl == 5 && strncmp(spec, "match", 5) == 0)
                slot = SLOT_MATCH;
            else if (tl == 9 && strncmp(spec, "highlight", 9) == 0)
                slot = SLOT_HIGHLIGHT;
            if (slot < 0)
                continue;
            const char *attr = c1 + 1;
            if (strcmp(attr, "none") == 0) {
                slots[slot] = (struct color_slot){0};
                slots[slot].none = true;
                continue;
            }
            const char *c2 = strchr(attr, ':');
            if (!c2)
                continue;
            size_t al = (size_t)(c2 - attr);
            const char *val = c2 + 1;
            if (al == 2 && strncmp(attr, "fg", 2) == 0) {
                int idx = -1;
                for (int k = 0; k < 8; k++)
                    if (strcasecmp(val, color_names[k]) == 0)
                        idx = k;
                if (idx >= 0) {
                    slots[slot].none = false;
                    slots[slot].has_fg = true;
                    slots[slot].fg256 = false;
                    slots[slot].fg = idx;
                    continue;
                }
                int n = 0;
                if (!parse_ansi256_color(val, &n))
                    continue;
                slots[slot].none = false;
                slots[slot].has_fg = true;
                slots[slot].fg256 = true;
                slots[slot].fg = n;
            } else if (al == 2 && strncmp(attr, "bg", 2) == 0) {
                int idx = -1;
                for (int k = 0; k < 8; k++)
                    if (strcasecmp(val, color_names[k]) == 0)
                        idx = k;
                if (idx >= 0) {
                    slots[slot].none = false;
                    slots[slot].has_bg = true;
                    slots[slot].bg256 = false;
                    slots[slot].bg = idx;
                    continue;
                }
                int n = 0;
                if (!parse_ansi256_color(val, &n))
                    continue;
                slots[slot].none = false;
                slots[slot].has_bg = true;
                slots[slot].bg256 = true;
                slots[slot].bg = n;
            } else if (al == 5 && strncmp(attr, "style", 5) == 0) {
                slots[slot].none = false;
                if (strcasecmp(val, "bold") == 0)
                    slots[slot].bold = true;
                else if (strcasecmp(val, "nobold") == 0)
                    slots[slot].bold = false;
                else if (strcasecmp(val, "intense") == 0)
                    slots[slot].intense = true;
                else if (strcasecmp(val, "nointense") == 0)
                    slots[slot].intense = false;
                else if (strcasecmp(val, "underline") == 0)
                    slots[slot].underline = true;
                else if (strcasecmp(val, "nounderline") == 0)
                    slots[slot].underline = false;
                else if (strcasecmp(val, "italic") == 0)
                    slots[slot].italic = true;
                else if (strcasecmp(val, "noitalic") == 0)
                    slots[slot].italic = false;
            }
        }
        char *built[NSLOT];
        for (int sl = 0; sl < NSLOT; sl++) {
            if (slots[sl].none) {
                built[sl] = xstrdup(sl == SLOT_HIGHLIGHT ? "" : "\x1b[0m");
                continue;
            }
            char seq[128];
            size_t pos = 0;
            seq[pos++] = '\x1b';
            int n = snprintf(seq + pos, sizeof(seq) - pos, "[0m");
            pos += (size_t)n;
            if (slots[sl].bold)
                pos += (size_t)snprintf(seq + pos, sizeof(seq) - pos, "\x1b[1m");
            if (slots[sl].italic)
                pos += (size_t)snprintf(seq + pos, sizeof(seq) - pos, "\x1b[3m");
            if (slots[sl].underline)
                pos += (size_t)snprintf(seq + pos, sizeof(seq) - pos, "\x1b[4m");
            if (slots[sl].has_fg) {
                if (slots[sl].fg256)
                    pos += (size_t)snprintf(seq + pos, sizeof(seq) - pos,
                                            "\x1b[38;5;%dm", slots[sl].fg);
                else if (slots[sl].intense)
                    pos += (size_t)snprintf(seq + pos, sizeof(seq) - pos,
                                            "\x1b[38;5;%dm", 8 + slots[sl].fg);
                else
                    pos += (size_t)snprintf(seq + pos, sizeof(seq) - pos,
                                            "\x1b[%dm", 30 + slots[sl].fg);
            }
            if (slots[sl].has_bg) {
                if (slots[sl].bg256)
                    pos += (size_t)snprintf(seq + pos, sizeof(seq) - pos,
                                            "\x1b[48;5;%dm", slots[sl].bg);
                else if (slots[sl].intense)
                    pos += (size_t)snprintf(seq + pos, sizeof(seq) - pos,
                                            "\x1b[48;5;%dm", 8 + slots[sl].bg);
                else
                    pos += (size_t)snprintf(seq + pos, sizeof(seq) - pos,
                                            "\x1b[%dm", 40 + slots[sl].bg);
            }
            built[sl] = xstrdup(seq);
        }
        st->sgr_path = built[0];
        st->sgr_line = built[1];
        st->sgr_column = built[2];
        st->sgr_match = built[3];
        st->sgr_highlight = built[4];
        st->sgr_sep = xstrdup("");
        st->sgr_reset = xstrdup("\x1b[0m");
    }
}

void output_destroy(struct output_state *st) {
    free(st->sgr_path);
    free(st->sgr_line);
    free(st->sgr_column);
    free(st->sgr_match);
    free(st->sgr_highlight);
    free(st->sgr_sep);
    free(st->sgr_reset);
    pthread_mutex_destroy(&st->lock);
    memset(st, 0, sizeof(*st));
}

static bool output_stopping(struct output_state *st) {
    if (st->stop_flag &&
        atomic_load_explicit(st->stop_flag, memory_order_relaxed))
        return true;
    return atomic_load_explicit(&mtgrep_signal_stop, memory_order_relaxed);
}

static void write_all(int fd, const char *p, size_t n,
                      struct output_state *st) {
    while (n > 0) {
        if (output_stopping(st)) {
            atomic_store_explicit(&st->pipe_error, true,
                                  memory_order_relaxed);
            return;
        }
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) {
                if (output_stopping(st)) {
                    atomic_store_explicit(&st->pipe_error, true,
                                          memory_order_relaxed);
                    return;
                }
                continue;
            }
            if (errno == EPIPE) {
                atomic_store_explicit(&st->pipe_error, true,
                                      memory_order_relaxed);
                if (st->stop_flag)
                    atomic_store_explicit(st->stop_flag, true,
                                          memory_order_relaxed);
            }
            return;
        }
        if (w == 0)
            return;
        atomic_fetch_add_explicit(&st->bytes_printed, (uint64_t)w,
                                  memory_order_relaxed);
        p += (size_t)w;
        n -= (size_t)w;
    }
}

void out_buf_flush(struct out_buf *b, struct output_state *st) {
    if (b->len == 0)
        return;
    if (atomic_load_explicit(&st->pipe_error, memory_order_relaxed)) {
        b->len = 0;
        return;
    }
    pthread_mutex_lock(&st->lock);
    if (!atomic_load_explicit(&st->pipe_error, memory_order_relaxed))
        write_all(st->fd, b->data, b->len, st);
    pthread_mutex_unlock(&st->lock);
    b->len = 0;
}

void out_buf_maybe_flush(struct out_buf *b, struct output_state *st) {
    if (b->len >= MT_OUT_BUF_CAP || (st && st->line_buffered))
        out_buf_flush(b, st);
}

void out_append(struct out_buf *b, struct output_state *st,
                const char *p, size_t n) {
    if (n == 0)
        return;
    if (st && atomic_load_explicit(&st->pipe_error, memory_order_relaxed))
        return;
    if (!b->data) {
        b->cap = MT_OUT_BUF_CAP;
        b->data = xmalloc(b->cap);
    }
    if (n > SIZE_MAX - b->len)
        abort();
    size_t need = b->len + n;
    if (need > b->cap) {
        size_t nc = b->cap;
        while (nc < need) {
            if (nc > SIZE_MAX / 2) {
                nc = need;
                break;
            }
            nc *= 2;
        }
        b->data = xrealloc(b->data, nc);
        b->cap = nc;
    }
    memcpy(b->data + b->len, p, n);
    b->len += n;
    if (st && st->line_buffered && p[n - 1] == '\n')
        out_buf_flush(b, st);
}

void out_append_cstr(struct out_buf *b, struct output_state *st,
                     const char *s) {
    out_append(b, st, s, strlen(s));
}

void out_append_u64(struct out_buf *b, struct output_state *st, uint64_t v) {
    char tmp[32];
    size_t i = sizeof(tmp);
    do {
        tmp[--i] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    out_append(b, st, tmp + i, sizeof(tmp) - i);
}

void out_append_sgr(struct out_buf *b, struct output_state *st,
                    const char *sgr, const char *data, size_t len) {
    if (!st || !st->color || !sgr || !*sgr) {
        out_append(b, st, data, len);
        return;
    }
    out_append_cstr(b, st, sgr);
    out_append(b, st, data, len);
    out_append_cstr(b, st, st->sgr_reset ? st->sgr_reset : "\x1b[0m");
}

void out_append_sep(struct out_buf *b, struct output_state *st, char sep) {
    if (st && st->color && st->sgr_sep && *st->sgr_sep) {
        out_append_cstr(b, st, st->sgr_sep);
        out_append(b, st, &sep, 1);
        out_append_cstr(b, st, st->sgr_reset);
    } else if (st && st->color && st->mode == MT_MODE_RIPGREP) {
        out_append(b, st, &sep, 1);
    } else {
        out_append(b, st, &sep, 1);
    }
}
