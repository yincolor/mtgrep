#include "mtgrep.h"
#include "ignore.h"
#include "glob.h"
#include "mt_regex.h"
#include "simd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <limits.h>
#ifndef _WIN32
#include <sys/resource.h>
#endif

/* Traversal and work scheduling adapted from fnd src/traverse.c / queue.c
   (AGPL-3.0), simplified to mtgrep's directory/file-batch model. */

#define DENT_BUF_SIZE (256 * 1024)
#define BATCH_FILES 512
#define MAX_THREADS 256
#define FD_RESERVE 32
#define FD_PER_THREAD 8

static int fd_limited_threads(void) {
#ifdef _WIN32
    return MAX_THREADS;
#else
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0 ||
        rl.rlim_cur == RLIM_INFINITY)
        return MAX_THREADS;
    uint64_t soft = (uint64_t)rl.rlim_cur;
    if (soft <= FD_RESERVE)
        return 1;
    uint64_t n = (soft - FD_RESERVE) / FD_PER_THREAD;
    if (n < 1)
        n = 1;
    if (n > MAX_THREADS)
        n = MAX_THREADS;
    return (int)n;
#endif
}

atomic_bool mtgrep_signal_stop;
atomic_int mtgrep_signal_number;

enum work_kind {
    WORK_DIR = 0,
    WORK_FILES,
    WORK_SINGLE,
    WORK_STDIN
};

struct file_ref {
    uint32_t off;
    uint32_t len;
    uint8_t d_type;
};

struct id_node {
    atomic_int refcount;
    struct id_node *parent;
    uint64_t dev;
    uint64_t ino;
};

static struct id_node *id_node_ref(struct id_node *n);

static struct id_node *id_node_new(struct id_node *parent, uint64_t dev,
                                   uint64_t ino) {
    struct id_node *n = xcalloc(1, sizeof(*n));
    atomic_init(&n->refcount, 1);
    n->parent = parent ? id_node_ref(parent) : NULL;
    n->dev = dev;
    n->ino = ino;
    return n;
}

static struct id_node *id_node_ref(struct id_node *n) {
    if (n)
        atomic_fetch_add_explicit(&n->refcount, 1, memory_order_relaxed);
    return n;
}

static void id_node_unref(struct id_node *n) {
    while (n) {
        int old = (int)atomic_fetch_sub_explicit(&n->refcount, 1,
                                                 memory_order_acq_rel);
        if (old > 1)
            break;
        struct id_node *parent = n->parent;
        free(n);
        n = parent;
    }
}

static bool id_chain_contains(const struct id_node *n, uint64_t dev,
                              uint64_t ino) {
    for (; n; n = n->parent) {
        if (n->dev == dev && n->ino == ino)
            return true;
    }
    return false;
}

struct work_item {
    enum work_kind kind;
    char *fs_dir;
    char *disp_dir;
    size_t disp_len;
    char *rel_dir;
    uint32_t depth;
    int root_idx;
    bool in_git;
    bool is_root;
    bool root_dev_set;
    uint64_t root_dev;
    struct ignore_set *ign;
    struct id_node *chain;
    /* WORK_FILES */
    char *names;
    size_t names_len;
    size_t names_cap;
    struct file_ref *files;
    size_t nfiles;
    size_t files_cap;
};

struct batch_builder {
    char *names;
    size_t names_len;
    size_t names_cap;
    struct file_ref *files;
    size_t nfiles;
    size_t files_cap;
};

struct traverse_ctx;
struct thread_arg;

struct worker {
    struct traverse_ctx *tc;
    struct search_worker *sw;
    struct search_ctx sctx;
    struct worker_stats stats;
    char *dentbuf;
    size_t dentcap;
    char *fsbuf;
    size_t fscap;
    char *dispbuf;
    size_t dispcap;
    char *relbuf;
    size_t relcap;
    struct batch_builder bb;
};

struct collected_file {
    char *fs_path;
    char *disp_path;
    size_t disp_len;
    bool is_root;
};

struct traverse_ctx {
    const struct options *opt;
    struct options *opt_mut;
    struct pattern_set ps;
    struct output_state out;
    atomic_bool stop;
    atomic_bool found;
    atomic_bool had_error;
    atomic_int ctx_groups;
    atomic_int heading_groups;
    bool quiet_stop;
    bool ready_for_threads;
    atomic_bool helpers_started;
    mt_thread_t *helper_threads;
    struct thread_arg *helper_args;
    int helpers_created;
    struct ignore_config igcfg;
    mt_mutex_t qlock;
    mt_cond_t qcond;
    struct work_item **q;
    size_t qcap;
    size_t qhead;
    size_t qtail;
    size_t qcount;
    struct work_item **hq;
    size_t hqcap;
    size_t hqhead;
    size_t hqtail;
    size_t hqcount;
    size_t pending;
    int nthreads;
    struct worker *workers;
    struct collected_file *collected;
    size_t ncollected;
    size_t cap_collected;
};

struct thread_arg {
    struct traverse_ctx *tc;
    int idx;
};

static void destroy_item(struct work_item *it) {
    if (!it)
        return;
    free(it->fs_dir);
    free(it->disp_dir);
    free(it->rel_dir);
    if (it->ign)
        ignore_set_unref(it->ign);
    if (it->chain)
        id_node_unref(it->chain);
    free(it->names);
    free(it->files);
    free(it);
}

static void maybe_spawn_helpers(struct traverse_ctx *tc);
static void *worker_thread(void *arg);

static void ring_push(struct work_item ***arr, size_t *cap, size_t *head,
                      size_t *tail, size_t *count, struct work_item *it) {
    if (*count == *cap) {
        size_t ncap = *cap ? *cap * 2 : 64;
        struct work_item **nq = xmalloc(ncap * sizeof(*nq));
        for (size_t i = 0; i < *count; i++)
            nq[i] = (*arr)[(*head + i) % *cap];
        free(*arr);
        *arr = nq;
        *cap = ncap;
        *head = 0;
        *tail = *count;
    }
    (*arr)[*tail] = it;
    *tail = (*tail + 1) % *cap;
    (*count)++;
}

static struct work_item *ring_pop(struct work_item **arr, size_t cap,
                                  size_t *head, size_t *tail, size_t *count) {
    if (*count == 0)
        return NULL;
    struct work_item *it = arr[*head];
    *head = (*head + 1) % cap;
    (*count)--;
    return it;
}

static void q_push(struct traverse_ctx *tc, struct work_item *it) {
    mt_mutex_lock(&tc->qlock);
    if (it->kind == WORK_DIR)
        ring_push(&tc->q, &tc->qcap, &tc->qhead, &tc->qtail, &tc->qcount, it);
    else
        ring_push(&tc->hq, &tc->hqcap, &tc->hqhead, &tc->hqtail,
                  &tc->hqcount, it);
    tc->pending++;
    mt_cond_signal(&tc->qcond);
    mt_mutex_unlock(&tc->qlock);
    maybe_spawn_helpers(tc);
}

