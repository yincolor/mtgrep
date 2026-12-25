#!/usr/bin/env python3
"""Release-surface checks: man page coverage, --generate parity, completions."""
import argparse
import re
import subprocess
import sys
from pathlib import Path


def fail(msg):
    print("FAIL:", msg)
    return 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mtgrep", required=True)
    ap.add_argument("--source-dir", required=True)
    args = ap.parse_args()

    root = Path(args.source_dir)
    mtgrep = str(Path(args.mtgrep).resolve())
    cli = (root / "src/cli.c").read_text(encoding="utf-8")
    longs = sorted(set(re.findall(r'"(--[a-z0-9-]+)', cli)))
    man_path = root / "docs/mtgrep.1"
    man = man_path.read_text(encoding="utf-8")
    man_plain = man.replace("\\-", "-")
    man_opts = set(re.findall(r"(?<![\w-])--[a-z][a-z0-9-]*", man_plain))
    missing = [o for o in longs if o not in man_opts]
    if missing:
        return fail("man page missing options: " + " ".join(missing))
    for heading in (".TH MTGREP 1", ".SH NAME", ".SH OPTIONS",
                    ".SH ENVIRONMENT", ".SH EXIT STATUS", ".SH SEE ALSO"):
        if heading not in man and heading != ".SH OPTIONS":
            return fail(f"man page missing section: {heading}")

    comp_files = {
        "complete-bash": root / "completions/mtgrep.bash",
        "complete-zsh": root / "completions/_mtgrep",
        "complete-fish": root / "completions/mtgrep.fish",
    }
    for kind, path in comp_files.items():
        text = path.read_text(encoding="utf-8")
        for opt in longs:
            needle = f"-l {opt[2:]}" if kind == "complete-fish" else opt
            if needle not in text:
                return fail(f"{path.name} missing option {opt}")
        p = subprocess.run(
            [mtgrep, "--mode", "ripgrep", f"--generate={kind}"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if p.returncode != 0 or p.stdout != path.read_bytes():
            return fail(f"--generate={kind} does not match {path.name} "
                        f"(rc={p.returncode}, stderr={p.stderr!r})")

    p = subprocess.run([mtgrep, "--mode", "ripgrep", "--generate=man"],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if p.returncode != 0 or p.stdout != man_path.read_bytes():
        return fail(f"--generate=man does not match docs/mtgrep.1 "
                    f"(rc={p.returncode}, stderr={p.stderr!r})")

    for argv in (["--help"], ["--mode", "ripgrep", "--help"],
                 ["--version"], ["--mode", "ripgrep", "--pcre2-version"]):
        p = subprocess.run([mtgrep] + argv, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE)
        if p.returncode != 0 or not p.stdout.strip():
            return fail(f"{argv} failed: rc={p.returncode} err={p.stderr!r}")
    p = subprocess.run([mtgrep, "--mode", "ripgrep", "--generate=bad"],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if p.returncode != 2:
        return fail(f"invalid --generate kind returned {p.returncode}")
    p = subprocess.run([mtgrep, "--generate=man"],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if p.returncode != 2:
        return fail(f"--generate in grep mode returned {p.returncode}")

    print(f"RESULT release checks passed ({len(longs)} long options documented)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
