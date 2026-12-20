#!/bin/sh
# Verify an installed mtgrep tree (used by local install checks and CI).
set -eu
prefix="${1:?usage: install_check.sh PREFIX SOURCE_DIR}"
src="${2:?usage: install_check.sh PREFIX SOURCE_DIR}"

test -x "$prefix/bin/mtgrep"
"$prefix/bin/mtgrep" --version | grep -q 'mtgrep'
"$prefix/bin/mtgrep" --mode ripgrep --generate=man > "$prefix/.generated.1"
cmp "$prefix/.generated.1" "$src/docs/mtgrep.1"
rm -f "$prefix/.generated.1"
for f in \
    "$prefix/share/man/man1/mtgrep.1" \
    "$prefix/share/bash-completion/completions/mtgrep.bash" \
    "$prefix/share/zsh/site-functions/_mtgrep" \
    "$prefix/share/fish/vendor_completions.d/mtgrep.fish" \
    "$prefix/share/doc/mtgrep/README.md" \
    "$prefix/share/doc/mtgrep/CHANGELOG.md" \
    "$prefix/share/doc/mtgrep/NOTICE" \
    "$prefix/share/doc/mtgrep/LICENSE"; do
    test -s "$f" || { echo "missing installed file: $f" >&2; exit 1; }
done
if command -v man >/dev/null 2>&1; then
    MANPATH="$prefix/share/man" man -P cat mtgrep >/dev/null
fi
printf 'install check passed: %s\n' "$prefix"