static bool stop_requested(void) {
    return atomic_load_explicit(&mtgrep_signal_stop, memory_order_relaxed);
}

static struct work_item *q_pop(struct traverse_ctx *tc) {
    mt_mutex_lock(&tc->qlock);
    for (;;) {
        struct work_item *it = ring_pop(tc->hq, tc->hqcap, &tc->hqhead,
                                        &tc->hqtail, &tc->hqcount);
        if (!it)
            it = ring_pop(tc->q, tc->qcap, &tc->qhead, &tc->qtail,
                          &tc->qcount);
        if (it) {
            mt_mutex_unlock(&tc->qlock);
            return it;
        }
        if (tc->pending == 0 || stop_requested() ||
            atomic_load_explicit(&tc->stop, memory_order_relaxed)) {
            mt_mutex_unlock(&tc->qlock);
            return NULL;
        }
        mt_cond_timedwait_ms(&tc->qcond, &tc->qlock, 50);
    }
}

static void q_done(struct traverse_ctx *tc) {
    mt_mutex_lock(&tc->qlock);
    if (tc->pending > 0)
        tc->pending--;
    if (tc->pending == 0)
        mt_cond_broadcast(&tc->qcond);
    mt_mutex_unlock(&tc->qlock);
}

static void maybe_spawn_helpers(struct traverse_ctx *tc) {
    if (tc->nthreads <= 1 || !tc->ready_for_threads)
        return;
    mt_mutex_lock(&tc->qlock);
    /* Width-adaptive lazy startup: keep at least one queued item per
     * thread, spawning helpers as the frontier widens.  Deep/narrow
     * trees (or small inputs) avoid creating threads that never get
     * useful parallel work, while wide trees ramp to all workers. */
    size_t want_helpers = 0;
    if (tc->pending > 1) {
        want_helpers = tc->pending - 1;
        size_t max_helpers = (size_t)(tc->nthreads - 1);
        if (want_helpers > max_helpers)
            want_helpers = max_helpers;
    }
    if (want_helpers > 0)
        atomic_store_explicit(&tc->helpers_started, true,
                              memory_order_relaxed);
    while ((size_t)tc->helpers_created < want_helpers) {
        int i = tc->helpers_created + 1;
        tc->helper_args[i - 1].tc = tc;
        tc->helper_args[i - 1].idx = i;
        if (mt_thread_create(&tc->helper_threads[i - 1], worker_thread,
                          &tc->helper_args[i - 1]) != 0)
            break;
        tc->helpers_created++;
    }
    mt_mutex_unlock(&tc->qlock);
}

static void ensure_buf(char **buf, size_t *cap, size_t need) {
    if (*cap >= need)
        return;
    size_t nc = *cap ? *cap : 256;
    while (nc < need) {
        if (nc > SIZE_MAX / 2) {
            nc = need;
            break;
        }
        nc *= 2;
    }
    *buf = xrealloc(*buf, nc);
    *cap = nc;
}

/* Join a + "/" + b into buf; returns resulting length. */
static size_t build_join(char **buf, size_t *cap, const char *a, size_t alen,
                         const char *b, size_t blen) {
    if (alen == 0) {
        ensure_buf(buf, cap, blen + 1);
        memcpy(*buf, b, blen);
        (*buf)[blen] = '\0';
        return blen;
    }
    bool need_slash = !(alen == 1 && a[0] == '/');
    if (alen > 0 && a[alen - 1] == '/')
        need_slash = false;
    size_t need = alen + (need_slash ? 1 : 0) + blen + 1;
    ensure_buf(buf, cap, need);
    memcpy(*buf, a, alen);
    size_t pos = alen;
    if (need_slash)
        (*buf)[pos++] = '/';
    memcpy(*buf + pos, b, blen);
    pos += blen;
    (*buf)[pos] = '\0';
    return pos;
}

static char *join_dup(const char *a, size_t alen, const char *b, size_t blen) {
    bool need_slash = alen > 0 && !(alen == 1 && a[0] == '/') &&
                      a[alen - 1] != '/';
    size_t need = alen + (need_slash ? 1 : 0) + blen + 1;
    char *out = xmalloc(need);
    memcpy(out, a, alen);
    size_t pos = alen;
    if (need_slash)
        out[pos++] = '/';
    memcpy(out + pos, b, blen);
    pos += blen;
    out[pos] = '\0';
    return out;
}

static bool glob_filters_allow(const struct options *opt, const char *rel,
                               size_t rel_len, const char *name,
                               size_t name_len, bool is_dir) {
    if (opt->globs.n == 0)
        return true;
    bool any_positive = false;
    for (size_t i = 0; i < opt->globs.n; i++)
        if (!opt->globs.v[i].negated)
            any_positive = true;
    for (size_t i = 0; i < opt->globs.n; i++) {
        const struct glob_filter *f = &opt->globs.v[i];
        bool m = f->path_mode
                     ? glob_match_n(f->pat, rel, rel_len)
                     : glob_match_n(f->pat, name, name_len);
        if (m)
            return !f->negated;
    }
    if (is_dir)
        return true;
    return !any_positive;
}

static bool pre_applies(const struct options *opt, const char *name,
                        size_t name_len, const char *disp, size_t disp_len) {
    if (!opt->pre_command)
        return false;
    if (opt->pre_globs.n == 0)
        return true;
    for (size_t i = 0; i < opt->pre_globs.n; i++) {
        const struct glob_filter *f = &opt->pre_globs.v[i];
        if (f->path_mode) {
            if (glob_match_n(f->pat, disp, disp_len))
                return true;
        } else if (glob_match_n(f->pat, name, name_len)) {
            return true;
        }
    }
    return false;
}

static bool grep_globs_match(const struct glob_filters *gf, const char *name,
                              size_t name_len) {
    for (size_t i = 0; i < gf->n; i++) {
        if (glob_match_n(gf->v[i].pat, name, name_len))
            return true;
    }
    return false;
}

static bool type_filters_allow(const struct options *opt, const char *rel,
                               size_t rel_len, const char *name,
                               size_t name_len) {
    if (opt->type_includes.n == 0 && opt->type_excludes.n == 0)
        return true;
    bool included = false;
    if (opt->type_includes.n > 0) {
        for (size_t i = 0; i < opt->type_includes.n; i++) {
            const struct type_def *td =
                type_find(&opt->types, opt->type_includes.v[i]);
            if (td && type_rule_matches(td, rel, rel_len, name, name_len)) {
                included = true;
                break;
            }
        }
        if (!included)
            return false;
    }
    for (size_t i = 0; i < opt->type_excludes.n; i++) {
        const struct type_def *td =
            type_find(&opt->types, opt->type_excludes.v[i]);
        if (td && type_rule_matches(td, rel, rel_len, name, name_len))
            return false;
    }
    return true;
}

