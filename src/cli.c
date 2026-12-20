#include "mtgrep.h"
#include "glob.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>

/* ---------- types ---------- */

static void type_def_add_glob(struct type_def *td, const char *g) {
    if (td->n == td->cap) {
        td->cap = td->cap ? td->cap * 2 : 8;
        td->globs = xreallocarray(td->globs, td->cap, sizeof(*td->globs));
    }
    td->globs[td->n++] = xstrdup(g);
}

static struct type_def *type_find_mut(struct type_table *t, const char *name) {
    for (size_t i = 0; i < t->n; i++)
        if (strcmp(t->v[i].name, name) == 0)
            return &t->v[i];
    return NULL;
}

const struct type_def *type_find(const struct type_table *t, const char *name) {
    for (size_t i = 0; i < t->n; i++)
        if (!t->v[i].cleared && strcmp(t->v[i].name, name) == 0)
            return &t->v[i];
    return NULL;
}

static struct type_def *type_get_or_add(struct type_table *t, const char *name,
                                        bool builtin) {
    struct type_def *td = type_find_mut(t, name);
    if (td)
        return td;
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 16;
        t->v = xreallocarray(t->v, t->cap, sizeof(*t->v));
    }
    td = &t->v[t->n++];
    memset(td, 0, sizeof(*td));
    td->name = xstrdup(name);
    td->builtin = builtin;
    return td;
}

static void type_add_spec(struct type_table *t, const char *spec) {
    const char *colon = strrchr(spec, ':');
    if (!colon || colon == spec || !colon[1])
        return;
    char *name = xstrndup(spec, (size_t)(colon - spec));
    struct type_def *td = type_get_or_add(t, name, false);
    td->cleared = false;
    const char *p = colon + 1;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t l = comma ? (size_t)(comma - p) : strlen(p);
        if (l > 0) {
            char *g = xstrndup(p, l);
            type_def_add_glob(td, g);
            free(g);
        }
        if (!comma)
            break;
        p = comma + 1;
    }
    free(name);
}

static void add_builtin_type(struct type_table *t, const char *name,
                             const char *globs) {
    struct type_def *td = type_get_or_add(t, name, true);
    const char *p = globs;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t l = comma ? (size_t)(comma - p) : strlen(p);
        while (l > 0 && (*p == ' '))
            p++, l--;
        if (l > 0) {
            char *g = xstrndup(p, l);
            type_def_add_glob(td, g);
            free(g);
        }
        if (!comma)
            break;
        p = comma + 1;
    }
}

#include "types_builtin.h"

void type_table_init_builtin(struct type_table *t) {
    memset(t, 0, sizeof(*t));
    for (size_t i = 0; i < sizeof(k_builtin_types) / sizeof(k_builtin_types[0]);
         i++) {
        add_builtin_type(t, k_builtin_types[i].name, k_builtin_types[i].globs);
    }
}

void type_table_free(struct type_table *t) {
    for (size_t i = 0; i < t->n; i++) {
        free(t->v[i].name);
        for (size_t j = 0; j < t->v[i].n; j++)
            free(t->v[i].globs[j]);
        free(t->v[i].globs);
    }
    free(t->v);
    memset(t, 0, sizeof(*t));
}

bool type_rule_matches(const struct type_def *td, const char *rel, size_t rel_len,
                       const char *name, size_t name_len) {
    if (!td)
        return false;
    for (size_t i = 0; i < td->n; i++) {
        const char *g = td->globs[i];
        if (strchr(g, '/')) {
            char *pat = xstrndup(g, strlen(g));
            bool m = glob_match_raw(pat, rel, false, true);
            free(pat);
            if (m)
                return true;
        } else {
            char *pat = xstrndup(g, strlen(g));
            char *nm = xstrndup(name, name_len);
            bool m = glob_match_raw(pat, nm, false, false);
            free(pat);
            free(nm);
            if (m)
                return true;
        }
    }
    return false;
}

void options_print_type_list(const struct options *opt) {
    for (size_t i = 0; i < opt->types.n; i++) {
        const struct type_def *td = &opt->types.v[i];
        if (td->cleared)
            continue;
        printf("%s:", td->name);
        if (td->n > 0) {
            printf(" ");
            for (size_t j = 0; j < td->n; j++) {
                if (j)
                    printf(", ");
                printf("%s", td->globs[j]);
            }
        }
        printf("\n");
    }
}

void glob_filters_free(struct glob_filters *gf) {
    if (!gf)
        return;
    for (size_t i = 0; i < gf->n; i++) {
        if (gf->v[i].pat) {
            glob_free(gf->v[i].pat);
            free(gf->v[i].pat);
        }
    }
    free(gf->v);
    memset(gf, 0, sizeof(*gf));
}

/* ---------- defaults and help ---------- */

static void apply_mode_defaults(struct options *opt, enum mt_mode mode) {
    opt->mode = mode;
    if (mode == MT_MODE_GREP) {
        opt->syntax = MT_SYN_BRE;
        opt->binary = MT_BIN_REPORT;
        opt->color = MT_COLOR_NEVER;
        opt->color_set = false;
        opt->recursive = false;
        opt->hidden = true;
        opt->no_ignore = true;
        opt->require_git = false;
        opt->ignore_parent = false;
        opt->ignore_global = false;
        opt->line_number = false;
        opt->default_path_stdin = true;
    } else {
        opt->syntax = MT_SYN_RUST;
        opt->binary = MT_BIN_SKIP;
        opt->color = MT_COLOR_AUTO;
        opt->color_set = false;
        opt->recursive = true;
        opt->hidden = false;
        opt->no_ignore = false;
        opt->require_git = true;
        opt->ignore_parent = true;
        opt->ignore_global = true;
        opt->line_number = false;
        opt->default_path_stdin = false;
    }
}

void options_init_defaults(struct options *opt) {
    memset(opt, 0, sizeof(*opt));
    opt->mode = MT_MODE_GREP;
    opt->max_depth = UINT32_MAX;
    opt->require_git = true;
    opt->ignore_parent = true;
    opt->ignore_global = true;
    opt->context_separator = xstrdup("--");
    opt->field_match_separator = xstrdup(":");
    opt->field_context_separator = xstrdup("-");
    opt->ignore_vcs = true;
    opt->ignore_dot = true;
    opt->ignore_exclude = true;
    opt->ignore_files_enabled = true;
    opt->unicode = true;
    apply_mode_defaults(opt, MT_MODE_GREP);
}

static void ensure_types(struct options *opt, bool *ready) {
    if (!*ready) {
        type_table_init_builtin(&opt->types);
        *ready = true;
    }
}

void options_free(struct options *opt) {
    strvec_free(&opt->patterns);
    strvec_free(&opt->ignore_files);
    strvec_free(&opt->type_includes);
    strvec_free(&opt->type_excludes);
    strvec_free(&opt->paths);
    glob_filters_free(&opt->globs);
    glob_filters_free(&opt->grep_includes);
    glob_filters_free(&opt->grep_excludes);
    glob_filters_free(&opt->grep_dir_excludes);
    glob_filters_free(&opt->pre_globs);
    type_table_free(&opt->types);
    free(opt->context_separator);
    free(opt->field_match_separator);
    free(opt->field_context_separator);
    free(opt->path_separator);
    free(opt->replace);
    free(opt->hyperlink_format);
    free(opt->pre_command);
    free(opt->pre_glob);
    free(opt->encoding);
    free(opt->hostname_bin);
    free(opt->label);
    free(opt->generate_kind);
    strvec_free(&opt->color_specs);
    memset(opt, 0, sizeof(*opt));
}

static void print_version_output(enum mt_mode mode) {
    if (mode == MT_MODE_GREP) {
        printf("mtgrep %s\n", MTGREP_VERSION);
        fputs(
            "Copyright (C) 2025 Free Software Foundation, Inc.\n"
            "License GPLv3+: GNU GPL version 3 or later <https://gnu.org/licenses/gpl.html>.\n"
            "This is free software: you are free to change and redistribute it.\n"
            "There is NO WARRANTY, to the extent permitted by law.\n"
            "\n"
            "Written by Mike Haertel and others; see\n"
            "<https://git.savannah.gnu.org/cgit/grep.git/tree/AUTHORS>.\n"
            "\n"
            "grep -P uses PCRE2 10.46 2025-08-27\n"
            , stdout);
    } else {
        printf("mtgrep %s\n", MTGREP_VERSION);
    }
}

