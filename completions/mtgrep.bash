# bash completion for mtgrep
_mtgrep() {
    local cur prev opts
    COMPREPLY=()
    cur="${COMP_WORDS[COMP_CWORD]}"
    prev="${COMP_WORDS[COMP_CWORD-1]}"
    opts="-0 -A -B -C -D -E -F -G -H -I -L -M -N -P -R -S -T -U -V -Z -a -b -c -d -e -f -g -h -i -j -l -m -n -o -p -q -r -s -t -u -v -w -x -y -z --after-context --auto-hybrid-regex --basic-regexp --before-context --binary --binary-files --block-buffered --byte-offset --case-sensitive --color --colors --colour --column --context --context-separator --count --count-matches --crlf --debug --dereference-recursive --devices --dfa-size-limit --directories --encoding --engine --exclude --exclude-dir --exclude-from --extended-regexp --field-context-separator --field-match-separator --file --files --files-with-matches --files-without-match --fixed-strings --follow --generate --glob --glob-case-insensitive --glob-not --group-separator --heading --help --hidden --hostname-bin --hyperlink-format --iglob --ignore-case --ignore-file --ignore-file-case-insensitive --in --in0 --include --include-zero --initial-tab --invert-match --json --label --line-buffered --line-number --line-regexp --max-bytes --max-columns --max-columns-preview --max-count --max-depth --max-filesize --mmap --mode --multiline --multiline-dotall --no-config --no-context-separator --no-crlf --no-filename --no-group-separator --no-heading --no-ignore --no-ignore-case --no-ignore-dot --no-ignore-exclude --no-ignore-files --no-ignore-global --no-ignore-messages --no-ignore-parent --no-ignore-vcs --no-line-number --no-messages --no-mmap --no-multiline --no-pcre2-unicode --no-pre --no-require-git --no-unicode --null --null-data --one-file-system --only-matching --passthru --path-separator --pcre2 --pcre2-version --perl-regexp --pre --pre-glob --pretty --quiet --recursive --regex-size-limit --regexp --replace --search-zip --silent --smart-case --sort --sort-files --sortr --stats --stop-on-nonmatch --text --threads --trace --trim --type --type-add --type-clear --type-list --type-not --unicode --unrestricted --version --vimgrep --with-filename --word-regexp"

    case "$prev" in
        --mode)
            COMPREPLY=( $(compgen -W "grep ripgrep" -- "$cur") ); return 0 ;;
        --color|--colour)
            COMPREPLY=( $(compgen -W "never auto always" -- "$cur") ); return 0 ;;
        --sort|--sortr)
            COMPREPLY=( $(compgen -W "path modified accessed created none" -- "$cur") ); return 0 ;;
        --engine)
            COMPREPLY=( $(compgen -W "default auto pcre2" -- "$cur") ); return 0 ;;
        --generate)
            COMPREPLY=( $(compgen -W "man complete-bash complete-zsh complete-fish" -- "$cur") ); return 0 ;;
        --directories)
            COMPREPLY=( $(compgen -W "read skip recurse" -- "$cur") ); return 0 ;;
        --devices)
            COMPREPLY=( $(compgen -W "read skip recurse" -- "$cur") ); return 0 ;;
        --binary-files)
            COMPREPLY=( $(compgen -W "binary text without-match" -- "$cur") ); return 0 ;;
        --type|--type-not|--type-clear)
            COMPREPLY=( $(compgen -W "c cpp go js ts json md py rust sh txt yaml css html java php xml toml ruby make" -- "$cur") ); return 0 ;;
    esac

    if [[ "$cur" == -* ]]; then
        COMPREPLY=( $(compgen -W "$opts" -- "$cur") )
    else
        COMPREPLY=( $(compgen -f -- "$cur") )
    fi
}
complete -F _mtgrep mtgrep