static void collect_add(struct traverse_ctx *tc, const char *fs_path,
                        const char *disp_path, size_t disp_len, bool is_root) {
    if (tc->ncollected == tc->cap_collected) {
        size_t nc = tc->cap_collected ? tc->cap_collected * 2 : 128;
        tc->collected = xreallocarray(tc->collected, nc,
                                      sizeof(*tc->collected));
        tc->cap_collected = nc;
    }
    struct collected_file *cf = &tc->collected[tc->ncollected++];
    cf->fs_path = xstrdup(fs_path);
    cf->disp_path = xstrndup(disp_path, disp_len);
    cf->disp_len = disp_len;
    cf->is_root = is_root;
}

static void builder_reset(struct batch_builder *bb) {
    free(bb->names);
    free(bb->files);
    memset(bb, 0, sizeof(*bb));
}

static void builder_add(struct batch_builder *bb, const char *name,
                        size_t nlen, unsigned char d_type) {
    if (bb->nfiles == bb->files_cap) {
        size_t nc = bb->files_cap ? bb->files_cap * 2 : 128;
        bb->files = xreallocarray(bb->files, nc, sizeof(*bb->files));
        bb->files_cap = nc;
    }
    size_t need = bb->names_len + nlen + 1;
    if (need > bb->names_cap) {
        size_t nc = bb->names_cap ? bb->names_cap * 2 : 4096;
        while (nc < need) {
            if (nc > SIZE_MAX / 2) {
                nc = need;
                break;
            }
            nc *= 2;
        }
        bb->names = xrealloc(bb->names, nc);
        bb->names_cap = nc;
    }
    uint32_t off = (uint32_t)bb->names_len;
    memcpy(bb->names + off, name, nlen);
    bb->names[off + nlen] = '\0';
    bb->names_len += nlen + 1;
    bb->files[bb->nfiles].off = off;
    bb->files[bb->nfiles].len = (uint32_t)nlen;
    bb->files[bb->nfiles].d_type = d_type;
    bb->nfiles++;
}

static void flush_batch(struct worker *w, const struct work_item *dir_item,
                        bool in_git) {
    struct batch_builder *bb = &w->bb;
    if (bb->nfiles == 0)
        return;
    size_t total = bb->nfiles;
    size_t chunks = (size_t)(w->tc->nthreads > 0 ? w->tc->nthreads : 1);
    if (chunks > total)
        chunks = total;
    if (chunks < 1)
        chunks = 1;
    size_t base = total / chunks;
    size_t rem = total % chunks;
    size_t idx = 0;
    for (size_t c = 0; c < chunks; c++) {
        size_t take = base + (c < rem ? 1 : 0);
        if (take == 0)
            continue;
        struct work_item *fi = xcalloc(1, sizeof(*fi));
        fi->kind = WORK_FILES;
        fi->fs_dir = xstrdup(dir_item->fs_dir);
        fi->disp_dir = xstrdup(dir_item->disp_dir ? dir_item->disp_dir : "");
        fi->disp_len = dir_item->disp_len;
        fi->depth = dir_item->depth;
        fi->root_idx = dir_item->root_idx;
        fi->in_git = in_git;
        fi->root_dev_set = dir_item->root_dev_set;
        fi->root_dev = dir_item->root_dev;
        fi->files = xmalloc(take * sizeof(*fi->files));
        fi->nfiles = take;
        fi->files_cap = take;
        size_t nlen_total = 0;
        for (size_t j = 0; j < take; j++) {
            struct file_ref *src = &bb->files[idx + j];
            nlen_total += (size_t)src->len + 1;
        }
        fi->names = xmalloc(nlen_total ? nlen_total : 1);
        fi->names_cap = nlen_total;
        fi->names_len = 0;
        for (size_t j = 0; j < take; j++) {
            struct file_ref *src = &bb->files[idx + j];
            size_t off = fi->names_len;
            memcpy(fi->names + off, bb->names + src->off, src->len);
            fi->names[off + src->len] = '\0';
            fi->names_len += (size_t)src->len + 1;
            fi->files[j].off = (uint32_t)off;
            fi->files[j].len = src->len;
            fi->files[j].d_type = src->d_type;
        }
        idx += take;
        q_push(w->tc, fi);
    }
    builder_reset(bb);
}

static void report_err(const struct options *opt, const char *path,
                       size_t plen, int err) {
    if (opt->no_messages)
        return;
    fprintf(stderr, "mtgrep: %.*s: %s\n", (int)plen, path, strerror(err));
}