const char *mtgrep_help_text(enum mt_mode mode) {
    if (mode == MT_MODE_GREP) {
        return
            "Usage: mtgrep [OPTION]... PATTERNS [FILE]...\n"
            "Search for PATTERNS in each FILE.\n"
            "Example: grep -i 'hello world' menu.h main.c\n"
            "PATTERNS can contain multiple patterns separated by newlines.\n"
            "\n"
            "Pattern selection and interpretation:\n"
            "  -E, --extended-regexp     PATTERNS are extended regular expressions\n"
            "  -F, --fixed-strings       PATTERNS are strings\n"
            "  -G, --basic-regexp        PATTERNS are basic regular expressions\n"
            "  -P, --perl-regexp         PATTERNS are Perl regular expressions\n"
            "  -e, --regexp=PATTERNS     use PATTERNS for matching\n"
            "  -f, --file=FILE           take PATTERNS from FILE\n"
            "  -i, --ignore-case         ignore case distinctions in patterns and data\n"
            "      --no-ignore-case      do not ignore case distinctions (default)\n"
            "  -w, --word-regexp         match only whole words\n"
            "  -x, --line-regexp         match only whole lines\n"
            "  -z, --null-data           a data line ends in 0 byte, not newline\n"
            "\n"
            "Miscellaneous:\n"
            "  -s, --no-messages         suppress error messages\n"
            "  -v, --invert-match        select non-matching lines\n"
            "  -V, --version             display version information and exit\n"
            "      --help                display this help text and exit\n"
            "\n"
            "Output control:\n"
            "  -m, --max-count=NUM       stop after NUM selected lines\n"
            "  -b, --byte-offset         print the byte offset with output lines\n"
            "  -n, --line-number         print line number with output lines\n"
            "      --line-buffered       flush output on every line\n"
            "  -H, --with-filename       print file name with output lines\n"
            "  -h, --no-filename         suppress the file name prefix on output\n"
            "      --label=LABEL         use LABEL as the standard input file name prefix\n"
            "  -o, --only-matching       show only nonempty parts of lines that match\n"
            "  -q, --quiet, --silent     suppress all normal output\n"
            "      --binary-files=TYPE   assume that binary files are TYPE;\n"
            "                            TYPE is 'binary', 'text', or 'without-match'\n"
            "  -a, --text                equivalent to --binary-files=text\n"
            "  -I                        equivalent to --binary-files=without-match\n"
            "  -d, --directories=ACTION  how to handle directories;\n"
            "                            ACTION is 'read', 'recurse', or 'skip'\n"
            "  -D, --devices=ACTION      how to handle devices, FIFOs and sockets;\n"
            "                            ACTION is 'read' or 'skip'\n"
            "  -r, --recursive           like --directories=recurse\n"
            "  -R, --dereference-recursive  likewise, but follow all symlinks\n"
            "      --include=GLOB        search only files that match GLOB (a file pattern)\n"
            "      --exclude=GLOB        skip files that match GLOB\n"
            "      --exclude-from=FILE   skip files that match any file pattern from FILE\n"
            "      --exclude-dir=GLOB    skip directories that match GLOB\n"
            "  -L, --files-without-match  print only names of FILEs with no selected lines\n"
            "  -l, --files-with-matches  print only names of FILEs with selected lines\n"
            "  -c, --count               print only a count of selected lines per FILE\n"
            "  -T, --initial-tab         make tabs line up (if needed)\n"
            "  -Z, --null                print 0 byte after FILE name\n"
            "\n"
            "Context control:\n"
            "  -B, --before-context=NUM  print NUM lines of leading context\n"
            "  -A, --after-context=NUM   print NUM lines of trailing context\n"
            "  -C, --context=NUM         print NUM lines of output context\n"
            "  -NUM                      same as --context=NUM\n"
            "      --group-separator=SEP  print SEP on line between matches with context\n"
            "      --no-group-separator  do not print separator for matches with context\n"
            "      --color[=WHEN],\n"
            "      --colour[=WHEN]       use markers to highlight the matching strings;\n"
            "                            WHEN is 'always', 'never', or 'auto'\n"
            "  -U, --binary              do not strip CR characters at EOL (MSDOS/Windows)\n"
            "\n"
            "When FILE is '-', read standard input.  If no FILE is given, read standard\n"
            "input, but with -r, recursively search the working directory instead.  With\n"
            "fewer than two FILEs, assume -h.  Exit status is 0 if any line is selected,\n"
            "1 otherwise; if any error occurs and -q is not given, the exit status is 2.\n"
            "\n"
            "Report bugs to: bug-grep@gnu.org\n"
            "GNU grep home page: <https://www.gnu.org/software/grep/>\n"
            "General help using GNU software: <https://www.gnu.org/gethelp/>\n";
    }
    return
        "Usage: mtgrep --mode=ripgrep [OPTION]... PATTERN [PATH]...\n"
        "Recursively search PATH (default .) for PATTERN (ripgrep-compatible mode).\n"
        "Mode selection: --mode=ripgrep | --mode=grep (default)\n\n"
        "Search options:\n"
        "  -e, --regexp=PATTERN       add a pattern\n"
        "  -f, --file=FILE            read patterns from FILE\n"
        "  -F, --fixed-strings        treat patterns as literal strings\n"
        "  -i, --ignore-case          case insensitive search\n"
        "  -s, --case-sensitive       case sensitive search\n"
        "  -S, --smart-case           case insensitive unless pattern has uppercase\n"
        "  -v, --invert-match         invert matching\n"
        "  -w, --word-regexp          match whole words only\n"
        "  -x, --line-regexp          match whole lines only\n"
        "  -P, --pcre2                use PCRE2 regex engine\n"
        "  -m, --max-count=NUM        limit matches per file\n"
        "  -A/-B/-C NUM               context lines\n"
        "  -a, --text                 search binary files as text\n"
        "  -q, --quiet                suppress output, stop after first match\n"
        "Filtering:\n"
        "  -g, --glob=GLOB            include/exclude files by glob\n"
        "  -G, --glob-not=GLOB        exclude files by glob\n"
        "      --iglob=GLOB           case-insensitive glob\n"
        "  -t, --type=TYPE            include file type\n"
        "  -T, --type-not=TYPE        exclude file type\n"
        "      --type-add=SPEC        add type definition\n"
        "      --type-clear=TYPE      clear type definition\n"
        "      --type-list            list file types\n"
        "      --hidden               search hidden files\n"
        "      --no-ignore            do not respect ignore files\n"
        "      --no-require-git       respect ignore files outside git repos\n"
        "      --ignore-file=PATH     add an ignore file\n"
        "  -u, --unrestricted         reduce filtering (repeatable)\n"
        "  -d, --max-depth=NUM        limit directory depth\n"
        "      --max-filesize=SIZE    skip larger files\n"
        "      --one-file-system      do not cross filesystem boundaries\n"
        "  -L, --follow               follow symbolic links\n"
        "Output:\n"
        "  -n, --line-number          show line numbers\n"
        "  -N, --no-line-number       hide line numbers\n"
        "      --column               show column numbers\n"
        "  -b, --byte-offset          show byte offsets\n"
        "  -o, --only-matching        print only matching text\n"
        "  -c, --count                count matching lines\n"
        "      --count-matches        count matches\n"
        "  -l, --files-with-matches   list matching files\n"
        "      --files-without-match  list non-matching files\n"
        "      --files                list files that would be searched\n"
        "      --include-zero         include zero counts\n"
        "      --passthru             print all lines\n"
        "      --heading/--no-heading control file headings\n"
        "      --color=WHEN           never, always, auto\n"
        "  -0, --null                 use NUL after file paths\n"
        "      --crlf                 support CRLF line terminators\n"
        "  -H, --with-filename        always print file names\n"
        "  -I, --no-filename          never print file names\n"
        "  -j, --threads=NUM          number of worker threads (0=auto)\n"
        "  -V, --version              print version\n"
        "  -h, --help                 display this help\n";
}

/* ---------- mode prescan ---------- */

static bool opt_takes_arg_long(const char *n, size_t l) {
    static const char *names[] = {
        "mode", "regexp", "file", "max-count", "after-context",
        "before-context", "context", "threads", "glob", "iglob",
        "glob-not", "type", "type-not", "type-add", "type-clear",
        "max-depth", "max-filesize", "max-columns", "ignore-file",
        "field-match-separator", "context-separator", "path-separator",
        "encoding", "pre", "replace", "color", "colour", "binary-files",
        NULL
    };
    for (int i = 0; names[i]; i++) {
        if (strlen(names[i]) == l && strncmp(n, names[i], l) == 0)
            return true;
    }
    return false;
}

static bool short_takes_arg(char c) {
    return strchr("efmABCjMgGtTd", c) != NULL;
}

static int prescan_mode(int argc, char **argv, enum mt_mode *out) {
    bool found = false;
    enum mt_mode mode = MT_MODE_GREP;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0)
            break;
        if (a[0] == '-' && a[1] == '-') {
            const char *n = a + 2;
            const char *eq = strchr(n, '=');
            size_t nl = eq ? (size_t)(eq - n) : strlen(n);
            if (nl == 4 && strncmp(n, "mode", 4) == 0) {
                const char *val = NULL;
                if (eq)
                    val = eq + 1;
                else if (i + 1 < argc)
                    val = argv[++i];
                else {
                    fprintf(stderr, "mtgrep: option --mode requires a value\n");
                    return 2;
                }
                enum mt_mode m;
                if (strcmp(val, "grep") == 0)
                    m = MT_MODE_GREP;
                else if (strcmp(val, "ripgrep") == 0)
                    m = MT_MODE_RIPGREP;
                else {
                    fprintf(stderr,
                            "mtgrep: invalid mode '%s' (expected grep or ripgrep)\n",
                            val);
                    return 2;
                }
                if (found && m != mode) {
                    fprintf(stderr, "mtgrep: conflicting --mode values\n");
                    return 2;
                }
                found = true;
                mode = m;
                continue;
            }
            if (!eq && opt_takes_arg_long(n, nl) && i + 1 < argc)
                i++;
            continue;
        }
        if (a[0] == '-' && a[1] != '\0') {
            bool skip_next = false;
            for (const char *p = a + 1; *p; p++) {
                if (short_takes_arg(*p)) {
                    if (!p[1])
                        skip_next = true;
                    break;
                }
            }
            if (skip_next && i + 1 < argc)
                i++;
        }
    }
    *out = mode;
    return 0;
}

/* ---------- helpers ---------- */

static const char *long_value(const char *arg, const char *name, bool *matched) {
    size_t n = strlen(name);
    if (strncmp(arg, name, n) != 0)
        return NULL;
    if (arg[n] == '=') {
        *matched = true;
        return arg + n + 1;
    }
    if (arg[n] == '\0') {
        *matched = true;
        return NULL;
    }
    return NULL;
}

static enum mt_mode g_parse_mode = MT_MODE_GREP;

static void grep_usage_error(void) {
    fprintf(stderr,
            "Usage: mtgrep [OPTION]... PATTERNS [FILE]...\n"
            "Try 'mtgrep --help' for more information.\n");
}

static bool grep_long_noarg_with_value(const char *arg, size_t *name_len) {
    if (strncmp(arg, "--", 2) != 0)
        return false;
    const char *eq = strchr(arg + 2, '=');
    if (!eq)
        return false;
    size_t nl = (size_t)(eq - (arg + 2));
    static const char *noarg[] = {
        "extended-regexp", "fixed-strings", "basic-regexp", "perl-regexp",
        "ignore-case", "no-ignore-case", "word-regexp", "line-regexp",
        "null-data", "no-messages", "invert-match", "line-number",
        "byte-offset", "only-matching", "quiet", "silent", "text",
        "line-buffered", "with-filename", "no-filename", "recursive",
        "dereference-recursive", "files-without-match", "files-with-matches",
        "count", "initial-tab", "null", "no-group-separator", "help",
        "version", "binary", NULL
    };
    for (int i = 0; noarg[i]; i++) {
        if (strlen(noarg[i]) == nl && strncmp(arg + 2, noarg[i], nl) == 0) {
            *name_len = nl;
            return true;
        }
    }
    return false;
}

struct grep_long_opt {
    const char *name;
    const char *canon;
    unsigned char has_arg; /* 0 = none, 1 = required, 2 = optional */
    bool show;
};

static const struct grep_long_opt grep_long_opts[] = {
    {"after-context", "--after-context", 1, true},
    {"basic-regexp", "--basic-regexp", 0, true},
    {"before-context", "--before-context", 1, true},
    {"binary-files", "--binary-files", 1, true},
    {"byte-offset", "--byte-offset", 0, true},
    {"binary", "--binary", 0, true},
    {"context", "--context", 1, true},
    {"color", "--color", 2, true},
    {"colour", "--color", 2, true},
    {"count", "--count", 0, true},
    {"devices", "--devices", 1, true},
    {"directories", "--directories", 1, true},
    {"dereference-recursive", "--dereference-recursive", 0, true},
    {"extended-regexp", "--extended-regexp", 0, true},
    {"exclude", "--exclude", 1, true},
    {"exclude-from", "--exclude-from", 1, true},
    {"exclude-dir", "--exclude-dir", 1, true},
    {"fixed-regexp", "--fixed-strings", 0, true},
    {"file", "--file", 1, true},
    {"files-with-matches", "--files-with-matches", 0, true},
    {"files-without-match", "--files-without-match", 0, true},
    {"fixed-strings", "--fixed-strings", 0, false},
    {"group-separator", "--group-separator", 1, true},
    {"help", "--help", 0, true},
    {"include", "--include", 1, true},
    {"ignore-case", "--ignore-case", 0, true},
    {"initial-tab", "--initial-tab", 0, true},
    {"invert-match", "--invert-match", 0, true},
    {"label", "--label", 1, true},
    {"line-buffered", "--line-buffered", 0, true},
    {"line-number", "--line-number", 0, true},
    {"line-regexp", "--line-regexp", 0, true},
    {"max-count", "--max-count", 1, true},
    {"no-ignore-case", "--no-ignore-case", 0, true},
    {"no-filename", "--no-filename", 0, true},
    {"no-group-separator", "--no-group-separator", 0, true},
    {"no-messages", "--no-messages", 0, true},
    {"null", "--null", 0, true},
    {"null-data", "--null-data", 0, true},
    {"only-matching", "--only-matching", 0, true},
    {"perl-regexp", "--perl-regexp", 0, true},
    {"quiet", "--quiet", 0, true},
    {"recursive", "--recursive", 0, true},
    {"regexp", "--regexp", 1, true},
    {"silent", "--quiet", 0, true},
    {"text", "--text", 0, true},
    {"version", "--version", 0, true},
    {"with-filename", "--with-filename", 0, true},
    {"word-regexp", "--word-regexp", 0, true},
};

