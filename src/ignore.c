#include "ignore.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <strings.h>
#include <limits.h>

/* Adapted from fnd src/ignore.c (AGPL-3.0), extended with .rgignore and
   mtgrep lexical path conventions. */

struct rule_vec {
    struct ignore_rule *rules;
    size_t n;
    size_t cap;
};

static void rule_vec_push(struct rule_vec *v, struct ignore_rule r) {
    if (v->n == v->cap) {
        size_t nc = v->cap ? v->cap * 2 : 8;
        if (nc < v->cap)
            abort();
        v->rules = xreallocarray(v->rules, nc, sizeof(*v->rules));
        v->cap = nc;
    }
    v->rules[v->n++] = r;
}

static void rule_vec_free(struct rule_vec *v) {
    for (size_t i = 0; i < v->n; i++)
        glob_free(&v->rules[i].glob);
    free(v->rules);
    memset(v, 0, sizeof(*v));
}

static char *read_all_fd(int fd, size_t *out_len) {
    size_t cap = 4096;
    size_t len = 0;
    char *buf = xmalloc(cap + 1);
    for (;;) {
        if (cap - len < 4096) {
            if (cap > SIZE_MAX / 2) {
                free(buf);
                return NULL;
            }
            cap *= 2;
            buf = xrealloc(buf, cap + 1);
        }
        ssize_t n = read(fd, buf + len, cap - len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            free(buf);
            return NULL;
        }
        if (n == 0)
            break;
        len += (size_t)n;
    }
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

static void add_pattern(struct rule_vec *v, const char *raw, size_t rawlen,
                        bool is_git, bool ci, bool is_global) {
    char *line = xstrndup(raw, rawlen);
    size_t len = strlen(line);
    if (len > 0 && line[len - 1] == '\r')
        line[--len] = '\0';
    while (len > 0 && line[len - 1] == ' ') {
        size_t bs = 0;
        size_t j = len - 1;
        while (j > 0 && line[j - 1] == '\\') {
            bs++;
            j--;
        }
        if (bs % 2 == 1)
            break;
        line[--len] = '\0';
    }
    if (len == 0 || line[0] == '#') {
        free(line);
        return;
    }
    bool negated = false;
    char *p = line;
    if (*p == '!') {
        negated = true;
        p++;
    } else if (*p == '\\' && (p[1] == '#' || p[1] == '!')) {
        p++;
    }
    if (!*p) {
        free(line);
        return;
    }
    bool dir_only = false;
    size_t plen = strlen(p);
    if (plen > 0 && p[plen - 1] == '/') {
        dir_only = true;
        p[--plen] = '\0';
    }
    if (plen == 0) {
        free(line);
        return;
    }
    bool anchored = false;
    if (*p == '/') {
        anchored = true;
        p++;
        plen--;
    }
    if (plen == 0) {
        free(line);
        return;
    }
    bool has_slash = strchr(p, '/') != NULL;
    bool match_path = anchored || has_slash;
    struct ignore_rule r;
    memset(&r, 0, sizeof(r));
    r.negated = negated;
    r.dir_only = dir_only;
    r.match_path = match_path;
    r.is_git = is_git;
    r.is_global = is_global;
    glob_init(&r.glob, p, ci, match_path);
    rule_vec_push(v, r);
    free(line);
}

static void parse_ignore_buffer(struct rule_vec *v, const char *buf, size_t len,
                                bool is_git, bool ci, bool is_global) {
    size_t pos = 0;
    while (pos < len) {
        size_t start = pos;
        while (pos < len && buf[pos] != '\n')
            pos++;
        add_pattern(v, buf + start, pos - start, is_git, ci, is_global);
        if (pos < len && buf[pos] == '\n')
            pos++;
    }
}

static void load_file_path(struct rule_vec *v, const char *path, bool is_git,
                           bool ci, bool is_global) {
    if (!path || !*path)
        return;
    int fd = mt_open_path_retry(AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    size_t len = 0;
    char *buf = read_all_fd(fd, &len);
    close(fd);
    if (!buf)
        return;
    parse_ignore_buffer(v, buf, len, is_git, ci, is_global);
    free(buf);
}

static void load_file_at(struct rule_vec *v, int dirfd, const char *name,
                         bool is_git, bool ci, bool is_global) {
    int fd = mt_openat_retry(dirfd, name, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    size_t len = 0;
    char *buf = read_all_fd(fd, &len);
    close(fd);
    if (!buf)
        return;
    parse_ignore_buffer(v, buf, len, is_git, ci, is_global);
    free(buf);
}

static char *load_file_abs_path(const char *base, const char *name) {
    char *p = path_join(base, name);
    struct stat st;
    if (mt_stat_path(p, &st) != 0 || !S_ISREG(st.st_mode)) {
        free(p);
        return NULL;
    }
    return p;
}

static struct ignore_set *set_new(struct ignore_set *parent, const char *base,
                                  struct rule_vec *v) {
    struct ignore_set *s = xcalloc(1, sizeof(*s));
    s->parent = parent;
    atomic_init(&s->refcount, 1);
    s->base = xstrdup(base);
    s->rules = v->rules;
    s->nrules = v->n;
    v->rules = NULL;
    v->n = v->cap = 0;
    return s;
}

struct ignore_set *ignore_set_ref(struct ignore_set *s) {
    if (s)
        atomic_fetch_add_explicit(&s->refcount, 1, memory_order_relaxed);
    return s;
}

void ignore_set_unref(struct ignore_set *s) {
    while (s) {
        int old = atomic_fetch_sub_explicit(&s->refcount, 1,
                                            memory_order_acq_rel);
        if (old > 1)
            break;
        struct ignore_set *parent = s->parent;
        for (size_t i = 0; i < s->nrules; i++)
            glob_free(&s->rules[i].glob);
        free(s->rules);
        free(s->base);
        free(s);
        s = parent;
    }
}

static bool path_has_dotgit(const char *base) {
    char *p = path_join(base, ".git");
    struct stat st;
    bool ok = lstat(p, &st) == 0;
    free(p);
    return ok;
}

static char *expand_tilde(const char *p) {
    if (!p || p[0] != '~')
        return p ? xstrdup(p) : NULL;
    const char *home = getenv("HOME");
    if (!home)
        return xstrdup(p);
    if (p[1] == '\0')
        return xstrdup(home);
    if (p[1] == '/') {
        char *rest = xstrdup(p + 1);
        char *out = path_join(home, rest + 1);
        free(rest);
        return out;
    }
    return xstrdup(p);
}

static char *trim_inplace(char *s) {
    while (*s == ' ' || *s == '\t')
        s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
                     s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
    return s;
}

static void parse_git_config_file(const char *path, char **out_path) {
    int fd = mt_open_path_retry(AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    size_t len = 0;
    char *buf = read_all_fd(fd, &len);
    close(fd);
    if (!buf)
        return;
    bool in_core = false;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char *t = trim_inplace(line);
        if (!*t || *t == '#' || *t == ';')
            continue;
        if (*t == '[') {
            char *end = strchr(t, ']');
            if (end)
                *end = '\0';
            char *sec = trim_inplace(t + 1);
            in_core = (strcasecmp(sec, "core") == 0);
            continue;
        }
        if (!in_core)
            continue;
        char *eq = strchr(t, '=');
        if (!eq)
            continue;
        *eq = '\0';
        char *key = trim_inplace(t);
        char *val = trim_inplace(eq + 1);
        if (strcasecmp(key, "excludesFile") != 0)
            continue;
        size_t vl = strlen(val);
        if (vl >= 2 && ((val[0] == '"' && val[vl - 1] == '"') ||
                        (val[0] == '\'' && val[vl - 1] == '\''))) {
            val[vl - 1] = '\0';
            val++;
        }
        free(*out_path);
        *out_path = expand_tilde(val);
    }
    free(buf);
}

static char *find_global_git_ignore(void) {
    char *configured = NULL;
    const char *gitcfg = getenv("GIT_CONFIG_GLOBAL");
    if (gitcfg && *gitcfg) {
        parse_git_config_file(gitcfg, &configured);
    } else {
        const char *home = getenv("HOME");
        const char *xdg = getenv("XDG_CONFIG_HOME");
        if (xdg && *xdg) {
            char *p = path_join(xdg, "git/config");
            parse_git_config_file(p, &configured);
            free(p);
        }
        if (home && *home) {
            char *p = path_join(home, ".gitconfig");
            parse_git_config_file(p, &configured);
            free(p);
        }
    }
    if (configured)
        return configured;
    const char *home = getenv("HOME");
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg)
        return path_join(xdg, "git/ignore");
    if (home && *home)
        return path_join(home, ".config/git/ignore");
    return NULL;
}

struct ignore_set *ignore_set_prepare_root(const char *root_abs,
                                           const struct ignore_config *cfg,
                                           bool *in_git_repo) {
    bool in_git = path_has_dotgit(root_abs);
    bool any_anc = false;
    size_t cap = 16, n = 0;
    char **anc = xmalloc(cap * sizeof(char *));
    char *cur = xstrdup(root_abs);
    for (;;) {
        size_t l = strlen(cur);
        if (l <= 1)
            break;
        char *slash = strrchr(cur, '/');
        if (!slash)
            break;
        if (slash == cur)
            cur[1] = '\0';
        else
            *slash = '\0';
        if (strcmp(cur, "/") == 0) {
            /* include root "/" only once */
        }
        if (n == cap) {
            cap *= 2;
            anc = xreallocarray(anc, cap, sizeof(char *));
        }
        anc[n++] = xstrdup(cur);
        if (path_has_dotgit(cur))
            in_git = true;
        any_anc = true;
        if (strcmp(cur, "/") == 0)
            break;
    }
    free(cur);
    (void)any_anc;
    *in_git_repo = in_git;
    if (!cfg->enabled) {
        for (size_t i = 0; i < n; i++)
            free(anc[i]);
        free(anc);
        return NULL;
    }

    struct ignore_set *chain = NULL;
    struct rule_vec low = {0};
    if (cfg->ignore_global && cfg->ignore_vcs &&
        (!cfg->require_git || in_git)) {
        char *global = find_global_git_ignore();
        if (global) {
            size_t before = low.n;
            load_file_path(&low, global, true, cfg->case_insensitive, true);
            for (size_t i = before; i < low.n; i++)
                low.rules[i].is_global = true;
            free(global);
        }
    }
    for (size_t i = 0; i < cfg->n_ignore_files; i++) {
        char *p = expand_tilde(cfg->ignore_files[i]);
        if (p) {
            struct stat st;
            if (mt_stat_path(p, &st) == 0 && S_ISREG(st.st_mode))
                load_file_path(&low, p, false, cfg->case_insensitive, false);
            free(p);
        }
    }
    if (low.n > 0) {
        /* Explicit --ignore-file/global rules use the process CWD as their
           base, matching ripgrep's gitignore-relative semantics. */
        char cwd[PATH_MAX];
        const char *base = root_abs;
        if (getcwd(cwd, sizeof(cwd)) != NULL)
            base = cwd;
        chain = set_new(NULL, base, &low);
        chain->custom_base = true;
    } else {
        rule_vec_free(&low);
    }

    if (cfg->ignore_parent) {
        bool repo_found = false;
        for (size_t idx = n; idx > 0; idx--) {
            const char *base = anc[idx - 1];
            bool has_dotgit = path_has_dotgit(base);
            if (has_dotgit)
                repo_found = true;
            bool allow_git = !cfg->require_git || repo_found;
            struct rule_vec v = {0};
            if (allow_git && cfg->ignore_vcs) {
                char *gi = load_file_abs_path(base, ".gitignore");
                if (gi) {
                    load_file_path(&v, gi, true, cfg->case_insensitive, false);
                    free(gi);
                }
            }
            if (allow_git && cfg->ignore_vcs && cfg->ignore_exclude) {
                char *excl = load_file_abs_path(base, ".git/info/exclude");
                if (excl) {
                    load_file_path(&v, excl, true, cfg->case_insensitive, false);
                    free(excl);
                }
            }
            if (cfg->ignore_dot) {
                char *ig = load_file_abs_path(base, ".ignore");
                if (ig) {
                    load_file_path(&v, ig, false, cfg->case_insensitive, false);
                    free(ig);
                }
                char *rgig = load_file_abs_path(base, ".rgignore");
                if (rgig) {
                    load_file_path(&v, rgig, false, cfg->case_insensitive, false);
                    free(rgig);
                }
            }
            bool boundary = cfg->require_git && has_dotgit;
            if (v.n > 0 || boundary) {
                struct ignore_set *s = set_new(chain, base, &v);
                s->repo_boundary = boundary;
                chain = s;
            } else {
                rule_vec_free(&v);
            }
        }
    }
    for (size_t i = 0; i < n; i++)
        free(anc[i]);
    free(anc);
    return chain;
}

struct ignore_set *ignore_set_enter(struct ignore_set *parent,
                                    const char *dir_abs, int dirfd,
                                    bool *in_git_repo,
                                    const struct ignore_config *cfg) {
    if (!cfg->enabled)
        return NULL;
    if (dirfd < 0)
        return ignore_set_ref(parent);
    bool has_git = false;
    struct stat st;
    if (fstatat(dirfd, ".git", &st, AT_SYMLINK_NOFOLLOW) == 0)
        has_git = true;
    if (has_git)
        *in_git_repo = true;
    bool allow_git = !cfg->require_git || *in_git_repo;
    struct rule_vec v = {0};
    if (has_git && cfg->ignore_vcs && cfg->ignore_exclude)
        load_file_at(&v, dirfd, ".git/info/exclude", true,
                     cfg->case_insensitive, false);
    if (allow_git && cfg->ignore_vcs)
        load_file_at(&v, dirfd, ".gitignore", true, cfg->case_insensitive,
                     false);
    if (cfg->ignore_dot) {
        load_file_at(&v, dirfd, ".ignore", false, cfg->case_insensitive,
                     false);
        load_file_at(&v, dirfd, ".rgignore", false, cfg->case_insensitive,
                     false);
    }
    bool boundary = cfg->require_git && has_git;
    if (v.n == 0 && !boundary) {
        rule_vec_free(&v);
        return ignore_set_ref(parent);
    }
    struct ignore_set *ns = set_new(ignore_set_ref(parent), dir_abs, &v);
    ns->repo_boundary = boundary;
    return ns;
}

bool ignore_is_ignored(const struct ignore_set *set, const char *fs_path,
                       const char *name, bool is_dir) {
    if (!set)
        return false;
    size_t flen = strlen(fs_path);
    bool skip_outer_git = false;
    for (const struct ignore_set *s = set; s; s = s->parent) {
        const char *rel = NULL;
        size_t blen = strlen(s->base);
        if (blen == 1 && s->base[0] == '/') {
            rel = (fs_path[0] == '/') ? fs_path + 1 : fs_path;
        } else if (flen > blen && strncmp(fs_path, s->base, blen) == 0 &&
                   fs_path[blen] == '/') {
            rel = fs_path + blen + 1;
        } else if (flen == blen && strncmp(fs_path, s->base, blen) == 0) {
            rel = "";
        } else if (s->custom_base) {
            /* Basename patterns still apply outside the CWD subtree. */
            for (size_t i = s->nrules; i > 0; i--) {
                const struct ignore_rule *r = &s->rules[i - 1];
                if (r->match_path || (r->dir_only && !is_dir))
                    continue;
                if (glob_match(&r->glob, name))
                    return !r->negated;
            }
            continue;
        } else {
            continue;
        }
        size_t rlen = strlen(rel);
        for (size_t i = s->nrules; i > 0; i--) {
            const struct ignore_rule *r = &s->rules[i - 1];
            if (skip_outer_git && r->is_git && !r->is_global)
                continue;
            if (r->dir_only && !is_dir)
                continue;
            if (r->match_path) {
                if (glob_match_n(&r->glob, rel, rlen))
                    return !r->negated;
            } else {
                if (glob_match(&r->glob, name))
                    return !r->negated;
            }
        }
        if (s->repo_boundary)
            skip_outer_git = true;
    }
    return false;
}