static void process_dir(struct worker *w, struct work_item *item) {
    struct traverse_ctx *tc = w->tc;
    const struct options *opt = tc->opt;
    int dirfd = mt_open_path_retry(AT_FDCWD, item->fs_dir,
                                   O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0) {
        if (item->is_root) {
            report_err(opt, item->fs_dir, strlen(item->fs_dir), errno);
            atomic_store_explicit(&tc->had_error, true, memory_order_relaxed);
        } else {
            report_err(opt, item->fs_dir, strlen(item->fs_dir), errno);
            atomic_store_explicit(&tc->had_error, true, memory_order_relaxed);
        }
        return;
    }
    w->stats.dirs_scanned++;
    bool in_git = item->in_git;
    struct ignore_set *ig = NULL;
    if (tc->igcfg.enabled || true) {
        struct ignore_set *entered =
            ignore_set_enter(item->ign, item->fs_dir, dirfd, &in_git,
                             &tc->igcfg);
        ig = entered;
    }
    if (!w->dentbuf) {
        w->dentcap = DENT_BUF_SIZE;
        w->dentbuf = xmalloc(w->dentcap);
    }
    for (;;) {
        if (stop_requested() ||
            atomic_load_explicit(&tc->stop, memory_order_relaxed))
            break;
        ssize_t n = mt_getdents(dirfd, w->dentbuf, w->dentcap);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            report_err(opt, item->fs_dir, strlen(item->fs_dir), errno);
            break;
        }
        if (n == 0)
            break;
        size_t pos = 0;
        while (pos + offsetof(struct mt_dirent64, d_name) <= (size_t)n) {
            struct mt_dirent64 *d =
                (struct mt_dirent64 *)(void *)(w->dentbuf + pos);
            if (d->d_reclen < offsetof(struct mt_dirent64, d_name) + 1 ||
                pos + d->d_reclen > (size_t)n)
                break;
            size_t maxname =
                d->d_reclen - offsetof(struct mt_dirent64, d_name);
            const char *name = d->d_name;
            size_t nlen = strnlen(name, maxname);
            pos += d->d_reclen;
            if (nlen == 0)
                continue;
            if (nlen == 1 && name[0] == '.')
                continue;
            if (nlen == 2 && name[0] == '.' && name[1] == '.')
                continue;
            unsigned char dt = d->d_type;
            bool is_dir = false, is_file = false, is_symlink = false;
            struct stat st;
            bool have_st = false;
            if (dt == DT_DIR) {
                is_dir = true;
            } else if (dt == DT_REG) {
                is_file = true;
            } else if (dt == DT_LNK) {
                is_symlink = true;
            } else if (dt == DT_UNKNOWN) {
                if (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
                    continue;
                have_st = true;
                if (S_ISLNK(st.st_mode)) {
                    is_symlink = true;
                } else if (S_ISDIR(st.st_mode)) {
                    is_dir = true;
                } else if (S_ISREG(st.st_mode)) {
                    is_file = true;
                } else if (opt->mode == MT_MODE_GREP &&
                           opt->devices_action != 1) {
                    is_file = true;
                } else {
                    continue;
                }
            } else {
                if (opt->mode == MT_MODE_GREP &&
                    opt->devices_action != 1)
                    is_file = true;
                else
                    continue; /* special files */
            }
            size_t item_fslen = strlen(item->fs_dir);
            build_join(&w->fsbuf, &w->fscap, item->fs_dir, item_fslen, name,
                       nlen);
            if (is_symlink) {
                if (!opt->follow)
                    continue;
                if (fstatat(dirfd, name, &st, 0) != 0) {
                    int err = errno;
                    report_err(opt, w->fsbuf, strlen(w->fsbuf), err);
                    atomic_store_explicit(&tc->had_error, true,
                                          memory_order_relaxed);
                    continue;
                }
                have_st = true;
                is_symlink = false;
                if (S_ISDIR(st.st_mode)) {
                    is_dir = true;
                } else if (S_ISREG(st.st_mode)) {
                    is_file = true;
                    dt = DT_REG;
                } else {
                    continue;
                }
            }
            if (is_dir && (opt->follow || opt->one_file_system) && !have_st) {
                if (fstatat(dirfd, name, &st, 0) != 0)
                    continue;
                have_st = true;
            }
            const char *rel_dir = item->rel_dir ? item->rel_dir : "";
            size_t rel_dir_len = strlen(rel_dir);
            size_t rellen = build_join(&w->relbuf, &w->relcap, rel_dir,
                                       rel_dir_len, name, nlen);
            bool glob_positive_bypass = false;
            if (!is_dir) {
                bool any_pos = false;
                for (size_t gi = 0; gi < opt->globs.n; gi++)
                    if (!opt->globs.v[gi].negated)
                        any_pos = true;
                bool matched = false, allow = !any_pos;
                for (size_t gi = 0; gi < opt->globs.n; gi++) {
                    const struct glob_filter *f = &opt->globs.v[gi];
                    bool m = f->path_mode ? glob_match_n(f->pat, w->relbuf, rellen)
                                          : glob_match_n(f->pat, name, nlen);
                    if (m) {
                        matched = true;
                        allow = !f->negated;
                    }
                }
                if (!matched && any_pos)
                    continue;
                if (matched && !allow)
                    continue;
                if (matched && allow && any_pos)
                    glob_positive_bypass = true;
                if (opt->max_depth_set && item->depth + 1 > opt->max_depth)
                    continue;
            }
            if (is_dir) {
                if (opt->mode == MT_MODE_GREP &&
                    opt->grep_dir_excludes.n > 0 &&
                    grep_globs_match(&opt->grep_dir_excludes, name, nlen))
                    continue;
                if (name[0] == '.' && !opt->hidden)
                    continue;
                if (ig && ignore_is_ignored(ig, w->fsbuf, name, true))
                    continue;
                if (opt->max_depth_set &&
                    item->depth + 1 >= opt->max_depth)
                    continue;
                if (opt->one_file_system && have_st && item->root_dev_set &&
                    st.st_dev != item->root_dev)
                    continue;
                if (!glob_filters_allow(opt, w->relbuf, rellen, name, nlen,
                                        true))
                    continue;
                struct id_node *child_chain = NULL;
                if (opt->follow) {
                    if (!have_st)
                        continue;
                    if (id_chain_contains(item->chain, (uint64_t)st.st_dev,
                                          (uint64_t)st.st_ino)) {
                        if (!opt->no_messages)
                            fprintf(stderr,
                                    "mtgrep: File system loop found: %s points to an ancestor\n",
                                    w->fsbuf);
                        atomic_store_explicit(&tc->had_error, true,
                                              memory_order_relaxed);
                        continue;
                    }
                    child_chain =
                        id_node_new(item->chain, (uint64_t)st.st_dev,
                                    (uint64_t)st.st_ino);
                }
                struct work_item *child = xcalloc(1, sizeof(*child));
                child->kind = WORK_DIR;
                child->fs_dir = xstrdup(w->fsbuf);
                child->disp_dir = join_dup(item->disp_dir ? item->disp_dir : "",
                                           item->disp_len, name, nlen);
                child->disp_len = strlen(child->disp_dir);
                child->rel_dir = xstrdup(w->relbuf);
                child->depth = item->depth + 1;
                child->root_idx = item->root_idx;
                child->in_git = in_git;
                child->is_root = false;
                child->root_dev_set = item->root_dev_set;
                child->root_dev = item->root_dev;
                child->ign = ignore_set_ref(ig);
                child->chain = child_chain;
                q_push(tc, child);
            } else if (is_file) {
                if (opt->mode == MT_MODE_GREP) {
                    if (opt->grep_includes.n > 0 &&
                        !grep_globs_match(&opt->grep_includes, name, nlen))
                        continue;
                    if (opt->grep_excludes.n > 0 &&
                        grep_globs_match(&opt->grep_excludes, name, nlen))
                        continue;
                }
                if (!glob_positive_bypass) {
                    if (name[0] == '.' && !opt->hidden)
                        continue;
                    if (ig && ignore_is_ignored(ig, w->fsbuf, name, false))
                        continue;
                }
                if (!type_filters_allow(opt, w->relbuf, rellen, name, nlen))
                    continue;
                builder_add(&w->bb, name, nlen, dt);
                if (w->bb.nfiles >= BATCH_FILES)
                    flush_batch(w, item, in_git);
            }
        }
    }
    flush_batch(w, item, in_git);
    if (ig)
        ignore_set_unref(ig);
    close(dirfd);
}