static bool resolve_grep_long(const char *arg, char **out) {
    const char *name = arg + 2;
    const char *eq = strchr(name, '=');
    size_t nlen = eq ? (size_t)(eq - name) : strlen(name);
    const struct grep_long_opt *exact = NULL;
    const struct grep_long_opt *first = NULL;
    int nmatch = 0;
    bool all_equiv = true;
    for (size_t k = 0; k < sizeof(grep_long_opts) / sizeof(grep_long_opts[0]); k++) {
        const struct grep_long_opt *e = &grep_long_opts[k];
        size_t el = strlen(e->name);
        if (el < nlen || strncmp(e->name, name, nlen) != 0)
            continue;
        if (el == nlen) {
            exact = e;
            break;
        }
        if (!first) {
            first = e;
        } else if (strcmp(first->canon, e->canon) != 0 ||
                   first->has_arg != e->has_arg) {
            all_equiv = false;
        }
        nmatch++;
    }
    const struct grep_long_opt *chosen = NULL;
    if (exact) {
        chosen = exact;
    } else if (nmatch == 0) {
        *out = NULL;
        return true;
    } else if (nmatch == 1 || all_equiv) {
        chosen = first;
    } else {
        fprintf(stderr, "mtgrep: option '%s' is ambiguous; possibilities:", arg);
        for (size_t k = 0; k < sizeof(grep_long_opts) / sizeof(grep_long_opts[0]); k++) {
            const struct grep_long_opt *e = &grep_long_opts[k];
            if (!e->show)
                continue;
            size_t el = strlen(e->name);
            if (el >= nlen && strncmp(e->name, name, nlen) == 0 && el != nlen)
                fprintf(stderr, " '--%s'", e->name);
        }
        fputc('\n', stderr);
        grep_usage_error();
        return false;
    }
    if (eq && chosen->has_arg == 0) {
        fprintf(stderr, "mtgrep: option '%.*s' doesn't allow an argument\n",
                (int)(nlen + 2), arg);
        grep_usage_error();
        return false;
    }
    size_t clen = strlen(chosen->canon);
    if (strncmp(arg, chosen->canon, clen) == 0 &&
        (arg[clen] == '\0' || arg[clen] == '=')) {
        *out = NULL;
        return true;
    }
    size_t vlen = eq ? strlen(eq) : 0;
    char *res = xmalloc(clen + vlen + 1);
    memcpy(res, chosen->canon, clen);
    if (eq)
        memcpy(res + clen, eq, vlen + 1);
    else
        res[clen] = '\0';
    *out = res;
    return true;
}

static bool parse_grep_max_count(const char *s, uint64_t *out, bool *unlimited) {
    if (!s || !*s)
        return false;
    const char *p = s;
    bool neg = false;
    if (*p == '-' || *p == '+') {
        neg = (*p == '-');
        p++;
    }
    if (!*p)
        return false;
    uint64_t v = 0;
    bool saturated = false;
    for (; *p; p++) {
        if (*p < '0' || *p > '9')
            return false;
        uint64_t d = (uint64_t)(*p - '0');
        if (saturated)
            continue;
        if (v > (UINT64_MAX - d) / 10) {
            v = UINT64_MAX;
            saturated = true;
        } else {
            v = v * 10 + d;
        }
    }
    *unlimited = neg;
    *out = v;
    return true;
}

static const char *take_val(const char *inline_val, int *ip, int argc,
                            char **argv, const char *optname, bool *err) {
    if (inline_val)
        return inline_val;
    if (*ip + 1 >= argc) {
        fprintf(stderr, "mtgrep: option '%s' requires an argument\n", optname);
        if (g_parse_mode == MT_MODE_GREP)
            grep_usage_error();
        *err = true;
        return NULL;
    }
    return argv[++(*ip)];
}

static bool add_glob_filter(struct options *opt, const char *raw, bool ci_force,
                            bool force_negated) {
    bool neg = force_negated;
    const char *p = raw;
    if (*p == '!') {
        neg = !force_negated;
        p++;
    }
    if (!*p)
        return false;
    bool path_mode = strchr(p, '/') != NULL;
    if (*p == '/') {
        p++;
        path_mode = true;
        if (!*p)
            return false;
    }
    struct glob_filters *gf = &opt->globs;
    if (gf->n == gf->cap) {
        gf->cap = gf->cap ? gf->cap * 2 : 8;
        gf->v = xreallocarray(gf->v, gf->cap, sizeof(*gf->v));
    }
    struct glob_filter *f = &gf->v[gf->n++];
    memset(f, 0, sizeof(*f));
    f->pat = xcalloc(1, sizeof(*f->pat));
    f->negated = neg;
    f->case_insensitive = ci_force || opt->glob_case_insensitive;
    f->path_mode = path_mode;
    f->original_path_mode = path_mode;
    glob_init(f->pat, p, f->case_insensitive, path_mode);
    return true;
}

static void set_all_glob_ci(struct options *opt, bool ci) {
    for (size_t i = 0; i < opt->globs.n; i++) {
        struct glob_filter *f = &opt->globs.v[i];
        char *poly = xstrdup(f->pat->poly ? f->pat->poly : "");
        glob_free(f->pat);
        f->case_insensitive = ci;
        glob_init(f->pat, poly, ci, f->path_mode);
        free(poly);
    }
}

static bool color_all_hex(const char *val) {
    if (!*val)
        return false;
    for (const char *p = val; *p; p++)
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') ||
              (*p >= 'A' && *p <= 'F')))
            return false;
    return true;
}

static bool color_ansi256_value(const char *val, int *out) {
    if (val[0] == '0' && val[1] == 'x') {
        if (!val[2])
            return false;
        for (const char *p = val + 2; *p; p++)
            if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') ||
                  (*p >= 'A' && *p <= 'F')))
                return false;
        unsigned long n = strtoul(val + 2, NULL, 16);
        if (n > 255)
            return false;
        *out = (int)n;
        return true;
    }
    for (const char *p = val; *p; p++)
        if (*p < '0' || *p > '9')
            return false;
    if (!*val)
        return false;
    unsigned long n = strtoul(val, NULL, 10);
    if (n > 255)
        return false;
    *out = (int)n;
    return true;
}

static bool color_spec_value_valid(const char *val, bool *ansi256_err) {
    static const char *names[] = {"black", "red", "green", "yellow",
                                  "blue", "magenta", "cyan", "white"};
    for (int k = 0; k < 8; k++)
        if (strcasecmp(val, names[k]) == 0)
            return true;
    int n = 0;
    if (color_ansi256_value(val, &n))
        return true;
    *ansi256_err = !(val[0] == '0' && val[1] == 'x') &&
                    (!*val || color_all_hex(val));
    return false;
}

static bool parse_devices_action(const char *s, int *out) {
    if (strcmp(s, "read") == 0)
        *out = 0;
    else if (strcmp(s, "skip") == 0)
        *out = 1;
    else
        return false;
    return true;
}

static bool parse_size(const char *s, uint64_t *out) {
    if (!s || !*s)
        return false;
    uint64_t v = 0;
    const char *p = s;
    while (*p >= '0' && *p <= '9') {
        uint64_t d = (uint64_t)(*p - '0');
        if (v > (UINT64_MAX - d) / 10)
            return false;
        v = v * 10 + d;
        p++;
    }
    if (p == s)
        return false;
    uint64_t mult = 1;
    if (*p) {
        char c = (char)tolower((unsigned char)*p++);
        if (c == 'k')
            mult = 1024ull;
        else if (c == 'm')
            mult = 1024ull * 1024;
        else if (c == 'g')
            mult = 1024ull * 1024 * 1024;
        else if (c == 't')
            mult = 1024ull * 1024 * 1024 * 1024;
        else if (c == 'b')
            mult = 1;
        else
            return false;
        if (*p)
            return false;
    }
    if (mult != 0 && v > UINT64_MAX / mult)
        return false;
    *out = v * mult;
    return true;
}

static void add_grep_glob(struct glob_filters *gf, const char *raw) {
    if (!raw || !*raw)
        return;
    if (gf->n == gf->cap) {
        gf->cap = gf->cap ? gf->cap * 2 : 8;
        gf->v = xreallocarray(gf->v, gf->cap, sizeof(*gf->v));
    }
    struct glob_filter *f = &gf->v[gf->n++];
    memset(f, 0, sizeof(*f));
    f->pat = xcalloc(1, sizeof(*f->pat));
    glob_init(f->pat, raw, false, false);
    f->case_insensitive = false;
    f->path_mode = false;
    f->original_path_mode = false;
    f->negated = false;
}

static bool load_paths_file(struct strvec *out, const char *path,
                            bool nul_sep) {
    FILE *f = strcmp(path, "-") == 0 ? stdin : fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "mtgrep: %s: %s\n", path, strerror(errno));
        return false;
    }
    if (nul_sep) {
        char *buf = NULL;
        size_t cap = 0, len = 0;
        for (;;) {
            if (len + 4096 > cap) {
                cap = cap ? cap * 2 : 8192;
                buf = xrealloc(buf, cap);
            }
            size_t n = fread(buf + len, 1, cap - len > 4096 ? 4096 : cap - len, f);
            len += n;
            if (n == 0) {
                if (ferror(f)) {
                    free(buf);
                    if (f != stdin)
                        fclose(f);
                    return false;
                }
                if (feof(f))
                    break;
            }
        }
        size_t start = 0;
        for (size_t i = 0; i <= len; i++) {
            if (i == len || buf[i] == '\0') {
                if (i > start) {
                    char *p = xstrndup(buf + start, i - start);
                    strvec_push_owned(out, p);
                }
                start = i + 1;
            }
        }
        free(buf);
    } else {
        char *line = NULL;
        size_t cap = 0;
        ssize_t n;
        while ((n = getline(&line, &cap, f)) >= 0) {
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
                n--;
            if (n > 0) {
                char *p = xstrndup(line, (size_t)n);
                strvec_push_owned(out, p);
            }
        }
        free(line);
    }
    if (f != stdin)
        fclose(f);
    return true;
}

static bool load_exclude_file(struct options *opt, const char *path) {
    FILE *f = strcmp(path, "-") == 0 ? stdin : fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "mtgrep: %s: %s\n", path, strerror(errno));
        return false;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            n--;
        if (n > 0) {
            char *pat = xstrndup(line, (size_t)n);
            add_grep_glob(&opt->grep_excludes, pat);
            free(pat);
        }
    }
    free(line);
    if (f != stdin)
        fclose(f);
    return true;
}

