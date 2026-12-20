#include "mtgrep.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

static void print_generate(const char *kind) {
    if (strcmp(kind, "man") == 0) {
        fputs(
            ".TH MTGREP 1 \"2025-12\" \"mtgrep " MTGREP_VERSION "\" \"User Commands\"\n"
            ".SH NAME\n"
            "mtgrep \\- multi-threaded grep with grep and ripgrep compatible modes\n"
            ".SH SYNOPSIS\n"
            ".B mtgrep\n"
            "[OPTION]... PATTERN [PATH]...\n"
            ".SH DESCRIPTION\n"
            ".B mtgrep\n"
            "searches text in files and directories using one shared multi-threaded\n"
            "pipeline.  The default mode follows GNU grep conventions; use\n"
            ".B \\-\\-mode=ripgrep\n"
            "for ripgrep conventions.\n"
            ".SH SEE ALSO\n"
            ".BR grep (1),\n"
            ".BR rg (1)\n",
            stdout);
    } else if (strcmp(kind, "complete-bash") == 0) {
        fputs("_mtgrep() {\n"
              "  local cur=\"${COMP_WORDS[COMP_CWORD]}\"\n"
              "  COMPREPLY=( $(compgen -W \"--mode --hidden --no-ignore --files "
              "--type --glob --color --help --version\" -- \"$cur\") )\n"
              "}\n"
              "complete -F _mtgrep mtgrep\n", stdout);
    } else if (strcmp(kind, "complete-zsh") == 0) {
        fputs("#compdef mtgrep\n"
              "_arguments '*:file:_files' "
              "'--mode[grep or ripgrep mode]:mode:(grep ripgrep)' "
              "'--hidden[search hidden files]' '--no-ignore[disable ignore files]' "
              "'*--glob[glob filter]:glob:' '--color[color mode]:when:(never auto always)'\n",
              stdout);
    } else if (strcmp(kind, "complete-fish") == 0) {
        fputs("complete -c mtgrep -l mode -xa 'grep ripgrep'\n"
              "complete -c mtgrep -l hidden\n"
              "complete -c mtgrep -l no-ignore\n"
              "complete -c mtgrep -l glob -r\n"
              "complete -c mtgrep -l color -xa 'never auto always'\n", stdout);
    }
}

static bool has_no_config(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0)
            break;
        if (strcmp(argv[i], "--no-config") == 0)
            return true;
    }
    return false;
}

static int explicit_mode(int argc, char **argv) {
    /* 0 = none, 1 = grep, 2 = ripgrep */
    int mode = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0)
            break;
        if (strncmp(argv[i], "--mode=", 7) == 0) {
            if (strcmp(argv[i] + 7, "grep") == 0)
                mode = 1;
            else if (strcmp(argv[i] + 7, "ripgrep") == 0)
                mode = 2;
        } else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            if (strcmp(argv[i + 1], "grep") == 0)
                mode = 1;
            else if (strcmp(argv[i + 1], "ripgrep") == 0)
                mode = 2;
            i++;
        }
    }
    return mode;
}

static bool config_args_ripgrep(char **args, size_t nargs) {
    for (size_t i = 0; i < nargs; i++) {
        const char *a = args[i];
        if (strcmp(a, "--mode=ripgrep") == 0)
            return true;
        if (strcmp(a, "--mode") == 0 && i + 1 < nargs &&
            strcmp(args[i + 1], "ripgrep") == 0)
            return true;
    }
    return false;
}

int main(int argc, char **argv) {
    mt_locale_init();
    struct options opt;
    char **cargv = NULL;
    int cargc = 0;
    int cli_mode = explicit_mode(argc, argv);
    const char *cfg = getenv("RIPGREP_CONFIG_PATH");
    if (!has_no_config(argc, argv) && cfg && *cfg && cli_mode != 1) {
        FILE *f = fopen(cfg, "rb");
        if (!f) {
            if (cli_mode == 2) {
                fprintf(stderr, "mtgrep: %s: %s\n", cfg, strerror(errno));
                return 2;
            }
        } else {
            char **args = NULL;
            size_t nargs = 0, cap = 0;
            char *line = NULL;
            size_t lcap = 0;
            ssize_t n;
            while ((n = getline(&line, &lcap, f)) >= 0) {
                char *p = line;
                while (n > 0 && (*p == ' ' || *p == '\t')) {
                    p++;
                    n--;
                }
                while (n > 0 && (p[n - 1] == '\n' || p[n - 1] == '\r' ||
                                 p[n - 1] == ' ' || p[n - 1] == '\t'))
                    n--;
                if (n == 0 || p[0] == '#')
                    continue;
                if (nargs == cap) {
                    cap = cap ? cap * 2 : 16;
                    args = xreallocarray(args, cap, sizeof(*args));
                }
                args[nargs++] = xstrndup(p, (size_t)n);
            }
            free(line);
            fclose(f);
            bool cfg_rg = config_args_ripgrep(args, nargs);
            if (cli_mode == 2 || (cli_mode == 0 && cfg_rg)) {
                cargc = (int)(1 + nargs + (size_t)(argc - 1));
                cargv = xmalloc((size_t)cargc * sizeof(*cargv));
                cargv[0] = argv[0];
                for (size_t i = 0; i < nargs; i++)
                    cargv[1 + i] = args[i];
                for (int i = 1; i < argc; i++)
                    cargv[1 + nargs + (size_t)(i - 1)] = argv[i];
                int rc = cli_parse(cargc, cargv, &opt);
                for (size_t i = 0; i < nargs; i++)
                    free(args[i]);
                free(args);
                free(cargv);
                if (rc == 1) {
                    options_free(&opt);
                    return 0;
                }
                if (rc != 0)
                    return rc;
                goto parsed;
            }
            for (size_t i = 0; i < nargs; i++)
                free(args[i]);
            free(args);
        }
    }
    int rc = cli_parse(argc, argv, &opt);
    if (rc == 1) {
        options_free(&opt);
        return 0;
    }
    if (rc == 3) {
        options_free(&opt);
        return 1;
    }
    if (rc != 0)
        return rc;
parsed:
    if (opt.type_list_only) {
        options_print_type_list(&opt);
        options_free(&opt);
        return 0;
    }
    if (opt.pcre2_version_print) {
        print_pcre2_version();
        options_free(&opt);
        return 0;
    }
    if (opt.generate_kind) {
        print_generate(opt.generate_kind);
        options_free(&opt);
        return 0;
    }
    int ret = traverse_run(&opt);
    options_free(&opt);
    return ret;
}