static void process_batch(struct worker *w, struct work_item *item) {
    struct traverse_ctx *tc = w->tc;
    const struct options *opt = tc->opt;
    int dirfd = mt_open_path_retry(AT_FDCWD, item->fs_dir,
                                   O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    for (size_t i = 0; i < item->nfiles; i++) {
        if (stop_requested() ||
            atomic_load_explicit(&tc->stop, memory_order_relaxed))
            break;
        struct file_ref *fr = &item->files[i];
        if (fr->off > item->names_len ||
            (size_t)fr->len >= item->names_len - fr->off)
            continue;
        const char *name = item->names + fr->off;
        size_t dlen = build_join(&w->dispbuf, &w->dispcap, item->disp_dir,
                                 item->disp_len, name, fr->len);
        if (opt->sort_mode != MT_SORT_NONE) {
            size_t fslen = strlen(item->fs_dir);
            build_join(&w->fsbuf, &w->fscap, item->fs_dir, fslen, name,
                       fr->len);
            collect_add(tc, w->fsbuf, w->dispbuf, dlen, false);
            continue;
        }
        if (!opt->files_mode &&
            pre_applies(opt, name, fr->len, w->dispbuf, dlen)) {
            size_t fslen = strlen(item->fs_dir);
            build_join(&w->fsbuf, &w->fscap, item->fs_dir, fslen, name,
                       fr->len);
            if (search_preprocessed(w->sw, w->fsbuf, w->dispbuf, dlen,
                                    false) < 0)
                atomic_store_explicit(&tc->had_error, true,
                                      memory_order_relaxed);
            continue;
        }
        if (opt->files_mode) {
            search_output_file_path(w->sw, w->dispbuf, dlen);
            continue;
        }
        int rc;
        if (dirfd >= 0) {
            rc = search_file_at(w->sw, dirfd, name, w->dispbuf, dlen, false);
        } else {
            size_t fslen = strlen(item->fs_dir);
            build_join(&w->fsbuf, &w->fscap, item->fs_dir, fslen, name,
                       fr->len);
            rc = search_file_at(w->sw, -1, w->fsbuf, w->dispbuf, dlen, false);
        }
        if (rc < 0)
            atomic_store_explicit(&tc->had_error, true, memory_order_relaxed);
    }
    if (dirfd >= 0)
        close(dirfd);
}

static void process_single(struct worker *w, struct work_item *item) {
    struct traverse_ctx *tc = w->tc;
    const struct options *opt = tc->opt;
    if (opt->sort_mode != MT_SORT_NONE) {
        collect_add(tc, item->fs_dir, item->disp_dir, item->disp_len, true);
        return;
    }
    if (opt->files_mode) {
        search_output_file_path(w->sw, item->disp_dir, item->disp_len);
        return;
    }
    if (pre_applies(opt, item->disp_dir, item->disp_len, item->disp_dir,
                    item->disp_len)) {
        int prc = search_preprocessed(w->sw, item->fs_dir, item->disp_dir,
                                      item->disp_len, true);
        if (prc < 0)
            atomic_store_explicit(&tc->had_error, true, memory_order_relaxed);
        return;
    }
    int rc = search_file_at(w->sw, -1, item->fs_dir, item->disp_dir,
                            item->disp_len, true);
    if (rc < 0)
        atomic_store_explicit(&tc->had_error, true, memory_order_relaxed);
}

static void process_stdin(struct worker *w, struct work_item *item) {
    (void)item;
    struct traverse_ctx *tc = w->tc;
    if (tc->opt->files_mode)
        return;
    search_stdin(w->sw);
}

static void worker_loop(struct traverse_ctx *tc, int idx) {
    struct worker *w = &tc->workers[idx];
    for (;;) {
        struct work_item *it = q_pop(tc);
        if (!it)
            break;
        if (stop_requested() ||
            atomic_load_explicit(&tc->stop, memory_order_relaxed)) {
            destroy_item(it);
            search_worker_flush(w->sw);
            q_done(tc);
            continue;
        }
        w->stats.work_items++;
        switch (it->kind) {
        case WORK_DIR:
            process_dir(w, it);
            break;
        case WORK_FILES:
            process_batch(w, it);
            break;
        case WORK_SINGLE:
            process_single(w, it);
            break;
        case WORK_STDIN:
            process_stdin(w, it);
            break;
        }
        destroy_item(it);
        q_done(tc);
    }
    search_worker_flush(w->sw);
    builder_reset(&w->bb);
}

static void *worker_thread(void *arg) {
    struct thread_arg *ta = arg;
    worker_loop(ta->tc, ta->idx);
    return NULL;
}

static void signal_handler(int signo) {
    atomic_store_explicit(&mtgrep_signal_number, signo, memory_order_relaxed);
    atomic_store_explicit(&mtgrep_signal_stop, true, memory_order_relaxed);
}

#ifdef _WIN32
static BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    (void)ctrl_type;
    signal_handler(SIGINT);
    return TRUE;
}
#endif

static char *trim_trailing_slashes(const char *p) {
    size_t n = strlen(p);
    while (n > 1 && (p[n - 1] == '/' || p[n - 1] == '\\'))
        n--;
    return xstrndup(p, n);
}

static struct work_item *make_dir_item(struct traverse_ctx *tc,
                                       const char *root, const char *display,
                                       int root_idx, const struct stat *st,
                                       bool implicit) {
    const struct options *opt = tc->opt;
    char *abs = lexical_abs(root);
    bool in_git = false;
    struct ignore_set *ign = NULL;
    if (tc->igcfg.enabled)
        ign = ignore_set_prepare_root(abs, &tc->igcfg, &in_git);
    struct work_item *it = xcalloc(1, sizeof(*it));
    it->kind = WORK_DIR;
    it->fs_dir = abs;
    it->disp_dir = xstrdup(display);
    it->disp_len = strlen(display);
    it->rel_dir = xstrdup("");
    it->depth = 0;
    it->root_idx = root_idx;
    it->in_git = in_git;
    it->is_root = true;
    it->root_dev = (uint64_t)st->st_dev;
    it->root_dev_set = true;
    it->ign = ign;
    if (opt->follow)
        it->chain = id_node_new(NULL, (uint64_t)st->st_dev,
                                (uint64_t)st->st_ino);
    (void)implicit;
    return it;
}

static bool validate_types(const struct options *opt) {
    for (size_t i = 0; i < opt->type_includes.n; i++) {
        const char *name = opt->type_includes.v[i];
        if (!type_find(&opt->types, name)) {
            fprintf(stderr, "mtgrep: unrecognized file type: %s\n", name);
            return false;
        }
    }
    for (size_t i = 0; i < opt->type_excludes.n; i++) {
        const char *name = opt->type_excludes.v[i];
        if (!type_find(&opt->types, name)) {
            fprintf(stderr, "mtgrep: unrecognized file type: %s\n", name);
            return false;
        }
    }
    return true;
}