static bool parse_sort_mode(const char *v, enum mt_sort_mode *out) {
    if (strcmp(v, "none") == 0)
        *out = MT_SORT_NONE;
    else if (strcmp(v, "path") == 0)
        *out = MT_SORT_PATH;
    else if (strcmp(v, "modified") == 0)
        *out = MT_SORT_MODIFIED;
    else if (strcmp(v, "accessed") == 0)
        *out = MT_SORT_ACCESSED;
    else if (strcmp(v, "created") == 0)
        *out = MT_SORT_CREATED;
    else
        return false;
    return true;
}

static bool load_pattern_file(struct options *opt, const char *path) {
    FILE *f = strcmp(path, "-") == 0 ? stdin : fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "mtgrep: %s: %s\n", path, strerror(errno));
        return false;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            n--;
        char *pat = xstrndup(line, (size_t)n);
        strvec_push_owned(&opt->patterns, pat);
    }
    free(line);
    if (f != stdin)
        fclose(f);
    opt->patterns_specified = true;
    return true;
}

/* ---------- main parser ---------- */

int cli_parse(int argc, char **argv, struct options *opt) {
    enum mt_mode pmode;
    int prc = prescan_mode(argc, argv, &pmode);
    if (prc != 0)
        return prc;
    options_init_defaults(opt);
    apply_mode_defaults(opt, pmode);
    g_parse_mode = opt->mode;
    bool err = false;
    int err_rc = 2;
    bool types_ready = false;
    struct strvec positional = {0};
    struct strvec in_paths = {0};
    size_t *pos_order = NULL;
    size_t *in_order = NULL;
    size_t pos_cap = 0, in_cap = 0;
    bool end_opts = false;
    char *gnu_resolved = NULL;

    for (int i = 1; i < argc && !err; i++) {
        free(gnu_resolved);
        gnu_resolved = NULL;
        const char *a = argv[i];
        if (!end_opts && strcmp(a, "--") == 0) {
            end_opts = true;
            continue;
        }
        if (end_opts || a[0] != '-' || a[1] == '\0') {
            if (positional.n == pos_cap) {
                pos_cap = pos_cap ? pos_cap * 2 : 16;
                pos_order = xreallocarray(pos_order, pos_cap, sizeof(size_t));
            }
            pos_order[positional.n] = (size_t)i;
            strvec_push(&positional, a);
            continue;
        }
        if (a[0] == '-' && a[1] == '-' && a[2] == '\0') {
            end_opts = true;
            continue;
        }
        if (a[0] == '-' && a[1] == '-') {
            bool m = false;
            const char *v = NULL;
            const char *arg = a;
            if (opt->mode == MT_MODE_GREP &&
                strcmp(arg, "--mode") != 0 &&
                strncmp(arg, "--mode=", 7) != 0) {
                if (!resolve_grep_long(arg, &gnu_resolved)) {
                    err = true;
                    continue;
                }
                if (gnu_resolved)
                    arg = gnu_resolved;
            }
            if (opt->mode == MT_MODE_GREP) {
                size_t nl = 0;
                if (grep_long_noarg_with_value(arg, &nl)) {
                    fprintf(stderr, "mtgrep: option '%.*s' doesn't allow an argument\n",
                            (int)(nl + 2), arg);
                    grep_usage_error();
                    err = true;
                    continue;
                }
            }
            v = long_value(arg, "--mode", &m);
            if (m) {
                (void)take_val(v, &i, argc, argv, "--mode", &err);
                continue;
            }
            v = long_value(arg, "--help", &m);
            if (m) {
                fputs(mtgrep_help_text(opt->mode), stdout);
                strvec_free(&positional);
                strvec_free(&in_paths);
                free(pos_order); free(in_order);
                return 1;
            }
            v = long_value(arg, "--version", &m);
            if (m) {
                print_version_output(opt->mode);
                strvec_free(&positional);
                strvec_free(&in_paths);
                free(pos_order); free(in_order);
                return 1;
            }
            v = long_value(arg, "--regexp", &m);
            if (m) {
                v = take_val(v, &i, argc, argv, "--regexp", &err);
                if (!err) {
                    strvec_push(&opt->patterns, v);
                    opt->patterns_specified = true;
                }
                continue;
            }
            v = long_value(arg, "--file", &m);
            if (m) {
                v = take_val(v, &i, argc, argv, "--file", &err);
                if (!err && !load_pattern_file(opt, v))
                    err = true;
                continue;
            }
            v = long_value(arg, "--fixed-strings", &m);
            if (m) {
                opt->fixed_strings = true;
                continue;
            }
            v = long_value(arg, "--ignore-case", &m);
            if (m) {
                opt->ignore_case = true;
                opt->case_sensitive = false;
                continue;
            }
            v = long_value(arg, "--no-ignore-case", &m);
            if (m) {
                if (opt->mode == MT_MODE_GREP) {
                    opt->ignore_case = false;
                    opt->case_sensitive = true;
                    opt->smart_case = false;
                } else {
                    fprintf(stderr, "mtgrep: unrecognized option '%s'\n", arg);
                    err = true;
                }
                continue;
            }
            v = long_value(arg, "--case-sensitive", &m);
            if (m) {
                opt->case_sensitive = true;
                opt->ignore_case = false;
                opt->smart_case = false;
                continue;
            }
            v = long_value(arg, "--smart-case", &m);
            if (m) {
                opt->smart_case = true;
                opt->case_sensitive = false;
                opt->ignore_case = false;
                continue;
            }
            v = long_value(arg, "--invert-match", &m);
            if (m) {
                opt->invert_match = true;
                continue;
            }
            v = long_value(arg, "--word-regexp", &m);
            if (m) {
                opt->word_regexp = true;
                continue;
            }
            v = long_value(arg, "--line-regexp", &m);
            if (m) {
                opt->line_regexp = true;
                continue;
            }
            v = long_value(arg, "--extended-regexp", &m);
            if (m) {
                opt->syntax = MT_SYN_ERE;
                continue;
            }
            v = long_value(arg, "--basic-regexp", &m);
            if (m) {
                opt->syntax = MT_SYN_BRE;
                continue;
            }
            v = long_value(arg, "--perl-regexp", &m);
            if (m) {
                opt->pcre2 = true;
                opt->syntax = MT_SYN_PCRE;
                continue;
            }
            v = long_value(arg, "--pcre2", &m);
            if (m) {
                opt->pcre2 = true;
                opt->syntax = MT_SYN_PCRE;
                continue;
            }
            v = long_value(arg, "--no-unicode", &m);
            if (m) {
                opt->unicode = false;
                continue;
            }
            v = long_value(arg, "--unicode", &m);
            if (m) {
                opt->unicode = true;
                continue;
            }
            v = long_value(arg, "--line-number", &m);
            if (m) {
                opt->line_number = true;
                opt->line_number_set = true;
                continue;
            }
            v = long_value(arg, "--no-line-number", &m);
            if (m) {
                opt->line_number = false;
                opt->line_number_set = true;
                continue;
            }
            v = long_value(arg, "--column", &m);
            if (m) {
                opt->column = true;
                continue;
            }
            v = long_value(arg, "--byte-offset", &m);
            if (m) {
                opt->byte_offset = true;
                continue;
            }
            v = long_value(arg, "--only-matching", &m);
            if (m) {
                opt->only_matching = true;
                continue;
            }
            v = long_value(arg, "--count", &m);
            if (m) {
                opt->count_only = true;
                continue;
            }
            v = long_value(arg, "--count-matches", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: --count-matches is only supported in ripgrep mode\n");
                    err = true;
                    continue;
                }
                opt->count_matches = true;
                continue;
            }
            v = long_value(arg, "--files-with-matches", &m);
            if (m) {
                opt->files_with_matches = true;
                continue;
            }
            v = long_value(arg, "--files-without-match", &m);
            if (m) {
                opt->files_without_match = true;
                continue;
            }
            v = long_value(arg, "--files", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: --files is only supported in ripgrep mode\n");
                    err = true;
                    continue;
                }
                opt->files_mode = true;
                continue;
            }
            v = long_value(arg, "--quiet", &m);
            if (m) {
                opt->quiet = true;
                continue;
            }
            v = long_value(arg, "--silent", &m);
            if (m) {
                opt->quiet = true;
                continue;
            }
            v = long_value(arg, "--no-messages", &m);
            if (m) {
                opt->no_messages = true;
                continue;
            }
            v = long_value(arg, "--max-count", &m);
            if (m) {
                v = take_val(v, &i, argc, argv, "--max-count", &err);
                uint64_t nv;
                bool unlimited = false;
                if (!err && opt->mode == MT_MODE_GREP) {
                    if (!parse_grep_max_count(v, &nv, &unlimited)) {
                        fprintf(stderr, "mtgrep: invalid max count\n");
                        err = true;
                    } else if (unlimited) {
                        opt->max_count_set = false;
                        opt->max_count = 0;
                    } else {
                        opt->max_count_set = true;
                        opt->max_count = nv;
                    }
                } else if (!err && !parse_u64_str(v, &nv)) {
                    fprintf(stderr, "mtgrep: invalid --max-count '%s'\n", v);
                    err = true;
                } else if (!err) {
                    opt->max_count_set = true;
                    opt->max_count = nv;
                }
                continue;
            }
            v = long_value(arg, "--after-context", &m);
            if (m) {
                v = take_val(v, &i, argc, argv, "--after-context", &err);
                uint64_t nv;
                if (!err && opt->mode == MT_MODE_GREP &&
                    !parse_u64_saturate(v, &nv)) {
                    fprintf(stderr, "mtgrep: %s: invalid context length argument\n", v);
                    err = true;
                } else if (!err && opt->mode == MT_MODE_GREP) {
                    opt->after_ctx = nv;
                    opt->context_requested = true;
                } else if (!err && !parse_u64_str(v, &nv)) {
                    fprintf(stderr, "mtgrep: invalid --after-context '%s'\n", v);
                    err = true;
                } else if (!err) {
                    opt->after_ctx = nv;
                    opt->context_requested = true;
                }
                continue;
            }
            v = long_value(arg, "--before-context", &m);
            if (m) {
                v = take_val(v, &i, argc, argv, "--before-context", &err);
                uint64_t nv;
                if (!err && opt->mode == MT_MODE_GREP &&
                    !parse_u64_saturate(v, &nv)) {
                    fprintf(stderr, "mtgrep: %s: invalid context length argument\n", v);
                    err = true;
                } else if (!err && opt->mode == MT_MODE_GREP) {
                    opt->before_ctx = nv;
                    opt->context_requested = true;
                } else if (!err && !parse_u64_str(v, &nv)) {
                    fprintf(stderr, "mtgrep: invalid --before-context '%s'\n", v);
                    err = true;
                } else if (!err) {
                    opt->before_ctx = nv;
                    opt->context_requested = true;
                }
                continue;
            }
            v = long_value(arg, "--context", &m);
            if (m) {
                v = take_val(v, &i, argc, argv, "--context", &err);
                uint64_t nv;
                if (!err && opt->mode == MT_MODE_GREP &&
                    !parse_u64_saturate(v, &nv)) {
                    fprintf(stderr, "mtgrep: %s: invalid context length argument\n", v);
                    err = true;
                } else if (!err && opt->mode == MT_MODE_GREP) {
                    opt->before_ctx = opt->after_ctx = nv;
                    opt->context_requested = true;
                } else if (!err && !parse_u64_str(v, &nv)) {
                    fprintf(stderr, "mtgrep: invalid --context '%s'\n", v);
                    err = true;
                } else if (!err) {
                    opt->before_ctx = opt->after_ctx = nv;
                    opt->context_requested = true;
                }
                continue;
            }
            v = long_value(arg, "--threads", &m);
            if (m) {
                v = take_val(v, &i, argc, argv, "--threads", &err);
                uint64_t nv;
                if (!err && (!parse_u64_str(v, &nv) || nv > INT_MAX)) {
                    fprintf(stderr, "mtgrep: invalid --threads '%s'\n", v);
                    err = true;
                } else if (!err) {
                    opt->threads = (int)nv;
                }
                continue;
            }
            v = long_value(arg, "--with-filename", &m);
            if (m) {
                opt->with_filename = true;
                opt->no_filename = false;
                continue;
            }
            v = long_value(arg, "--no-filename", &m);
            if (m) {
                if (opt->mode == MT_MODE_GREP) {
                    opt->no_filename = true;
                    opt->with_filename = false;
                } else {
                    opt->no_filename = true;
                    opt->with_filename = false;
                }
                continue;
            }
            v = long_value(arg, "--null", &m);
            if (m) {
                opt->null_sep = true;
                continue;
            }
            v = long_value(arg, "--text", &m);
            if (m) {
                opt->text = true;
                opt->binary = MT_BIN_TEXT;
                continue;
            }
            v = long_value(arg, "--binary", &m);
            if (m) {
                if (opt->mode == MT_MODE_RIPGREP)
                    opt->binary_search = true;
                /* GNU grep -U/--binary: no-op on POSIX (do not strip CR) */
                continue;
            }
            v = long_value(arg, "--binary-files", &m);
            if (m) {
                v = take_val(v, &i, argc, argv, "--binary-files", &err);
                if (!err) {
                    if (strcmp(v, "text") == 0) {
                        opt->binary = MT_BIN_TEXT;
                        opt->text = true;
                    } else if (strcmp(v, "without-match") == 0) {
                        opt->binary = MT_BIN_SKIP;
                    } else if (strcmp(v, "binary") == 0) {
                        opt->binary = MT_BIN_REPORT;
                    } else if (opt->mode == MT_MODE_GREP) {
                        fprintf(stderr, "mtgrep: unknown binary-files type\n");
                        err = true;
                    } else {
                        fprintf(stderr, "mtgrep: invalid --binary-files '%s'\n", v);
                        err = true;
                    }
                }
                continue;
            }
            v = long_value(arg, "--recursive", &m);
            if (m) {
                opt->recursive = true;
                continue;
            }
            v = long_value(arg, "--dereference-recursive", &m);
            if (m) {
                opt->recursive = true;
                opt->follow = true;
                continue;
            }
            v = long_value(arg, "--follow", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--follow' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->follow = true;
                continue;
            }
            v = long_value(arg, "--hidden", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--hidden' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->hidden = true;
                continue;
            }
            v = long_value(arg, "--no-ignore", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--no-ignore' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->no_ignore = true;
                continue;
            }
            v = long_value(arg, "--no-require-git", &m);
            if (m) {
                opt->require_git = false;
                opt->no_require_git_set = true;
                continue;
            }
            v = long_value(arg, "--no-ignore-parent", &m);
            if (m) {
                opt->ignore_parent = false;
                opt->no_ignore_parent_set = true;
                continue;
            }
            v = long_value(arg, "--no-ignore-global", &m);
            if (m) {
                opt->ignore_global = false;
                opt->no_ignore_global_set = true;
                continue;
            }
            v = long_value(arg, "--ignore-file", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--ignore-file' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--ignore-file", &err);
                if (!err)
                    strvec_push(&opt->ignore_files, v);
                continue;
            }
            v = long_value(arg, "--unrestricted", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--unrestricted' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->unrestricted_count++;
                if (opt->unrestricted_count >= 1)
                    opt->no_ignore = true;
                if (opt->unrestricted_count >= 2)
                    opt->hidden = true;
                if (opt->unrestricted_count >= 3)
                    opt->binary_search = true;
                continue;
            }
            v = long_value(arg, "--glob", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--glob' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--glob", &err);
                if (!err && !add_glob_filter(opt, v, false, false)) {
                    fprintf(stderr, "mtgrep: invalid glob '%s'\n", v);
                    err = true;
                }
                continue;
            }
            v = long_value(arg, "--iglob", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--iglob' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--iglob", &err);
                if (!err && !add_glob_filter(opt, v, true, false)) {
                    fprintf(stderr, "mtgrep: invalid glob '%s'\n", v);
                    err = true;
                }
                continue;
            }
            v = long_value(arg, "--glob-not", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--glob-not' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--glob-not", &err);
                if (!err && !add_glob_filter(opt, v, false, true)) {
                    fprintf(stderr, "mtgrep: invalid glob '%s'\n", v);
                    err = true;
                }
                continue;
            }
            v = long_value(arg, "--max-depth", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--max-depth' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--max-depth", &err);
                uint64_t nv;
                if (!err && (!parse_u64_str(v, &nv) || nv > UINT32_MAX)) {
                    fprintf(stderr, "mtgrep: invalid --max-depth '%s'\n", v);
                    err = true;
                } else if (!err) {
                    opt->max_depth = (uint32_t)nv;
                    opt->max_depth_set = true;
                }
                continue;
            }
            v = long_value(arg, "--max-filesize", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--max-filesize' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--max-filesize", &err);
                uint64_t nv;
                if (!err && !parse_size(v, &nv)) {
                    fprintf(stderr, "mtgrep: invalid --max-filesize '%s'\n", v);
                    err = true;
                } else if (!err) {
                    opt->max_filesize = nv;
                    opt->max_filesize_set = true;
                }
                continue;
            }
            v = long_value(arg, "--one-file-system", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--one-file-system' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->one_file_system = true;
                continue;
            }
            v = long_value(arg, "--type", &m);
            if (m) {
                ensure_types(opt, &types_ready);
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--type' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--type", &err);
                if (!err)
                    strvec_push(&opt->type_includes, v);
                continue;
            }
            v = long_value(arg, "--type-not", &m);
            if (m) {
                ensure_types(opt, &types_ready);
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--type-not' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--type-not", &err);
                if (!err)
                    strvec_push(&opt->type_excludes, v);
                continue;
            }
            v = long_value(arg, "--type-add", &m);
            if (m) {
                ensure_types(opt, &types_ready);
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--type-add' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--type-add", &err);
                if (!err) {
                    if (!strchr(v, ':')) {
                        fprintf(stderr, "mtgrep: invalid --type-add '%s'\n", v);
                        err = true;
                    } else {
                        type_add_spec(&opt->types, v);
                    }
                }
                continue;
            }
            v = long_value(arg, "--type-clear", &m);
            if (m) {
                ensure_types(opt, &types_ready);
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--type-clear' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--type-clear", &err);
                if (!err) {
                    struct type_def *td = type_find_mut(&opt->types, v);
                    if (!td) {
                        fprintf(stderr, "mtgrep: unknown file type '%s'\n", v);
                        err = true;
                    } else {
                        for (size_t j = 0; j < td->n; j++)
                            free(td->globs[j]);
                        td->n = 0;
                        td->cleared = true;
                    }
                }
                continue;
            }
            v = long_value(arg, "--type-list", &m);
            if (m) {
                ensure_types(opt, &types_ready);
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--type-list' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->type_list_only = true;
                continue;
            }
            v = long_value(arg, "--max-columns", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--max-columns' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--max-columns", &err);
                uint64_t nv;
                if (!err && !parse_u64_str(v, &nv)) {
                    fprintf(stderr, "mtgrep: invalid --max-columns '%s'\n", v);
                    err = true;
                } else if (!err) {
                    opt->max_columns = nv;
                }
                continue;
            }
            v = long_value(arg, "--max-columns-preview", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--max-columns-preview' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->max_columns_preview = true;
                continue;
            }
            v = long_value(arg, "--color", &m);
            if (!m)
                v = long_value(arg, "--colour", &m);
            if (m) {
                if (!v) {
                    opt->color = opt->mode == MT_MODE_GREP ? MT_COLOR_AUTO
                                                           : MT_COLOR_ALWAYS;
                    opt->color_set = true;
                } else if (strcmp(v, "always") == 0) {
                    opt->color = MT_COLOR_ALWAYS;
                    opt->color_set = true;
                } else if (strcmp(v, "never") == 0) {
                    opt->color = MT_COLOR_NEVER;
                    opt->color_set = true;
                } else if (strcmp(v, "auto") == 0) {
                    opt->color = MT_COLOR_AUTO;
                    opt->color_set = true;
                } else if (opt->mode == MT_MODE_GREP) {
                    fputs(mtgrep_help_text(MT_MODE_GREP), stdout);
                    strvec_free(&positional);
                    strvec_free(&in_paths);
                    free(pos_order);
                    free(in_order);
                    return 1;
                } else {
                    fprintf(stderr, "mtgrep: invalid --color value '%s'\n", v);
                    err = true;
                }
                continue;
            }
            v = long_value(arg, "--pretty", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--pretty' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->color = MT_COLOR_ALWAYS;
                opt->color_set = true;
                opt->heading = true;
                opt->heading_set = true;
                opt->line_number = true;
                opt->line_number_set = true;
                continue;
            }
            v = long_value(arg, "--include-zero", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--include-zero' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->include_zero = true;
                continue;
            }
            v = long_value(arg, "--passthru", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--passthru' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->passthru = true;
                continue;
            }
            v = long_value(arg, "--heading", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--heading' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->heading = true;
                opt->heading_set = true;
                continue;
            }
            v = long_value(arg, "--no-heading", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--no-heading' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->heading = false;
                opt->heading_set = true;
                continue;
            }
            v = long_value(arg, "--crlf", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--crlf' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->crlf = true;
                continue;
            }
            v = long_value(arg, "--context-separator", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--context-separator' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--context-separator", &err);
                if (!err) {
                    free(opt->context_separator);
                    opt->context_separator = xstrdup(v);
                }
                continue;
            }
            v = long_value(arg, "--field-match-separator", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--field-match-separator' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--field-match-separator", &err);
                if (!err) {
                    free(opt->field_match_separator);
                    opt->field_match_separator = xstrdup(v);
                }
                continue;
            }
            v = long_value(arg, "--path-separator", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--path-separator' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--path-separator", &err);
                if (!err) {
                    if (strlen(v) != 1) {
                        fprintf(stderr, "mtgrep: --path-separator must be a single byte\n");
                        err = true;
                    } else {
                        free(opt->path_separator);
                        opt->path_separator = xstrdup(v);
                    }
                }
                continue;
            }
            v = long_value(arg, "--block-buffered", &m);
            if (m) {
                opt->block_buffered = true;
                continue;
            }
            v = long_value(arg, "--line-buffered", &m);
            if (m) {
                opt->line_buffered = true;
                continue;
            }
            v = long_value(arg, "--ignore-file-case-insensitive", &m);
            if (m) {
                opt->ignore_file_case_insensitive = true;
                continue;
            }
            v = long_value(arg, "--glob-case-insensitive", &m);
            if (m) {
                opt->glob_case_insensitive = true;
                set_all_glob_ci(opt, true);
                continue;
            }
            v = long_value(arg, "--replace", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--replace' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--replace", &err);
                if (!err) {
                    free(opt->replace);
                    opt->replace = xstrdup(v);
                    opt->replace_set = true;
                }
                continue;
            }
            v = long_value(arg, "--mmap", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: unrecognized option '%s'\n", arg);
                    grep_usage_error();
                    err = true;
                    continue;
                }
                opt->mmap_force = true;
                opt->mmap_disable = false;
                continue;
            }
            v = long_value(arg, "--no-mmap", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: unrecognized option '%s'\n", arg);
                    grep_usage_error();
                    err = true;
                    continue;
                }
                opt->mmap_disable = true;
                opt->mmap_force = false;
                continue;
            }
            v = long_value(arg, "--stats", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--stats' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->stats_requested = true;
                continue;
            }
            v = long_value(arg, "--debug", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--debug' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->debug = true;
                continue;
            }
            v = long_value(arg, "--trace", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--trace' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->trace = true;
                continue;
            }
            v = long_value(arg, "--engine", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--engine' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--engine", &err);
                if (!err) {
                    if (strcmp(v, "default") == 0 || strcmp(v, "auto") == 0) {
                        /* default behavior */
                    } else if (strcmp(v, "pcre2") == 0) {
                        opt->pcre2 = true;
                    } else {
                        fprintf(stderr, "mtgrep: error parsing flag --engine: unrecognized regex engine '%s'\n", v);
                        err = true;
                    }
                }
                continue;
            }
            v = long_value(arg, "--auto-hybrid-regex", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--auto-hybrid-regex' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->auto_hybrid_regex = true;
                continue;
            }
            v = long_value(arg, "--sort", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--sort' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--sort", &err);
                if (!err && !parse_sort_mode(v, &opt->sort_mode)) {
                    fprintf(stderr, "mtgrep: invalid sort mode '%s'\n", v);
                    err = true;
                } else if (!err) {
                    opt->sort_reverse = false;
                }
                continue;
            }
            v = long_value(arg, "--sortr", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--sortr' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--sortr", &err);
                if (!err && !parse_sort_mode(v, &opt->sort_mode)) {
                    fprintf(stderr, "mtgrep: invalid sort mode '%s'\n", v);
                    err = true;
                } else if (!err) {
                    opt->sort_reverse = true;
                }
                continue;
            }
            v = long_value(arg, "--sort-files", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--sort-files' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->sort_mode = MT_SORT_PATH;
                opt->sort_reverse = false;
                continue;
            }
            v = long_value(arg, "--hyperlink-format", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--hyperlink-format' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--hyperlink-format", &err);
                if (!err) {
                    free(opt->hyperlink_format);
                    opt->hyperlink_format = xstrdup(v);
                }
                continue;
            }
            v = long_value(arg, "--null-data", &m);
            if (m) {
                opt->null_data = true;
                if (opt->mode == MT_MODE_RIPGREP) {
                    opt->text = true;
                    opt->binary = MT_BIN_TEXT;
                }
                continue;
            }
            v = long_value(arg, "--include", &m);
            if (m) {
                if (opt->mode != MT_MODE_GREP) {
                    fprintf(stderr, "mtgrep: option '--include' is only supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--include", &err);
                if (!err)
                    add_grep_glob(&opt->grep_includes, v);
                continue;
            }
            v = long_value(arg, "--exclude", &m);
            if (m) {
                if (opt->mode != MT_MODE_GREP) {
                    fprintf(stderr, "mtgrep: option '--exclude' is only supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--exclude", &err);
                if (!err)
                    add_grep_glob(&opt->grep_excludes, v);
                continue;
            }
            v = long_value(arg, "--exclude-dir", &m);
            if (m) {
                if (opt->mode != MT_MODE_GREP) {
                    fprintf(stderr, "mtgrep: option '--exclude-dir' is only supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--exclude-dir", &err);
                if (!err)
                    add_grep_glob(&opt->grep_dir_excludes, v);
                continue;
            }
            v = long_value(arg, "--exclude-from", &m);
            if (m) {
                if (opt->mode != MT_MODE_GREP) {
                    fprintf(stderr, "mtgrep: option '--exclude-from' is only supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--exclude-from", &err);
                if (!err && !load_exclude_file(opt, v))
                    err = true;
                continue;
            }
            v = long_value(arg, "--initial-tab", &m);
            if (m) {
                if (opt->mode != MT_MODE_GREP) {
                    fprintf(stderr, "mtgrep: option '--initial-tab' is only supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->initial_tab = true;
                continue;
            }
            v = long_value(arg, "--pre", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--pre' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--pre", &err);
                if (!err) {
                    free(opt->pre_command);
                    opt->pre_command = xstrdup(v);
                }
                continue;
            }
            v = long_value(arg, "--pre-glob", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--pre-glob' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--pre-glob", &err);
                if (!err)
                    add_grep_glob(&opt->pre_globs, v);
                continue;
            }
            v = long_value(arg, "--search-zip", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--search-zip' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->search_zip = true;
                continue;
            }
            v = long_value(arg, "--encoding", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--encoding' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--encoding", &err);
                if (!err) {
                    free(opt->encoding);
                    opt->encoding = xstrdup(v);
                }
                continue;
            }
            v = long_value(arg, "--multiline", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--multiline' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->multiline = true;
                continue;
            }
            v = long_value(arg, "--multiline-dotall", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--multiline-dotall' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->multiline = true;
                opt->multiline_dotall = true;
                continue;
            }
            v = long_value(arg, "--json", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--json' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->json_output = true;
                continue;
            }
            v = long_value(arg, "--field-context-separator", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--field-context-separator' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--field-context-separator", &err);
                if (!err) {
                    free(opt->field_context_separator);
                    opt->field_context_separator = xstrdup(v);
                }
                continue;
            }
            v = long_value(arg, "--trim", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--trim' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->trim = true;
                continue;
            }
            v = long_value(arg, "--vimgrep", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--vimgrep' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->vimgrep = true;
                continue;
            }
            v = long_value(arg, "--no-ignore-vcs", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--no-ignore-vcs' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->ignore_vcs = false;
                continue;
            }
            v = long_value(arg, "--no-ignore-dot", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--no-ignore-dot' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->ignore_dot = false;
                continue;
            }
            v = long_value(arg, "--no-ignore-exclude", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--no-ignore-exclude' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->ignore_exclude = false;
                continue;
            }
            v = long_value(arg, "--group-separator", &m);
            if (m) {
                if (opt->mode != MT_MODE_GREP) {
                    fprintf(stderr, "mtgrep: option '--group-separator' is only supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--group-separator", &err);
                if (!err) {
                    free(opt->context_separator);
                    opt->context_separator = xstrdup(v);
                }
                continue;
            }
            v = long_value(arg, "--no-group-separator", &m);
            if (m) {
                if (opt->mode != MT_MODE_GREP) {
                    fprintf(stderr, "mtgrep: option '--no-group-separator' is only supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->no_context_separator = true;
                continue;
            }
            v = long_value(arg, "--in", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--in' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--in", &err);
                size_t before = in_paths.n;
                if (!err && !load_paths_file(&in_paths, v, false))
                    err = true;
                for (size_t k = before; k < in_paths.n; k++) {
                    if (k == in_cap) {
                        in_cap = in_cap ? in_cap * 2 : 16;
                        in_order = xreallocarray(in_order, in_cap, sizeof(size_t));
                    }
                    in_order[k] = (size_t)i;
                }
                continue;
            }
            v = long_value(arg, "--in0", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--in0' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--in0", &err);
                size_t before = in_paths.n;
                if (!err && !load_paths_file(&in_paths, v, true))
                    err = true;
                for (size_t k = before; k < in_paths.n; k++) {
                    if (k == in_cap) {
                        in_cap = in_cap ? in_cap * 2 : 16;
                        in_order = xreallocarray(in_order, in_cap, sizeof(size_t));
                    }
                    in_order[k] = (size_t)i;
                }
                continue;
            }
            v = long_value(arg, "--no-context-separator", &m);
            if (m) {
                opt->no_context_separator = true;
                continue;
            }
            v = long_value(arg, "--no-ignore-files", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--no-ignore-files' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->ignore_files_enabled = false;
                continue;
            }
            v = long_value(arg, "--no-ignore-messages", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--no-ignore-messages' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                continue;
            }
            v = long_value(arg, "--no-pcre2-unicode", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--no-pcre2-unicode' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->unicode = false;
                continue;
            }
            v = long_value(arg, "--no-pre", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--no-pre' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                free(opt->pre_command);
                opt->pre_command = NULL;
                continue;
            }
            v = long_value(arg, "--pcre2-version", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--pcre2-version' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->pcre2_version_print = true;
                continue;
            }
            v = long_value(arg, "--max-bytes", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--max-bytes' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--max-bytes", &err);
                uint64_t nv;
                if (!err && !parse_size(v, &nv)) {
                    fprintf(stderr, "mtgrep: invalid --max-bytes '%s'\n", v);
                    err = true;
                } else if (!err) {
                    opt->max_bytes_set = true;
                    opt->max_bytes = nv;
                }
                continue;
            }
            v = long_value(arg, "--stop-on-nonmatch", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--stop-on-nonmatch' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->stop_on_nonmatch = true;
                opt->multiline = false;
                continue;
            }
            v = long_value(arg, "--no-config", &m);
            if (m) {
                continue;
            }
            v = long_value(arg, "--regex-size-limit", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--regex-size-limit' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--regex-size-limit", &err);
                uint64_t nv;
                if (!err && !parse_size(v, &nv)) {
                    fprintf(stderr, "mtgrep: invalid --regex-size-limit '%s'\n", v);
                    err = true;
                }
                continue;
            }
            v = long_value(arg, "--dfa-size-limit", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--dfa-size-limit' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--dfa-size-limit", &err);
                uint64_t nv;
                if (!err && !parse_size(v, &nv)) {
                    fprintf(stderr, "mtgrep: invalid --dfa-size-limit '%s'\n", v);
                    err = true;
                }
                continue;
            }
            v = long_value(arg, "--hostname-bin", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--hostname-bin' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--hostname-bin", &err);
                if (!err) {
                    free(opt->hostname_bin);
                    opt->hostname_bin = xstrdup(v);
                }
                continue;
            }
            v = long_value(arg, "--colors", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--colors' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--colors", &err);
                if (!err) {
                    const char *cspec = v;
                    const char *c1 = strchr(cspec, ':');
                    const char *valid_fmt =
                        "Valid format is '(path|line|column|match|highlight):(fg|bg|style):(value)'.";
                    bool ok = true;
                    if (!c1) {
                        fprintf(stderr, "mtgrep: error parsing flag --colors: invalid color spec format: '%s'. %s\n",
                                cspec, valid_fmt);
                        ok = false;
                    } else {
                        size_t tl = (size_t)(c1 - cspec);
                        static const char *types[] = {"path", "line", "column",
                                                      "match", "highlight"};
                        int ti = -1;
                        for (int t = 0; t < 5; t++)
                            if (strlen(types[t]) == tl &&
                                strncasecmp(cspec, types[t], tl) == 0)
                                ti = t;
                        if (ti < 0) {
                            fprintf(stderr, "mtgrep: error parsing flag --colors: unrecognized output type '%.*s'. Choose from: path, line, column, match, highlight.\n",
                                    (int)tl, cspec);
                            ok = false;
                        } else if (strcmp(c1 + 1, "none") != 0 &&
                                   strncmp(c1 + 1, "none:", 5) != 0) {
                            const char *c2 = strchr(c1 + 1, ':');
                            if (!c2 || strchr(c2 + 1, ':') != NULL) {
                                fprintf(stderr, "mtgrep: error parsing flag --colors: invalid color spec format: '%s'. %s\n",
                                        cspec, valid_fmt);
                                ok = false;
                            } else {
                                size_t al = (size_t)(c2 - (c1 + 1));
                                const char *val = c2 + 1;
                                if (al == 2 &&
                                    (strncasecmp(c1 + 1, "fg", 2) == 0 ||
                                     strncasecmp(c1 + 1, "bg", 2) == 0)) {
                                    bool ansi256_err = false;
                                    if (!color_spec_value_valid(val, &ansi256_err)) {
                                        if (ansi256_err)
                                            fprintf(stderr, "mtgrep: error parsing flag --colors: unrecognized ansi256 color number, should be '[0-255]' (or a hex number), but is '%s'\n", val);
                                        else
                                            fprintf(stderr, "mtgrep: error parsing flag --colors: unrecognized color name '%s'. Choose from: black, blue, green, red, cyan, magenta, yellow, white\n", val);
                                        ok = false;
                                    }
                                } else if (al == 5 && strncasecmp(c1 + 1, "style", 5) == 0) {
                                    static const char *styles[] = {"nobold", "bold", "nointense",
                                        "intense", "nounderline", "underline", "noitalic", "italic"};
                                    bool found = false;
                                    for (int k = 0; k < 8; k++)
                                        if (strcasecmp(val, styles[k]) == 0)
                                            found = true;
                                    if (!found) {
                                        fprintf(stderr, "mtgrep: error parsing flag --colors: unrecognized style attribute '%s'. Choose from: nobold, bold, nointense, intense, nounderline, underline, noitalic, italic.\n", val);
                                        ok = false;
                                    }
                                } else {
                                    fprintf(stderr, "mtgrep: error parsing flag --colors: unrecognized spec type '%.*s'. Choose from: fg, bg, style, none.\n",
                                            (int)al, c1 + 1);
                                    ok = false;
                                }
                            }
                        }
                    }
                    if (!ok) {
                        err = true;
                        continue;
                    }
                    strvec_push(&opt->color_specs, v);
                }
                continue;
            }
            v = long_value(arg, "--no-multiline", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--no-multiline' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->multiline = false;
                continue;
            }
            v = long_value(arg, "--no-crlf", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--no-crlf' is not supported in grep mode\n");
                    err = true;
                    continue;
                }
                opt->crlf = false;
                continue;
            }
            v = long_value(arg, "--label", &m);
            if (m) {
                if (opt->mode != MT_MODE_GREP) {
                    fprintf(stderr, "mtgrep: option '--label' is only supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--label", &err);
                if (!err) {
                    free(opt->label);
                    opt->label = xstrdup(v);
                }
                continue;
            }
            v = long_value(arg, "--directories", &m);
            if (m) {
                if (opt->mode != MT_MODE_GREP) {
                    fprintf(stderr, "mtgrep: option '--directories' is only supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--directories", &err);
                if (!err) {
                    if (strcmp(v, "recurse") == 0) {
                        opt->recursive = true;
                        opt->grep_dirs_skip = false;
                    } else if (strcmp(v, "skip") == 0) {
                        opt->grep_dirs_skip = true;
                        opt->recursive = false;
                    } else if (strcmp(v, "read") == 0) {
                        opt->grep_dirs_skip = false;
                        opt->recursive = false;
                    } else {
                        fprintf(stderr,
                                "mtgrep: invalid argument '%s' for '--directories'\n"
                                "Valid arguments are:\n"
                                "  - 'read'\n"
                                "  - 'recurse'\n"
                                "  - 'skip'\n",
                                v);
                        grep_usage_error();
                        err_rc = 3;
                        err = true;
                    }
                }
                continue;
            }
            v = long_value(arg, "--devices", &m);
            if (m) {
                if (opt->mode != MT_MODE_GREP) {
                    fprintf(stderr, "mtgrep: option '--devices' is only supported in grep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--devices", &err);
                if (!err) {
                    int da;
                    if (!parse_devices_action(v, &da)) {
                        fprintf(stderr, "mtgrep: unknown devices method\n");
                        err = true;
                    } else {
                        opt->devices_action = da;
                    }
                }
                continue;
            }
            v = long_value(arg, "--generate", &m);
            if (m) {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: option '--generate' is only supported in ripgrep mode\n");
                    err = true;
                    continue;
                }
                v = take_val(v, &i, argc, argv, "--generate", &err);
                if (!err) {
                    if (strcmp(v, "man") != 0 &&
                        strcmp(v, "complete-bash") != 0 &&
                        strcmp(v, "complete-zsh") != 0 &&
                        strcmp(v, "complete-fish") != 0) {
                        fprintf(stderr, "mtgrep: unsupported --generate kind '%s'\n", v);
                        err = true;
                    } else {
                        free(opt->generate_kind);
                        opt->generate_kind = xstrdup(v);
                    }
                }
                continue;
            }
            /* recognized but unimplemented options */
            static const char *unimpl[] = { NULL };
            bool is_unimpl = false;
            for (int k = 0; unimpl[k]; k++) {
                size_t nl = strlen(unimpl[k]);
                if (strncmp(arg, unimpl[k], nl) == 0 &&
                    (arg[nl] == '\0' || arg[nl] == '=')) {
                    fprintf(stderr, "mtgrep: option '%s' is not supported yet (see TODO.md)\n",
                            unimpl[k]);
                    is_unimpl = true;
                    break;
                }
            }
            if (is_unimpl) {
                err = true;
                continue;
            }
            fprintf(stderr, "mtgrep: unrecognized option '%s'\n", arg);
            if (opt->mode == MT_MODE_GREP)
                grep_usage_error();
            err = true;
            continue;
        }

        /* short options */
        const char *short_start = a + 1;
        if (opt->mode == MT_MODE_GREP && isdigit((unsigned char)*short_start)) {
            const char *dig = short_start;
            uint64_t nv = 0;
            bool sat = false;
            while (*dig >= '0' && *dig <= '9') {
                uint64_t d = (uint64_t)(*dig - '0');
                if (!sat) {
                    if (nv > (UINT64_MAX - d) / 10) {
                        nv = UINT64_MAX;
                        sat = true;
                    } else {
                        nv = nv * 10 + d;
                    }
                }
                dig++;
            }
            opt->before_ctx = opt->after_ctx = nv;
            opt->context_requested = true;
            short_start = dig;
            if (!*short_start)
                continue;
        }
        for (const char *p = short_start; *p && !err; p++) {
            char c = *p;
            if (opt->mode == MT_MODE_GREP && isdigit((unsigned char)c)) {
                const char *dig = p;
                uint64_t nv = 0;
                bool sat = false;
                while (*dig >= '0' && *dig <= '9') {
                    uint64_t d = (uint64_t)(*dig - '0');
                    if (!sat) {
                        if (nv > (UINT64_MAX - d) / 10) {
                            nv = UINT64_MAX;
                            sat = true;
                        } else {
                            nv = nv * 10 + d;
                        }
                    }
                    dig++;
                }
                opt->before_ctx = opt->after_ctx = nv;
                opt->context_requested = true;
                p = dig - 1;
                continue;
            }
            const char *val = NULL;
            bool needs_val = false;
            switch (c) {
            case 'e':
            case 'f':
            case 'm':
            case 'A':
            case 'B':
            case 'C':
            case 'j':
            case 'd':
                needs_val = true;
                break;
            case 'D':
                if (opt->mode == MT_MODE_GREP)
                    needs_val = true;
                break;
            case 'g':
                if (opt->mode == MT_MODE_RIPGREP)
                    needs_val = true;
                break;
            case 'r':
                if (opt->mode == MT_MODE_RIPGREP)
                    needs_val = true;
                break;
            case 'E':
                if (opt->mode == MT_MODE_RIPGREP)
                    needs_val = true;
                break;
            case 'G':
            case 't':
            case 'T':
            case 'M':
                if (opt->mode == MT_MODE_RIPGREP)
                    needs_val = true;
                break;
            default:
                break;
            }
            if (needs_val) {
                if (p[1]) {
                    val = p + 1;
                    p += strlen(p + 1);
                } else if (i + 1 < argc) {
                    val = argv[++i];
                    p += strlen(p) - 1;
                } else {
                    if (opt->mode == MT_MODE_GREP) {
                        fprintf(stderr, "mtgrep: option requires an argument -- '%c'\n", c);
                        grep_usage_error();
                    } else {
                        fprintf(stderr, "mtgrep: option '-%c' requires an argument\n", c);
                    }
                    err = true;
                    break;
                }
            }
            switch (c) {
            case 'h':
                if (opt->mode == MT_MODE_GREP) {
                    opt->no_filename = true;
                    opt->with_filename = false;
                } else {
                    fputs(mtgrep_help_text(opt->mode), stdout);
                    strvec_free(&positional);
                    strvec_free(&in_paths);
                    free(pos_order); free(in_order);
                    return 1;
                }
                break;
            case 'V':
                print_version_output(opt->mode);
                strvec_free(&positional);
                strvec_free(&in_paths);
                free(pos_order); free(in_order);
                return 1;
            case 'e':
                strvec_push(&opt->patterns, val);
                opt->patterns_specified = true;
                break;
            case 'f':
                if (!load_pattern_file(opt, val))
                    err = true;
                break;
            case 'F':
                opt->fixed_strings = true;
                break;
            case 'i':
                opt->ignore_case = true;
                opt->case_sensitive = false;
                break;
            case 's':
                if (opt->mode == MT_MODE_GREP)
                    opt->no_messages = true;
                else {
                    opt->case_sensitive = true;
                    opt->ignore_case = false;
                    opt->smart_case = false;
                }
                break;
            case 'S':
                if (opt->mode == MT_MODE_GREP) {
                    fprintf(stderr, "mtgrep: option '-S' is not supported in grep mode\n");
                    err = true;
                } else {
                    opt->smart_case = true;
                    opt->case_sensitive = false;
                    opt->ignore_case = false;
                }
                break;
            case 'v':
                opt->invert_match = true;
                break;
            case 'w':
                opt->word_regexp = true;
                break;
            case 'x':
                opt->line_regexp = true;
                break;
            case 'E':
                if (opt->mode == MT_MODE_GREP) {
                    opt->syntax = MT_SYN_ERE;
                } else if (!err) {
                    free(opt->encoding);
                    opt->encoding = xstrdup(val);
                }
                break;
            case 'G':
                if (opt->mode == MT_MODE_GREP) {
                    opt->syntax = MT_SYN_BRE;
                } else if (!err && !add_glob_filter(opt, val, false, true)) {
                    fprintf(stderr, "mtgrep: invalid glob '%s'\n", val);
                    err = true;
                }
                break;
            case 'P':
                opt->pcre2 = true;
                opt->syntax = MT_SYN_PCRE;
                break;
            case 'n':
                opt->line_number = true;
                opt->line_number_set = true;
                break;
            case 'N':
                if (opt->mode == MT_MODE_RIPGREP) {
                    opt->line_number = false;
                    opt->line_number_set = true;
                } else {
                    fprintf(stderr, "mtgrep: unrecognized option '-N'\n");
                    err = true;
                }
                break;
            case 'b':
                opt->byte_offset = true;
                break;
            case 'o':
                opt->only_matching = true;
                break;
            case 'c':
                opt->count_only = true;
                break;
            case 'l':
                opt->files_with_matches = true;
                break;
            case 'L':
                if (opt->mode == MT_MODE_GREP)
                    opt->files_without_match = true;
                else
                    opt->follow = true;
                break;
            case 'q':
                opt->quiet = true;
                break;
            case 'm': {
                uint64_t nv;
                bool unlimited = false;
                if (opt->mode == MT_MODE_GREP) {
                    if (!parse_grep_max_count(val, &nv, &unlimited)) {
                        fprintf(stderr, "mtgrep: invalid max count\n");
                        err = true;
                    } else if (unlimited) {
                        opt->max_count_set = false;
                        opt->max_count = 0;
                    } else {
                        opt->max_count_set = true;
                        opt->max_count = nv;
                    }
                } else if (!parse_u64_str(val, &nv)) {
                    fprintf(stderr, "mtgrep: invalid max-count '%s'\n", val);
                    err = true;
                } else {
                    opt->max_count_set = true;
                    opt->max_count = nv;
                }
                break;
            }
            case 'A': {
                uint64_t nv;
                bool ok = opt->mode == MT_MODE_GREP
                              ? parse_u64_saturate(val, &nv)
                              : parse_u64_str(val, &nv);
                if (!ok) {
                    if (opt->mode == MT_MODE_GREP)
                        fprintf(stderr, "mtgrep: %s: invalid context length argument\n", val);
                    else
                        fprintf(stderr, "mtgrep: invalid context '%s'\n", val);
                    err = true;
                } else {
                    opt->after_ctx = nv;
                    opt->context_requested = true;
                }
                break;
            }
            case 'B': {
                uint64_t nv;
                bool ok = opt->mode == MT_MODE_GREP
                              ? parse_u64_saturate(val, &nv)
                              : parse_u64_str(val, &nv);
                if (!ok) {
                    if (opt->mode == MT_MODE_GREP)
                        fprintf(stderr, "mtgrep: %s: invalid context length argument\n", val);
                    else
                        fprintf(stderr, "mtgrep: invalid context '%s'\n", val);
                    err = true;
                } else {
                    opt->before_ctx = nv;
                    opt->context_requested = true;
                }
                break;
            }
            case 'C': {
                uint64_t nv;
                bool ok = opt->mode == MT_MODE_GREP
                              ? parse_u64_saturate(val, &nv)
                              : parse_u64_str(val, &nv);
                if (!ok) {
                    if (opt->mode == MT_MODE_GREP)
                        fprintf(stderr, "mtgrep: %s: invalid context length argument\n", val);
                    else
                        fprintf(stderr, "mtgrep: invalid context '%s'\n", val);
                    err = true;
                } else {
                    opt->before_ctx = opt->after_ctx = nv;
                    opt->context_requested = true;
                }
                break;
            }
            case 'j': {
                uint64_t nv;
                if (!parse_u64_str(val, &nv) || nv > INT_MAX) {
                    fprintf(stderr, "mtgrep: invalid threads '%s'\n", val);
                    err = true;
                } else
                    opt->threads = (int)nv;
                break;
            }
            case 'H':
                opt->with_filename = true;
                opt->no_filename = false;
                break;
            case 'I':
                if (opt->mode == MT_MODE_GREP) {
                    opt->binary = MT_BIN_SKIP;
                } else {
                    opt->no_filename = true;
                    opt->with_filename = false;
                }
                break;
            case 'a':
                opt->text = true;
                opt->binary = MT_BIN_TEXT;
                break;
            case 'Z':
                if (opt->mode == MT_MODE_GREP)
                    opt->null_sep = true;
                else {
                    fprintf(stderr, "mtgrep: unrecognized option '-Z'\n");
                    err = true;
                }
                break;
            case '0':
                if (opt->mode == MT_MODE_RIPGREP)
                    opt->null_sep = true;
                else {
                    fprintf(stderr, "mtgrep: unrecognized option '-0'\n");
                    err = true;
                }
                break;
            case 'D':
                if (opt->mode != MT_MODE_GREP) {
                    fprintf(stderr, "mtgrep: unrecognized option '-D'\n");
                    err = true;
                    break;
                }
                {
                    int da;
                    if (!parse_devices_action(val ? val : "", &da)) {
                        fprintf(stderr, "mtgrep: unknown devices method\n");
                        err = true;
                    } else {
                        opt->devices_action = da;
                    }
                }
                break;
            case 'r':
                if (opt->mode == MT_MODE_GREP) {
                    opt->recursive = true;
                } else if (!err) {
                    free(opt->replace);
                    opt->replace = xstrdup(val);
                    opt->replace_set = true;
                }
                break;
            case 'R':
                if (opt->mode == MT_MODE_GREP) {
                    opt->recursive = true;
                    opt->follow = true;
                } else {
                    fprintf(stderr, "mtgrep: unrecognized option '-R'\n");
                    err = true;
                }
                break;
            case 'z':
                if (opt->mode == MT_MODE_GREP)
                    opt->null_data = true;
                else
                    opt->search_zip = true;
                break;
            case 'U':
                if (opt->mode == MT_MODE_RIPGREP) {
                    opt->multiline = true;
                }
                /* GNU grep -U/--binary: accepted no-op on POSIX */
                break;
            case 'y':
                if (opt->mode == MT_MODE_GREP) {
                    opt->ignore_case = true;
                    opt->case_sensitive = false;
                } else {
                    fprintf(stderr, "mtgrep: invalid option -- 'y'\n");
                    err = true;
                }
                break;
            case 'u':
                if (opt->mode == MT_MODE_GREP) {
                    /* GNU grep 3.12: removed obsolete option; usage(2) without message. */
                    grep_usage_error();
                    err = true;
                } else {
                    opt->unrestricted_count++;
                    if (opt->unrestricted_count >= 1)
                        opt->no_ignore = true;
                    if (opt->unrestricted_count >= 2)
                        opt->hidden = true;
                    if (opt->unrestricted_count >= 3)
                        opt->binary_search = true;
                }
                break;
            case 'g':
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: unrecognized option '-g'\n");
                    err = true;
                } else if (!err && !add_glob_filter(opt, val, false, false)) {
                    fprintf(stderr, "mtgrep: invalid glob '%s'\n", val);
                    err = true;
                }
                break;
            case 't':
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: unrecognized option '-t'\n");
                    err = true;
                } else if (!err) {
                    ensure_types(opt, &types_ready);
                    strvec_push(&opt->type_includes, val);
                }
                break;
            case 'T':
                if (opt->mode == MT_MODE_GREP) {
                    opt->initial_tab = true;
                } else if (!err) {
                    ensure_types(opt, &types_ready);
                    strvec_push(&opt->type_excludes, val);
                }
                break;
            case 'd':
                if (opt->mode == MT_MODE_GREP) {
                    if (strcmp(val, "recurse") == 0) {
                        opt->recursive = true;
                        opt->grep_dirs_skip = false;
                    } else if (strcmp(val, "skip") == 0) {
                        opt->grep_dirs_skip = true;
                        opt->recursive = false;
                    } else if (strcmp(val, "read") == 0) {
                        opt->grep_dirs_skip = false;
                        opt->recursive = false;
                    } else {
                        fprintf(stderr,
                                "mtgrep: invalid argument '%s' for '--directories'\n"
                                "Valid arguments are:\n"
                                "  - 'read'\n"
                                "  - 'recurse'\n"
                                "  - 'skip'\n",
                                val);
                        grep_usage_error();
                        err_rc = 3;
                        err = true;
                    }
                } else {
                    uint64_t nv;
                    if (!parse_u64_str(val, &nv) || nv > UINT32_MAX) {
                        fprintf(stderr, "mtgrep: invalid max-depth '%s'\n", val);
                        err = true;
                    } else {
                        opt->max_depth = (uint32_t)nv;
                        opt->max_depth_set = true;
                    }
                }
                break;
            case 'M': {
                if (opt->mode != MT_MODE_RIPGREP) {
                    fprintf(stderr, "mtgrep: unrecognized option '-M'\n");
                    err = true;
                    break;
                }
                uint64_t nv;
                if (!parse_u64_str(val, &nv)) {
                    fprintf(stderr, "mtgrep: invalid max-columns '%s'\n", val);
                    err = true;
                } else
                    opt->max_columns = nv;
                break;
            }
            case 'p':
                if (opt->mode == MT_MODE_RIPGREP) {
                    opt->color = MT_COLOR_ALWAYS;
                    opt->color_set = true;
                    opt->heading = true;
                    opt->heading_set = true;
                    opt->line_number = true;
                    opt->line_number_set = true;
                } else {
                    fprintf(stderr, "mtgrep: unrecognized option '-p'\n");
                    err = true;
                }
                break;
            default:
                if (opt->mode == MT_MODE_GREP) {
                    fprintf(stderr, "mtgrep: invalid option -- '%c'\n", c);
                    grep_usage_error();
                } else {
                    fprintf(stderr, "mtgrep: unrecognized option '-%c'\n", c);
                }
                err = true;
                break;
            }
        }
    }

    if (!err) {
        /* positional arguments: pattern (unless -e/-f/--files) then paths */
        size_t pos_start = 0;
        if (!opt->patterns_specified && !opt->files_mode &&
            !opt->type_list_only && !opt->pcre2_version_print &&
            !opt->generate_kind) {
            if (positional.n == 0) {
                if (opt->mode == MT_MODE_GREP)
                    grep_usage_error();
                else
                    fprintf(stderr, "mtgrep: missing pattern\n");
                err = true;
            } else {
                strvec_push(&opt->patterns, positional.v[0]);
                opt->patterns_specified = true;
                pos_start = 1;
            }
        }
        size_t pi = pos_start, ii = 0;
        while (pi < positional.n || ii < in_paths.n) {
            bool take_in;
            if (pi >= positional.n)
                take_in = true;
            else if (ii >= in_paths.n)
                take_in = false;
            else
                take_in = in_order[ii] < pos_order[pi];
            if (take_in)
                strvec_push_owned(&opt->paths, in_paths.v[ii++]);
            else
                strvec_push(&opt->paths, positional.v[pi++]);
        }
        in_paths.n = 0;
        if (opt->paths.n == 0)
            opt->implicit_root = true;
        if (opt->quiet) {
            /* -q wins over normal output */
        }
    }
    strvec_free(&positional);
    strvec_free(&in_paths);
    free(pos_order);
    free(in_order);
    free(gnu_resolved);
    if (err) {
        options_free(opt);
        return err_rc;
    }
    return 0;
}
