#ifndef MTGREP_IGNORE_H
#define MTGREP_IGNORE_H

#include "mtgrep.h"
#include "glob.h"

struct ignore_config {
    bool enabled;
    bool require_git;
    bool ignore_parent;
    bool ignore_global;
    bool case_insensitive;
    bool ignore_vcs;
    bool ignore_dot;
    bool ignore_exclude;
    char **ignore_files;
    size_t n_ignore_files;
};

struct ignore_rule {
    struct glob_pat glob;
    bool negated;
    bool dir_only;
    bool match_path;
    bool is_git;
    bool is_global;
};

struct ignore_set {
    struct ignore_set *parent;
    atomic_int refcount;
    char *base;
    struct ignore_rule *rules;
    size_t nrules;
    bool repo_boundary;
    bool custom_base;
};

struct ignore_set *ignore_set_prepare_root(const char *root_abs,
                                           const struct ignore_config *cfg,
                                           bool *in_git_repo);
struct ignore_set *ignore_set_enter(struct ignore_set *parent,
                                    const char *dir_abs, int dirfd,
                                    bool *in_git_repo,
                                    const struct ignore_config *cfg);
struct ignore_set *ignore_set_ref(struct ignore_set *s);
void ignore_set_unref(struct ignore_set *s);
bool ignore_is_ignored(const struct ignore_set *set, const char *fs_path,
                       const char *name, bool is_dir);

#endif