static struct traverse_ctx *g_sort_tc;

static int sort_compare(const void *pa, const void *pb) {
    const struct collected_file *a = pa;
    const struct collected_file *b = pb;
    const struct options *opt = g_sort_tc->opt;
    int cmp = 0;
    if (opt->sort_mode == MT_SORT_PATH) {
        cmp = strcmp(a->disp_path, b->disp_path);
    } else {
        struct stat sa, sb;
        bool oka = mt_stat_path(a->fs_path, &sa) == 0;
        bool okb = mt_stat_path(b->fs_path, &sb) == 0;
        int64_t ta = 0, tb = 0;
        if (oka && okb) {
            mt_timespec xa = sa.st_mtim, xb = sb.st_mtim;
            if (opt->sort_mode == MT_SORT_ACCESSED) {
                xa = sa.st_atim;
                xb = sb.st_atim;
            } else if (opt->sort_mode == MT_SORT_CREATED) {
                xa = sa.st_ctim;
                xb = sb.st_ctim;
            }
            if (xa.tv_sec != xb.tv_sec)
                ta = (int64_t)xa.tv_sec - (int64_t)xb.tv_sec;
            else
                ta = (int64_t)xa.tv_nsec - (int64_t)xb.tv_nsec;
            tb = 0;
            (void)tb;
            if (ta < 0)
                cmp = -1;
            else if (ta > 0)
                cmp = 1;
        }
        if (cmp == 0)
            cmp = strcmp(a->disp_path, b->disp_path);
    }
    if (opt->sort_reverse && cmp != 0)
        cmp = -cmp;
    return cmp;
}

static void apply_sorted_search(struct traverse_ctx *tc) {
    const struct options *opt = tc->opt;
    if (opt->sort_mode == MT_SORT_NONE || tc->ncollected == 0)
        return;
    g_sort_tc = tc;
    qsort(tc->collected, tc->ncollected, sizeof(*tc->collected),
          sort_compare);
    struct worker *w = &tc->workers[0];
    for (size_t i = 0; i < tc->ncollected; i++) {
        if (stop_requested() ||
            atomic_load_explicit(&tc->stop, memory_order_relaxed))
            break;
        struct collected_file *cf = &tc->collected[i];
        if (opt->files_mode) {
            search_output_file_path(w->sw, cf->disp_path, cf->disp_len);
        } else if (pre_applies(opt, cf->disp_path, cf->disp_len, cf->disp_path,
                               cf->disp_len)) {
            search_preprocessed(w->sw, cf->fs_path, cf->disp_path,
                                cf->disp_len, cf->is_root);
        } else {
            int rc = search_file_at(w->sw, -1, cf->fs_path, cf->disp_path,
                                    cf->disp_len, cf->is_root);
            if (rc < 0 && cf->is_root)
                atomic_store_explicit(&tc->had_error, true,
                                      memory_order_relaxed);
        }
    }
    search_worker_flush(w->sw);
}

static void print_stats(struct traverse_ctx *tc, uint64_t totals[6]) {
    const char *env = getenv("MTGREP_STATS");
    if (!env || strcmp(env, "1") != 0)
        return;
    fprintf(stderr,
            "mtgrep stats: threads=%d dirs_scanned=%llu files_opened=%llu "
            "bytes_read=%llu lines_scanned=%llu lines_matched=%llu simd=%s\n",
            tc->nthreads, (unsigned long long)totals[0],
            (unsigned long long)totals[1], (unsigned long long)totals[2],
            (unsigned long long)totals[3], (unsigned long long)totals[4],
            simd_simd_name());
}

int traverse_run(struct options *opt) {
    uint64_t total_start_ns = now_monotonic_ns();
    uint64_t work_start_ns = 0;
    uint64_t work_end_ns = 0;
    struct traverse_ctx tc;
    memset(&tc, 0, sizeof(tc));
    tc.opt = opt;
    tc.opt_mut = opt;
    atomic_init(&mtgrep_signal_stop, false);
    atomic_init(&mtgrep_signal_number, 0);
    atomic_init(&tc.stop, false);
    atomic_init(&tc.found, false);
    atomic_init(&tc.had_error, false);
    atomic_init(&tc.ctx_groups, 0);
    atomic_init(&tc.heading_groups, 0);
    atomic_init(&tc.helpers_started, false);

    if (!validate_types(opt)) {
        return 2;
    }
    if (opt->encoding && !search_validate_encoding(opt->encoding)) {
        fprintf(stderr, "mtgrep: error parsing flag --encoding: unknown encoding: %s\n",
                opt->encoding);
        return 2;
    }

    char *errmsg = NULL;
    if (!opt->files_mode) {
        if (pattern_set_compile(&tc.ps, opt, &errmsg) != 0) {
            if (errmsg) {
                fprintf(stderr, "mtgrep: %s\n", errmsg);
                free(errmsg);
            }
            return 2;
        }
    } else {
        memset(&tc.ps, 0, sizeof(tc.ps));
    }

    tc.igcfg.enabled = (opt->mode == MT_MODE_RIPGREP && !opt->no_ignore);
    tc.igcfg.require_git = opt->require_git;
    tc.igcfg.ignore_parent = opt->ignore_parent;
    tc.igcfg.ignore_global = opt->ignore_global;
    tc.igcfg.case_insensitive = opt->ignore_file_case_insensitive;
    tc.igcfg.ignore_vcs = opt->ignore_vcs;
    tc.igcfg.ignore_dot = opt->ignore_dot;
    tc.igcfg.ignore_exclude = opt->ignore_exclude;
    tc.igcfg.ignore_files = opt->ignore_files.v;
    tc.igcfg.n_ignore_files = opt->ignore_files_enabled
                                  ? opt->ignore_files.n
                                  : 0;
    if (opt->stop_on_nonmatch)
        opt->multiline = false;
    if (opt->hostname_bin && *opt->hostname_bin)
        search_set_hostname_command(opt->hostname_bin);

    mt_mutex_init(&tc.qlock);
    mt_cond_init(&tc.qcond);
    output_init(&tc.out, opt, &tc.stop);

    size_t root_count = 0;
    bool has_dir_root = false;
    size_t nroots = opt->paths.n;
    if (nroots == 0) {
        nroots = 1;
    }
    for (size_t r = 0; r < nroots; r++) {
        const char *root = opt->paths.n ? opt->paths.v[r] : NULL;
        bool is_implicit = opt->paths.n == 0;
        if (is_implicit) {
            bool use_stdin = false;
            if (opt->mode == MT_MODE_GREP && !opt->recursive) {
                use_stdin = true;
            } else if (opt->mode == MT_MODE_RIPGREP && !opt->files_mode) {
                struct stat sin;
                if (fstat(STDIN_FILENO, &sin) == 0 &&
                    (S_ISFIFO(sin.st_mode) || S_ISREG(sin.st_mode))) {
                    use_stdin = true;
                }
#ifdef _WIN32
                if (!use_stdin) {
                    DWORD ft = GetFileType(GetStdHandle(STD_INPUT_HANDLE));
                    if (ft == FILE_TYPE_PIPE || ft == FILE_TYPE_DISK)
                        use_stdin = true;
                }
#endif
            }
            if (use_stdin) {
                root_count++;
                struct work_item *it = xcalloc(1, sizeof(*it));
                it->kind = WORK_STDIN;
                it->root_idx = (int)r;
                it->is_root = true;
                q_push(&tc, it);
                continue;
            }
            root = ".";
        }
        if (strcmp(root, "-") == 0) {
            root_count++;
            struct work_item *it = xcalloc(1, sizeof(*it));
            it->kind = WORK_STDIN;
            it->root_idx = (int)r;
            it->is_root = true;
            q_push(&tc, it);
            continue;
        }
        struct stat st;
        if (mt_stat_path(root, &st) != 0) {
            if (!opt->no_messages)
                fprintf(stderr, "mtgrep: %s: %s\n", root, strerror(errno));
            atomic_store_explicit(&tc.had_error, true, memory_order_relaxed);
            root_count++;
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            root_count++;
            has_dir_root = true;
            if (opt->mode == MT_MODE_GREP && !opt->recursive) {
                if (!opt->grep_dirs_skip && !opt->no_messages)
                    fprintf(stderr, "mtgrep: %s: Is a directory\n", root);
                if (!opt->grep_dirs_skip)
                    atomic_store_explicit(&tc.had_error, true,
                                          memory_order_relaxed);
                continue;
            }
            char *display;
            if (is_implicit) {
                if (opt->mode == MT_MODE_RIPGREP)
                    display = xstrdup("");
                else
                    display = xstrdup(".");
            } else {
                display = trim_trailing_slashes(root);
            }
            struct work_item *it =
                make_dir_item(&tc, root, display, (int)r, &st, is_implicit);
            free(display);
            q_push(&tc, it);
        } else if (S_ISREG(st.st_mode)) {
            root_count++;
            char *display = trim_trailing_slashes(root);
            struct work_item *it = xcalloc(1, sizeof(*it));
            it->kind = WORK_SINGLE;
            it->fs_dir = xstrdup(root);
            it->disp_dir = display;
            it->disp_len = strlen(display);
            it->root_idx = (int)r;
            it->is_root = true;
            it->root_dev = (uint64_t)st.st_dev;
            it->root_dev_set = true;
            q_push(&tc, it);
        } else if (opt->mode == MT_MODE_GREP &&
                   opt->devices_action != 1) {
            root_count++;
            char *display = trim_trailing_slashes(root);
            struct work_item *it = xcalloc(1, sizeof(*it));
            it->kind = WORK_SINGLE;
            it->fs_dir = xstrdup(root);
            it->disp_dir = display;
            it->disp_len = strlen(display);
            it->root_idx = (int)r;
            it->is_root = true;
            it->root_dev = (uint64_t)st.st_dev;
            it->root_dev_set = true;
            q_push(&tc, it);
        } else {
            root_count++;
            if (opt->mode != MT_MODE_GREP && !opt->no_messages)
                fprintf(stderr, "mtgrep: %s: not a regular file\n", root);
        }
    }

    /* Resolve output field defaults based on inputs and mode. */
    if (opt->no_filename)
        opt->print_filename = false;
    else if (opt->with_filename)
        opt->print_filename = true;
    else if (opt->mode == MT_MODE_GREP)
        opt->print_filename =
            root_count > 1 || (opt->recursive && has_dir_root);
    else
        opt->print_filename = root_count > 1 || has_dir_root;

    if (opt->vimgrep) {
        opt->print_filename = true;
        opt->print_line_number = true;
    } else if (opt->line_number_set)
        opt->print_line_number = opt->line_number;
    else if (opt->mode == MT_MODE_RIPGREP)
        opt->print_line_number =
            opt->column || (isatty(STDOUT_FILENO) && !opt->null_sep);
    else
        opt->print_line_number = false;

    if (opt->heading_set)
        opt->display_heading = opt->heading;
    else
        opt->display_heading =
            opt->mode == MT_MODE_RIPGREP && isatty(STDOUT_FILENO) &&
            !opt->null_sep && !opt->files_mode && !opt->count_only &&
            !opt->count_matches && !opt->files_with_matches &&
            !opt->files_without_match;

    if (opt->json_output &&
        (opt->count_only || opt->count_matches || opt->files_with_matches ||
         opt->files_without_match || opt->files_mode))
        opt->json_output = false;
    int nthreads = opt->threads > 0 ? opt->threads : available_cpus();
    if (nthreads < 1)
        nthreads = 1;
    if (nthreads > MAX_THREADS)
        nthreads = MAX_THREADS;
    if (!has_dir_root && root_count <= 1)
        nthreads = 1;
    if (opt->sort_mode != MT_SORT_NONE)
        nthreads = 1;
    int fd_thread_cap = fd_limited_threads();
    if (nthreads > fd_thread_cap)
        nthreads = fd_thread_cap;
    tc.nthreads = nthreads;

#ifdef _WIN32
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
#else
    struct sigaction sa, old_int, old_term;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, &old_int);
    sigaction(SIGTERM, &sa, &old_term);
    signal(SIGPIPE, SIG_IGN);
#endif

    tc.workers = xcalloc((size_t)nthreads, sizeof(*tc.workers));
    for (int i = 0; i < nthreads; i++) {
        struct worker *w = &tc.workers[i];
        w->tc = &tc;
        w->sctx.opt = opt;
        w->sctx.ps = &tc.ps;
        w->sctx.out = &tc.out;
        w->sctx.stop = &tc.stop;
        w->sctx.found = &tc.found;
        w->sctx.had_error = &tc.had_error;
        w->sctx.stats = &w->stats;
        w->sctx.ctx_groups = &tc.ctx_groups;
        w->sctx.heading_groups = &tc.heading_groups;
        w->sw = search_worker_new(&w->sctx);
    }

    if (nthreads > 1) {
        tc.helper_threads = xcalloc((size_t)(nthreads - 1),
                                    sizeof(*tc.helper_threads));
        tc.helper_args = xcalloc((size_t)(nthreads - 1),
                                 sizeof(*tc.helper_args));
    }
    tc.ready_for_threads = true;
    if (opt->debug || opt->trace)
        fprintf(stderr,
                "mtgrep: DEBUG|mode=%s threads=%d mmap=%d hybrid=%d files=%zu\n",
                opt->mode == MT_MODE_RIPGREP ? "ripgrep" : "grep", nthreads,
                opt->mmap_force ? 1 : 0, opt->auto_hybrid_regex ? 1 : 0,
                tc.ncollected);
    work_start_ns = now_monotonic_ns();
    maybe_spawn_helpers(&tc);
    /* If helper creation failed, the current thread still executes the work. */
    worker_loop(&tc, 0);
    for (int i = 0; i < tc.helpers_created; i++)
        mt_thread_join(&tc.helper_threads[i]);
    free(tc.helper_threads);
    free(tc.helper_args);

#ifdef _WIN32
    SetConsoleCtrlHandler(console_ctrl_handler, FALSE);
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
#else
    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGTERM, &old_term, NULL);
    signal(SIGPIPE, SIG_DFL);
#endif

    apply_sorted_search(&tc);
    work_end_ns = now_monotonic_ns();

    uint64_t totals[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0};
    for (int i = 0; i < nthreads; i++) {
        totals[0] += tc.workers[i].stats.dirs_scanned;
        totals[1] += tc.workers[i].stats.files_opened;
        totals[2] += tc.workers[i].stats.bytes_read;
        totals[3] += tc.workers[i].stats.lines_scanned;
        totals[4] += tc.workers[i].stats.lines_matched;
        totals[5] += tc.workers[i].stats.files_searched;
        totals[6] += tc.workers[i].stats.files_matched;
        totals[7] += tc.workers[i].stats.matches;
        totals[8] += tc.workers[i].stats.json_bytes;
        free(tc.workers[i].dentbuf);
        free(tc.workers[i].fsbuf);
        free(tc.workers[i].dispbuf);
        free(tc.workers[i].relbuf);
        builder_reset(&tc.workers[i].bb);
        search_worker_free(tc.workers[i].sw);
    }
    for (size_t i = 0; i < tc.ncollected; i++) {
        free(tc.collected[i].fs_path);
        free(tc.collected[i].disp_path);
    }
    free(tc.collected);
    free(tc.workers);
    if (opt->stats_requested && !opt->json_output) {
        uint64_t bytes_printed = atomic_load_explicit(
            &tc.out.bytes_printed, memory_order_relaxed);
        double search_s = (double)(work_end_ns - work_start_ns) / 1e9;
        double total_s = (double)(now_monotonic_ns() - total_start_ns) / 1e9;
        char sbuf[512];
        int sn = snprintf(sbuf, sizeof(sbuf),
                          "\n%llu matches\n%llu matched lines\n"
                          "%llu files contained matches\n%llu files searched\n"
                          "%llu bytes printed\n%llu bytes searched\n"
                          "%.6f seconds spent searching\n%.6f seconds total\n",
                          (unsigned long long)totals[7],
                          (unsigned long long)totals[4],
                          (unsigned long long)totals[6],
                          (unsigned long long)totals[5],
                          (unsigned long long)bytes_printed,
                          (unsigned long long)totals[2],
                          search_s, total_s);
        if (sn > 0) {
            size_t wn = (size_t)sn < sizeof(sbuf) ? (size_t)sn
                                                  : sizeof(sbuf) - 1;
            (void)!write(STDOUT_FILENO, sbuf, wn);
        }
    }
    if (opt->json_output) {
        uint64_t bytes_printed = totals[8];
        uint64_t total_ns = now_monotonic_ns() - total_start_ns;
        uint64_t search_ns = work_end_ns > work_start_ns
                                 ? work_end_ns - work_start_ns
                                 : 0;
        char sbuf[1024];
        char h_total[64], h_search[64];
        snprintf(h_total, sizeof(h_total), "%.6fs",
                 (double)total_ns / 1e9);
        snprintf(h_search, sizeof(h_search), "%.6fs",
                 (double)search_ns / 1e9);
        int sn = snprintf(
            sbuf, sizeof(sbuf),
            "{\"data\":{\"elapsed_total\":{\"human\":\"%s\",\"nanos\":%llu,\"secs\":%llu},\"stats\":{\"bytes_printed\":%llu,\"bytes_searched\":%llu,\"elapsed\":{\"human\":\"%s\",\"nanos\":%llu,\"secs\":%llu},\"matched_lines\":%llu,\"matches\":%llu,\"searches\":%llu,\"searches_with_match\":%llu}},\"type\":\"summary\"}\n",
            h_total, (unsigned long long)(total_ns % 1000000000ull),
            (unsigned long long)(total_ns / 1000000000ull),
            (unsigned long long)bytes_printed,
            (unsigned long long)totals[2], h_search,
            (unsigned long long)(search_ns % 1000000000ull),
            (unsigned long long)(search_ns / 1000000000ull),
            (unsigned long long)totals[4],
            (unsigned long long)totals[7],
            (unsigned long long)totals[5],
            (unsigned long long)totals[6]);
        if (sn > 0) {
            size_t wn = (size_t)sn < sizeof(sbuf) ? (size_t)sn
                                                  : sizeof(sbuf) - 1;
            (void)!write(STDOUT_FILENO, sbuf, wn);
        }
    }
    print_stats(&tc, totals);

    /* Drain any items left if threads exited before queue empty. */
    mt_mutex_lock(&tc.qlock);
    for (;;) {
        struct work_item *it = NULL;
        if (tc.hqcount > 0) {
            it = tc.hq[tc.hqhead];
            tc.hqhead = (tc.hqhead + 1) % tc.hqcap;
            tc.hqcount--;
        } else if (tc.qcount > 0) {
            it = tc.q[tc.qhead];
            tc.qhead = (tc.qhead + 1) % tc.qcap;
            tc.qcount--;
        } else {
            break;
        }
        mt_mutex_unlock(&tc.qlock);
        destroy_item(it);
        mt_mutex_lock(&tc.qlock);
    }
    mt_mutex_unlock(&tc.qlock);
    free(tc.q);
    free(tc.hq);
    mt_cond_destroy(&tc.qcond);
    mt_mutex_destroy(&tc.qlock);
    uint64_t files_bytes_printed =
        atomic_load_explicit(&tc.out.bytes_printed, memory_order_relaxed);
    output_destroy(&tc.out);
    if (!opt->files_mode)
        pattern_set_free(&tc.ps);

    int sig = (int)atomic_load_explicit(&mtgrep_signal_number,
                                            memory_order_relaxed);
    if (sig != 0)
        return 128 + sig;
    if (atomic_load_explicit(&tc.had_error, memory_order_relaxed))
        return 2;
    if (opt->files_mode)
        return files_bytes_printed > 0 ? 0 : 1;
    if (atomic_load_explicit(&tc.found, memory_order_relaxed))
        return 0;
    return 1;
}
