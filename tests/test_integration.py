#!/usr/bin/env python3
"""Integration and differential tests for mtgrep.

Compares mtgrep's grep mode against GNU grep and ripgrep mode against
ripgrep 16.0.0 on a fixed tree plus a seeded random tree, and exercises
standalone invariants (thread counts, SIMD/mmap fallbacks, signals, EPIPE).
"""
import argparse
import os
import random
import re
import resource
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time

M = None
RG = None
GREP = None
FAILS = 0
TOTAL = 0


def fail(msg):
    global FAILS
    FAILS += 1
    print("FAIL:", msg, flush=True)


def check(cond, msg):
    global TOTAL
    TOTAL += 1
    if not cond:
        fail(msg)


def write_file(base, rel, data):
    path = os.path.join(base, rel)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    mode = "wb" if isinstance(data, (bytes, bytearray)) else "w"
    with open(path, mode) as f:
        f.write(data)


def run(cmd, cwd, inp=None, env=None, timeout=60):
    e = os.environ.copy()
    e["LC_ALL"] = "C"
    if env:
        e.update(env)
    p = subprocess.run(cmd, cwd=cwd, input=inp,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       env=e, timeout=timeout)
    return p.returncode, p.stdout, p.stderr


def norm(out):
    if not out:
        return []
    # NUL-delimited lists (--files -0 / -l -0) contain no newlines.
    if b"\n" not in out and b"\0" in out:
        parts = out.split(b"\0")
        if parts and parts[-1] == b"":
            parts = parts[:-1]
        return sorted(parts)
    return sorted(out.splitlines(keepends=True))


def make_tree(base):
    w = lambda p, d: write_file(base, p, d)
    # root tree
    w("root/a.txt", "hello world\nworld\nhello hello\nfoo bar\n")
    w("root/b.txt", "no match here\nHELLO uppercase\n")
    w("root/sub/c.c", "int main() { return 0; }\n// hello\n")
    w("root/sub/d.py", 'print("hello")\n')
    w("root/sub/e.log", "hello log\n")
    w("root/.hidden.txt", "hello hidden\n")
    w("root/ignored.txt", "hello ignored\n")
    w("root/build/out.c", "hello build\n")
    w("root/.gitignore", "*.log\nbuild/\n")
    w("root/.ignore", "ignored.txt\n")
    w("root/.rgignore", "b.txt\n")
    w("root/bin.dat", b"abc\x00hello\n")
    w("root/empty", "")
    w("root/noeol", "hello tail")
    w("root/long", "x" * 500 + "hello" + "y" * 500 + "\n")
    w("root/nonutf8", b"hello \xff\xfe\n")
    w("root/crlf", "hello\r\nworld\r\nhello last")
    w("root/space name.txt", "hello space\n")
    w("root/bigchunk", "a" * 262144 + "hello\n" + "b" * 100 + "hello tail\n")
    w("root/nonl", "abc")
    w("root/nl", "abc\n")
    w("root/ctx.txt", "0\n1\nmatch\n3\n4\n5\nmatch\n7\n8\n")
    w("root/ctx2.txt", "pre\nmatch\npost\n")
    w("root/crlf.txt", "hello\r\nworld\r\nhello last")
    os.makedirs(os.path.join(base, "root/.git"), exist_ok=True)
    # color / count files
    w("col/a.txt", "hello world hello\nsecond hello\nno\n")
    w("col/b.txt", "hello b\n")
    # ignore hierarchy
    os.makedirs(os.path.join(base, "ig/.git"), exist_ok=True)
    w("ig/.git/info/exclude", "excl.txt\n")
    w("ig/.gitignore", "*.log\n!keep.log\n/rootonly.txt\n")
    w("ig/a.log", "hello log\n")
    w("ig/keep.log", "hello keep\n")
    w("ig/excl.txt", "hello excl\n")
    w("ig/rootonly.txt", "hello rootonly\n")
    w("ig/sub/rootonly.txt", "hello subroot\n")
    w("ig/ok.txt", "hello ok\n")
    w("ig/sub/.gitignore", "!keep.log\n")
    w("ig/sub/sub.log", "hello sublog\n")
    # parent ignore
    os.makedirs(os.path.join(base, "par/.git"), exist_ok=True)
    w("par/.gitignore", "*.log\n")
    w("par/child/x.log", "hello plog\n")
    w("par/child/y.txt", "hello ptxt\n")
    w("par/child/.ignore", "y.txt\n")
    w("par/child/.gitignore", "!x.log\n")
    # glob / types
    w("gt/a.c", "hello\n")
    w("gt/b.h", "hello\n")
    w("gt/c.py", "hello\n")
    w("gt/d.txt", "hello\n")
    w("gt/Case.Txt", "hello\n")
    w("gt/sub/e.c", "hello\n")
    w("gt/sub/f.TXT", "hello\n")
    # symlinks
    w("sym/target.txt", "hello target\n")
    w("sym/dir/f.txt", "hello dir\n")
    os.symlink("target.txt", os.path.join(base, "sym/link.txt"))
    os.symlink("dir", os.path.join(base, "sym/linkdir"))
    # non-UTF8 filename
    np = os.path.join(base.encode(), b"nuf_\xff.txt")
    with open(np, "wb") as f:
        f.write(b"hello nuf\n")
    # pattern file
    w("pat.txt", "hello\nfoo|bar\n\n")


def diff_case(base, mode, ref_args, got_args=None, inp=None, label=None, env=None):
    global TOTAL
    TOTAL += 1
    if got_args is None:
        got_args = ref_args
    if mode == "grep":
        ref = [GREP] + ref_args
        got = [M] + got_args
    else:
        ref = [RG] + ref_args
        got = [M, "--mode", "ripgrep"] + got_args
    try:
        rr, ro, _ = run(ref, base, inp=inp, env=env)
        gr, go, _ = run(got, base, inp=inp, env=env)
    except subprocess.TimeoutExpired:
        fail(f"timeout {mode} {' '.join(ref_args)}")
        return
    if rr != gr or norm(ro) != norm(go):
        a, b = norm(ro), norm(go)
        detail = ""
        for i in range(max(len(a), len(b))):
            x = a[i] if i < len(a) else b"<none>"
            y = b[i] if i < len(b) else b"<none>"
            if x != y:
                detail = f" first diff ref={x[:120]!r} got={y[:120]!r}"
                break
        fail(f"{mode} {label or ' '.join(ref_args)} rc={rr}/{gr} "
             f"lens={len(a)}/{len(b)}{detail}")


def run_diff_matrix(base):
    # ---- grep mode (GNU grep 3.12, LC_ALL=C) ----
    gargs = [
        ["hello", "root/a.txt"],
        ["hello", "root/a.txt", "root/b.txt"],
        ["-n", "hello", "root/a.txt"],
        ["-i", "hello", "root/a.txt", "root/b.txt"],
        ["-v", "hello", "root/a.txt"],
        ["-c", "hello", "root/a.txt", "root/empty"],
        ["-l", "hello", "root/a.txt", "root/b.txt"],
        ["-L", "hello", "root/a.txt", "root/empty"],
        ["-w", "hello", "root/a.txt"],
        ["-x", "hello hello", "root/a.txt"],
        ["-o", "hello", "root/a.txt"],
        ["-b", "-o", "hello", "root/a.txt"],
        ["-n", "-b", "hello", "root/a.txt"],
        ["-m", "1", "hello", "root/a.txt"],
        ["-m", "0", "hello", "root/a.txt"],
        ["-m", "1", "-A", "2", "hello", "root/a.txt"],
        ["-A", "1", "-n", "hello", "root/a.txt"],
        ["-B", "1", "-n", "hello", "root/a.txt"],
        ["-C", "1", "-n", "match", "root/ctx.txt"],
        ["-C", "1", "-n", "match", "root/ctx.txt", "root/ctx2.txt"],
        ["-C", "0", "-n", "match", "root/ctx.txt"],
        ["-q", "hello", "root/a.txt"],
        ["-F", "-i", "HELLO", "root/a.txt"],
        ["-E", "h[ea]llo", "root/a.txt"],
        ["-P", "h(?:e)llo", "root/a.txt"],
        ["-e", "hello", "-e", "world", "root/a.txt"],
        ["-e", "hello", "-e", "second", "col/a.txt"],
        ["-f", "/dev/null", "root/a.txt"],
        ["-f", "pat.txt", "root/a.txt"],
        ["-r", "hello", "root"],
        ["-r", "-n", "-i", "hello", "root"],
        ["-r", "--color=never", "hello", "root/sub"],
        ["-r", "hello", "ig"],
        ["-r", "hello", "par/child"],
        ["-r", "hello", "sym"],
        ["-R", "hello", "sym"],
        ["-r", "hello", "sym/link.txt"],
        ["-h", "hello", "root/a.txt", "root/b.txt"],
        ["-H", "hello", "root/a.txt"],
        ["-a", "hello", "root/bin.dat"],
        ["hello", "root/bin.dat"],
        ["hello", "root/empty"],
        ["hello", "root/noeol"],
        ["hello", "root/nonutf8"],
        ["hello", "root/long"],
        ["hello", "root/bigchunk"],
        ["hello", "root/crlf"],
        ["hello", "root/space name.txt"],
        ["--color=always", "-n", "hello", "root/a.txt"],
        ["--color=always", "-n", "-H", "hello", "root/a.txt", "root/b.txt"],
        ["--color=always", "-n", "-C1", "hello", "root/a.txt"],
        ["--color=always", "-n", "-o", "hello", "root/a.txt"],
        ["--color=always", "-n", "-b", "hello", "root/a.txt"],
        ["--color=always", "-l", "hello", "root/a.txt", "root/b.txt"],
        ["--color=always", "-c", "hello", "root/a.txt", "root/b.txt"],
        ["--null", "-nH", "hello", "root/a.txt", "root/b.txt"],
        ["--null", "-l", "hello", "root/a.txt", "root/b.txt"],
        ["-F", "-w", "hello", "root/a.txt"],
        ["-F", "-x", "hello hello", "root/a.txt"],
        ["-F", "-w", "", "root/noeol", "root/nl"],
        ["-w", "wo?rld", "root/a.txt"],
        ["-s", "hello", "root/missing"],
        ["hello", "root/missing"],
        ["hello", "root"],
        ["-d", "skip", "hello", "root"],
        ["--", "hello", "root/a.txt"],
        ["-e", "-hello", "root/a.txt"],
    ]
    for a in gargs:
        diff_case(base, "grep", a)
    diff_case(base, "grep", ["hello"], inp=b"hello stdin\nno\n", label="stdin")
    diff_case(base, "grep", ["hello", "-"], inp=b"hello dash\nno\n",
              label="stdin -")
    diff_case(base, "grep", ["hello", "root/a.txt", "-"],
              inp=b"hello stdin\n", label="stdin multi")
    diff_case(base, "grep", ["-r", "hello", "."], label="recursive dot")

    # ---- ripgrep mode (ripgrep 16.0.0) ----
    rargs = [
        ["hello", "root/a.txt"],
        ["-n", "hello", "root/a.txt"],
        ["hello", "root/a.txt", "root/b.txt"],
        ["-i", "hello", "root/a.txt", "root/b.txt"],
        ["-S", "hello", "root/b.txt"],
        ["-S", "HELLO", "root/b.txt"],
        ["-v", "hello", "root/a.txt"],
        ["-c", "hello", "root/a.txt", "root/b.txt"],
        ["-c", "--include-zero", "hello", "root/a.txt", "root/b.txt"],
        ["--count-matches", "hello", "root/a.txt", "root/b.txt"],
        ["-l", "hello", "root/a.txt", "root/b.txt"],
        ["--files-without-match", "hello", "root/a.txt", "root/b.txt"],
        ["-w", "hello", "root/a.txt"],
        ["-x", "hello hello", "root/a.txt"],
        ["-o", "hello", "root/a.txt"],
        ["-n", "-b", "-o", "hello", "root/a.txt"],
        ["--column", "hello", "root/a.txt"],
        ["-n", "--column", "-b", "hello", "root/a.txt"],
        ["-m", "1", "hello", "root/a.txt"],
        ["-m", "1", "-A", "2", "hello", "root/a.txt"],
        ["-m", "0", "hello", "root/a.txt"],
        ["-A", "1", "-n", "hello", "root/a.txt"],
        ["-C", "1", "-n", "match", "root/ctx.txt"],
        ["-C", "1", "-n", "match", "root/ctx.txt", "root/ctx2.txt"],
        ["-C", "0", "-n", "match", "root/ctx.txt"],
        ["-q", "hello", "root/a.txt"],
        ["-F", "-i", "HELLO", "root/a.txt"],
        ["-F", "-w", "hello", "root/a.txt"],
        ["-F", "-x", "hello hello", "root/a.txt"],
        ["-F", "-w", "", "root/noeol", "root/nl"],
        ["-e", "hello", "-e", "world", "root/a.txt"],
        ["-f", "/dev/null", "root/a.txt"],
        ["-f", "pat.txt", "root/a.txt"],
        ["-P", "(?<=h)ello", "root/a.txt"],
        ["-P", "(hello)\\1", "root/a.txt"],
        ["hello", "root"],
        ["-n", "-i", "hello", "root"],
        ["--no-ignore", "hello", "root"],
        ["--no-ignore", "--hidden", "hello", "root"],
        ["-u", "hello", "root"],
        ["-uu", "hello", "root"],
        ["-uuu", "hello", "root/bin.dat"],
        ["--binary", "hello", "root"],
        ["--hidden", "hello", "root"],
        ["--no-require-git", "hello", "par/child"],
        ["--no-ignore-parent", "hello", "par/child"],
        ["hello", "ig"],
        ["--no-require-git", "hello", "ig"],
        ["-g", "*.txt", "hello", "root"],
        ["-g", "!*.txt", "hello", "root"],
        ["--iglob", "*.TXT", "hello", "root"],
        ["--glob-case-insensitive", "-g", "*.txt", "hello", "gt"],
        ["-g", "*.TXT", "hello", "gt"],
        ["-G", "*.txt", "hello", "gt"],
        ["-g", "*.txt", "-g", "!a.txt", "hello", "gt"],
        ["-t", "c", "hello", "gt"],
        ["-T", "c", "hello", "gt"],
        ["-t", "py", "hello", "gt"],
        ["--type-add", "foo:*.txt", "-t", "foo", "hello", "gt"],
        ["-d", "1", "hello", "root"],
        ["-d", "2", "hello", "root"],
        ["-d", "0", "hello", "root"],
        ["--max-filesize", "10", "hello", "root"],
        ["--max-filesize", "1K", "hello", "root"],
        ["--one-file-system", "hello", "root"],
        ["-L", "hello", "sym"],
        ["-a", "hello", "root/bin.dat"],
        ["hello", "root/bin.dat"],
        ["hello", "root/empty"],
        ["hello", "root/noeol"],
        ["hello", "root/nonutf8"],
        ["hello", "root/long"],
        ["hello", "root/bigchunk"],
        ["hello", "root/crlf"],
        ["--crlf", "hello", "root/crlf"],
        ["--crlf", "hello$", "root/crlf"],
        ["hello", "root/space name.txt"],
        ["--no-unicode", "hello", "root/a.txt"],
        ["-M", "5", "hello", "root/a.txt", "root/long"],
        ["-M", "5", "--max-columns-preview", "hello", "root/long"],
        ["-I", "hello", "root/a.txt", "root/b.txt"],
        ["-H", "hello", "root/a.txt"],
        ["--null", "-n", "hello", "root/a.txt", "root/b.txt"],
        ["-0", "-l", "hello", "root/a.txt", "root/b.txt"],
        ["--color=always", "-n", "hello", "root/a.txt"],
        ["--color=always", "-n", "-H", "hello", "root/a.txt", "root/b.txt"],
        ["--color=always", "-n", "-C1", "hello", "root/a.txt"],
        ["--color=always", "-n", "-o", "hello", "root/a.txt"],
        ["--color=always", "-n", "-b", "hello", "root/a.txt"],
        ["--color=always", "-l", "hello", "root/a.txt", "root/b.txt"],
        ["--color=always", "-c", "hello", "root/a.txt", "root/b.txt"],
        ["--field-match-separator", "|", "-n", "hello", "root/a.txt"],
        ["--context-separator", "====", "-n", "-A", "1", "match",
         "root/ctx.txt"],
        ["--path-separator=:", "-n", "hello", "root/a.txt", "root/b.txt"],
        ["--heading", "hello", "root/a.txt", "root/ctx2.txt"],
        ["--passthru", "-n", "hello", "root/a.txt"],
        ["--passthru", "-n", "nomatch", "root/a.txt"],
        ["-N", "-n", "hello", "root/a.txt"],
        ["--files", "gt"],
        ["--files", "root"],
        ["--files", "--hidden", "--no-ignore", "gt"],
        ["--files", "-g", "*.txt", "gt"],
        ["-o", "", "root/nl"],
        ["-n", "-o", "", "root/nl"],
        ["--count-matches", "", "root/nl"],
        ["-o", "a*", "root/a.txt"],
        ["-o", "$", "root/a.txt"],
        ["-o", "a*", "root/noeol"],
        ["hello", "root/missing"],
    ]
    for a in rargs:
        diff_case(base, "rg", a)
    diff_case(base, "rg", ["hello"], inp=b"hello stdin\nno\n", label="stdin")
    diff_case(base, "rg", ["hello", "-"], inp=b"hello dash\nno\n",
              label="stdin -")
    diff_case(base, "rg", ["hello", "root/a.txt", "-"],
              inp=b"hello stdin\n", label="stdin multi")

    # non-UTF8 filename (raw path bytes)
    nuf = b"nuf_\xff.txt"
    diff_case(base, "rg", [b"hello", nuf], label="nonutf8 path")
    diff_case(base, "grep", [b"hello", nuf], label="nonutf8 path")


def test_invariants(base):
    # Thread count invariance on the same tree.
    for mode_args in (["-r", "-n", "-i", "hello", "root"],
                      ["--mode", "ripgrep", "-n", "-i", "hello", "root"],
                      ["--mode", "ripgrep", "-n", "-C", "1", "match", "root"]):
        ref = run([M] + mode_args, base)[:2]
        for j in ("1", "2", "4", "8", "12"):
            got = run([M] + mode_args + ["-j", j], base)[:2]
            check(ref[0] == got[0] and norm(ref[1]) == norm(got[1]),
                  f"thread invariance -j{j} {' '.join(mode_args)}")
    # SIMD scalar fallback and read fallback produce identical output.
    cases = [
        ["-F", "-i", "hello", "root"],
        ["--mode", "ripgrep", "-F", "-i", "hello", "root"],
        ["--mode", "ripgrep", "hello", "root/bigchunk"],
        ["--mode", "ripgrep", "hello", "root/bin.dat"],
    ]
    for envname in ("MTGREP_SIMD", "MTGREP_NO_MMAP", "MTGREP_CHUNK_SIZE"):
        for a in cases:
            if a[0] == "--mode":
                cmd = [M] + a
            else:
                cmd = [M] + a
            normal = run(cmd, base)
            env = {envname: "0" if envname == "MTGREP_SIMD" else "1"}
            if envname == "MTGREP_CHUNK_SIZE":
                env = {envname: "4096"}
            alt = run(cmd, base, env=env)
            check(normal[0] == alt[0] and norm(normal[1]) == norm(alt[1]),
                  f"{envname} equivalence {' '.join(a)}")

    # Help / version / type-list / errors.
    for args in (["--help"], ["--version"], ["-V"],
                 ["--mode", "ripgrep", "--help"],
                 ["--mode", "ripgrep", "--type-list"],
                 ["--mode", "ripgrep", "--files", "root/empty"]):
        rc, out, _ = run([M] + args, base)
        check(rc == 0 and len(out) > 0, f"rc0/output for {args}")
    for args in (["[invalid", "root/a.txt"], ["--badopt"],
                 ["--max-count", "x", "a"], ["-A", "-1", "hello", "a"],
                 ["-j", "x", "hello", "a"], ["-t", "nosuchtype", "hello", "root"],
                 ["--mode", "badmode", "hello"],
                 ["--mode", "ripgrep", "--engine=regex", "hello", "root"],
                 ["--mode", "ripgrep", "--sort=bogus", "hello", "root"],
                 ["--mode", "ripgrep", "--encoding=bogus", "hello", "root"],
                 ["--mode", "ripgrep", "--generate=bogus"],
                 ["--mode", "ripgrep", "--pre=/no/such/pre", "hello", "root/empty"],
                 ["-r", "hello", "does-not-exist"]):
        rc, _, err = run([M] + args, base)
        check(rc == 2 and len(err) > 0, f"error rc2 for {args} got {rc}")

    # Patterns crossing the read/mmap chunk boundary (256KiB).
    boundary = os.path.join(base, "boundary.txt")
    with open(boundary, "wb") as f:
        f.write(b"x" * (262144 - 3) + b"hello" + b"\n" +
                b"y" * (262144 - 2) + b"hello tail\n")
    for args in (["hello", "boundary.txt"],
                 ["-n", "hello", "boundary.txt"],
                 ["-o", "hello", "boundary.txt"]):
        rr, ro, _ = run([GREP] + args, base)
        gr, go, _ = run([M] + args, base)
        check(rr == gr and norm(ro) == norm(go), f"grep boundary {args}")
        rr, ro, _ = run([RG] + args, base)
        gr, go, _ = run([M, "--mode", "ripgrep"] + args, base)
        check(rr == gr and norm(ro) == norm(go), f"rg boundary {args}")
    os.remove(boundary)

    # EPIPE: closing the read end must stop quickly without hanging/crashing.
    many = os.path.join(base, "many.txt")
    with open(many, "w") as f:
        f.write("hello world\n" * 20000)
    for cmd in ([M, "--mode", "ripgrep", "hello", many],
                [M, "hello", many]):
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL)
        p.stdout.close()
        try:
            rc = p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            rc = None
        check(rc in (0, 1, 2), f"EPIPE exit rc={rc} for {cmd}")

    # SIGINT while blocked reading stdin: must exit promptly via handler.
    for cmd in ([M, "--mode", "ripgrep", "hello", "-"], [M, "hello", "-"]):
        p = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                             stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL)
        time.sleep(0.05)
        p.send_signal(signal.SIGINT)
        try:
            rc = p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            rc = None
        try:
            p.stdin.close()
        except Exception:
            pass
        check(rc is not None and (rc == 130 or rc == -signal.SIGINT),
              f"SIGINT rc={rc} for {cmd}")


def strip_timing_lines(out):
    lines = []
    for line in out.decode("utf8", "replace").splitlines(keepends=True):
        if "seconds spent searching" in line or "seconds total" in line:
            continue
        lines.append(line)
    return sorted(lines)


def json_strip(obj):
    if isinstance(obj, dict):
        return {k: json_strip(v) for k, v in obj.items()
                if k not in ("elapsed_total", "elapsed", "human", "nanos",
                             "secs", "bytes_printed")}
    if isinstance(obj, list):
        return [json_strip(v) for v in obj]
    return obj


def test_todo_options(base):
    import bz2
    import gzip
    import lzma
    import json
    w = lambda p, d: write_file(base, p, d)
    w("nul.dat", b"a\x00b\x00hello\x00")
    w("jbin.dat", b"hello\x00world\n")
    for args in (["-z", "-n", "a", "nul.dat"],
                 ["-z", "-H", "a", "nul.dat"],
                 ["-z", "-l", "a", "nul.dat"],
                 ["-z", "-c", "a", "nul.dat"],
                 ["-z", "-A1", "a", "nul.dat"],
                 ["--null-data", "-n", "hello", "nul.dat"],
                 ["-d", "read", "hello", "root"],
                 ["--directories=skip", "hello", "root"]):
        diff_case(base, "grep", args)
    w("ex.txt", "*.c\n")
    for args in (["-r", "--include=*.txt", "hello", "root"],
                 ["-r", "--exclude=*.c", "hello", "root"],
                 ["-r", "--exclude-dir=sub", "hello", "root"],
                 ["-r", "--exclude-from=ex.txt", "hello", "root"],
                 ["-nT", "hello", "root/a.txt"],
                 ["-nT", "-H", "hello", "root/a.txt", "root/b.txt"],
                 ["-nT", "-b", "hello", "root/a.txt"],
                 ["-nT", "-C1", "match", "root/ctx.txt"],
                 ["-n", "-C0", "--group-separator====", "match", "root/ctx.txt"],
                 ["-n", "-C0", "--no-group-separator", "match", "root/ctx.txt"]):
        diff_case(base, "grep", args)
    w("posix.txt", "aab\nfoobar\n")
    for args in (["-o", "a\\|aa", "posix.txt"],
                 ["-E", "-o", "a|aa", "posix.txt"],
                 ["-E", "-o", "foo|foobar", "posix.txt"],
                 ["-F", "-o", "-e", "a", "-e", "aa", "posix.txt"],
                 ["-E", "-w", "-o", "foo|foobar", "posix.txt"]):
        diff_case(base, "grep", args)
    diff_case(base, "grep", ["--label=IN", "-H", "hello"], inp=b"hello\n",
              label="grep label")

    for args in (["-r", "X", "hello", "root/a.txt"],
                 ["-n", "-r", "X", "hello", "root/a.txt"],
                 ["-r", "X", "--passthru", "hello", "root/a.txt"],
                 ["-o", "-r", "X", "hello", "root/a.txt"],
                 ["-r", "X${1}Y", "(hello)", "root/a.txt"],
                 ["-r", "-v", "X", "hello", "root/a.txt"],
                 ["--color=always", "-n", "-r", "X", "hello", "root/a.txt"],
                 ["-r", "X", "-c", "hello", "root/a.txt"]):
        diff_case(base, "rg", args)
    for spec in ("match:fg:256", "match:fg:ff", "match:fg:xyz",
                 "match:fg:", "match:fg:0x", "match:fg:bright-red",
                 "match:bg:300", "match:style:bogus", "match:fg:red,match:bg:blue"):
        rr, ro, re = run([RG, "--colors", spec, "hello", "root/a.txt"], base)
        gr, go, ge = run([M, "--mode", "ripgrep", "--colors", spec,
                          "hello", "root/a.txt"], base)
        rmsg = re.decode("utf8", "replace").split(
            "error parsing flag --colors:", 1)[-1]
        gmsg = ge.decode("utf8", "replace").split(
            "error parsing flag --colors:", 1)[-1]
        check(rr == gr == 2 and rmsg == gmsg,
              f"colors error {spec}: rc={rr}/{gr} msg={rmsg!r}/{gmsg!r}")
    for args in (["--sort", "path", "hello", "root"],
                 ["--sortr", "path", "hello", "root"],
                 ["--sort", "none", "hello", "root"],
                 ["--mmap", "hello", "root/a.txt"],
                 ["--no-mmap", "hello", "root/bigchunk"],
                 ["--engine=auto", "hello", "root/a.txt"],
                 ["--engine=pcre2", "-P", "(?<=h)ello", "root/a.txt"],
                 ["--auto-hybrid-regex", "(?<=h)ello", "root/a.txt"],
                 ["--vimgrep", "hello", "root/a.txt"],
                 ["--vimgrep", "-o", "hello", "root/a.txt"],
                 ["--vimgrep", "--color=always", "hello", "root/a.txt"],
                 ["--trim", "-n", "hello", "root/a.txt"],
                 ["--field-context-separator=@", "--field-match-separator=|",
                  "-n", "-C1", "match", "root/ctx.txt"],
                 ["--no-context-separator", "-n", "-C0", "match",
                  "root/ctx.txt"],
                 ["--no-ignore-vcs", "hello", "ig"],
                 ["--no-ignore-dot", "hello", "root"],
                 ["--no-ignore-exclude", "hello", "ig"],
                 ["--no-ignore-files", "--ignore-file", "root/.ignore",
                  "hello", "root"],
                 ["--max-bytes=5", "hello", "root/a.txt"],
                 ["--max-bytes=0", "hello", "root/a.txt"],
                 ["--max-bytes=100", "hello", "root/a.txt"],
                 ["--stop-on-nonmatch", "hello", "root/a.txt"],
                 ["--null-data", "-n", "a", "nul.dat"],
                 ["--no-crlf", "hello", "root/crlf.txt"],
                 ["--no-multiline", "hello", "root/a.txt"],
                 ["--colors", "match:fg:blue", "--color=always", "-n",
                  "hello", "root/a.txt"],
                 ["--colors", "path:none", "--color=always", "-H", "-n",
                  "hello", "root/a.txt"],
                 ["--colors", "match:fg:255", "--color=always", "-n",
                  "hello", "root/a.txt"],
                 ["--colors", "match:fg:0x1f", "--color=always", "-n",
                  "hello", "root/a.txt"],
                 ["--colors", "match:bg:200", "--color=always", "-n",
                  "hello", "root/a.txt"],
                 ["--colors", "highlight:fg:255", "--color=always", "-n",
                  "hello", "root/a.txt"],
                 ["--colors", "path:fg:red", "--colors", "path:bg:255",
                  "--color=always", "-H", "-n", "hello", "root/a.txt"],
                 ["--colors", "match:style:intense", "--color=always", "-n",
                  "hello", "root/b.txt"],
                 ["--color=always", "--hyperlink-format=default", "-H", "-n",
                  "hello", "root/a.txt"],
                 ["--color=always", "--hyperlink-format=file://{path}", "-H",
                  "-n", "hello", "root/a.txt"],
                 ["--color=always", "--hyperlink-format=vscode", "-H",
                  "--column", "-n", "hello", "root/a.txt"],
                 ["--color=always", "--colors", "path:none",
                  "--hyperlink-format=default", "-H", "-n", "hello",
                  "root/a.txt"],
                 ["--color=never", "--hyperlink-format=default", "-H", "-n",
                  "hello", "root/a.txt"],
                 ["--field-context-separator=@", "--field-match-separator=|",
                  "-n", "-C1", "match", "root/ctx.txt"]):
        diff_case(base, "rg", args)
    for spec in ("match:fg:256", "match:fg:ff", "match:fg:xyz",
                 "match:fg:", "match:fg:0x", "match:fg:bright-red",
                 "match:bg:300", "match:style:bogus", "match:fg:red,match:bg:blue"):
        rr, ro, re = run([RG, "--colors", spec, "hello", "root/a.txt"], base)
        gr, go, ge = run([M, "--mode", "ripgrep", "--colors", spec,
                          "hello", "root/a.txt"], base)
        rmsg = re.decode("utf8", "replace").split(
            "error parsing flag --colors:", 1)[-1]
        gmsg = ge.decode("utf8", "replace").split(
            "error parsing flag --colors:", 1)[-1]
        check(rr == gr == 2 and rmsg == gmsg,
              f"colors error {spec}: rc={rr}/{gr} msg={rmsg!r}/{gmsg!r}")
    for args in (["--sort", "path", "hello", "root"],
                 ["--sortr", "path", "hello", "root"],
                 ["--files", "--sort", "path", "root"],
                 ["--json", "--files", "--sort", "path", "root"]):
        rr, ro, _ = run([RG] + args, base)
        gr, go, _ = run([M, "--mode", "ripgrep"] + args, base)
        check(rr == gr and ro == go, f"sort order exact {' '.join(args)}")
    w("listpaths", "root/a.txt\nroot/b.txt\n")
    w("listpaths0", b"root/a.txt\0root/b.txt\0")
    diff_case(base, "rg", ["--in=listpaths", "hello"])
    diff_case(base, "rg", ["--in0=listpaths0", "hello"])
    rr, ro, _ = run([RG, "--stats", "hello", "root/a.txt"], base)
    gr, go, _ = run([M, "--mode", "ripgrep", "--stats", "hello",
                     "root/a.txt"], base)
    check(rr == gr and strip_timing_lines(ro) == strip_timing_lines(go),
          "stats summary format")
    for mb in ("0", "2", "5", "100"):
        rr, ro, _ = run([RG, "--stats", "--max-bytes=" + mb, "hello",
                         "root/a.txt"], base)
        gr, go, _ = run([M, "--mode", "ripgrep", "--stats",
                         "--max-bytes=" + mb, "hello", "root/a.txt"], base)
        check(rr == gr and strip_timing_lines(ro) == strip_timing_lines(go),
              f"stats max-bytes={mb}")
    for opt in ("--debug", "--trace"):
        rr, ro, _ = run([RG, opt, "hello", "root/a.txt"], base)
        gr, go, _ = run([M, "--mode", "ripgrep", opt, "hello",
                         "root/a.txt"], base)
        check(rr == gr and norm(ro) == norm(go), f"{opt} stdout/rc")
    w("host.sh", "#!/bin/sh\necho myhost\n")
    os.chmod(os.path.join(base, "host.sh"), 0o755)
    diff_case(base, "rg",
              ["--hostname-bin=" + os.path.join(base, "host.sh"),
               "--color=always", "--hyperlink-format=default", "-H", "-n",
               "hello", "root/a.txt"])
    diff_case(base, "rg",
              ["--hostname-bin=/nonexistent/mt-host",
               "--color=always", "--hyperlink-format=default", "-H", "-n",
               "hello", "root/a.txt"])
    json_cases = [
        ["--json", "-n", "hello", "root/a.txt"],
        ["--json", "-C1", "match", "root/ctx.txt"],
        ["--json", "nomatch", "root/a.txt"],
        ["--json", "-q", "hello", "root/a.txt"],
        ["--json", "-o", "hello", "root/a.txt"],
        ["--json", "-v", "hello", "root/a.txt"],
        ["--json", "-U", "-n", "a\\nb", "root/ctx.txt"],
        ["--json", "-c", "hello", "root/a.txt"],
        ["--json", "-l", "hello", "root/a.txt"],
        ["--json", "hello", "jbin.dat"],
        ["--json", "--binary", "hello", "jbin.dat"],
    ]
    for args in json_cases:
        rr, ro, _ = run([RG] + args, base)
        gr, go, _ = run([M, "--mode", "ripgrep"] + args, base)
        if "-c" in args or "-l" in args:
            check(rr == gr and norm(ro) == norm(go), f"json plain {' '.join(args)}")
            continue
        rn = [json_strip(json.loads(x)) for x in ro.decode("utf8", "replace").splitlines()]
        gn = [json_strip(json.loads(x)) for x in go.decode("utf8", "replace").splitlines()]
        if not (rr == gr and rn == gn):
            fail(f"json {' '.join(args)} rc={rr}/{gr} ref={rn[:3]} got={gn[:3]}")
    w("pre_in.txt", "Hello Pre\n")
    w("up.sh", "#!/bin/sh\ntr a-z A-Z\n")
    os.chmod(os.path.join(base, "up.sh"), 0o755)
    for args in (["--pre", "/bin/cat", "hello", "root/a.txt"],
                 ["--pre", "/bin/cat", "--pre-glob", "*.txt", "hello",
                  "root/sub"],
                 ["--pre", "/bin/cat", "--pre-glob", "*.none", "hello",
                  "root/a.txt"],
                 ["--pre", os.path.join(base, "up.sh"), "HELLO", "pre_in.txt"],
                 ["--pre", os.path.join(base, "up.sh"), "hello", "pre_in.txt"]):
        diff_case(base, "rg", args)
    w("zip_plain.txt", "hello zip\n")
    raw = b"hello zip\n"
    w("z.gz", gzip.compress(raw))
    w("z.xz", lzma.compress(raw))
    w("z.bz2", bz2.compress(raw))
    zip_files = ["z.gz", "z.xz", "z.bz2"]
    if shutil.which("zstd"):
        p = subprocess.run(["zstd", "-q", "-c"], input=raw,
                           stdout=subprocess.PIPE)
        w("z.zst", p.stdout)
        zip_files.append("z.zst")
    for f in zip_files:
        diff_case(base, "rg", ["-z", "hello", f])
    diff_case(base, "rg", ["-z", "hello", "root/a.txt"])
    # lz4/brotli native decompression (fixtures for "hello lz4\n"/"hello br\n").
    w("z.lz4", b'\x04"M\x18`@\x82\n\x00\x00\x80hello lz4\n\x00\x00\x00\x00')
    w("z_noext", b'\x04"M\x18`@\x82\n\x00\x00\x80hello lz4\n\x00\x00\x00\x00')
    w("z.br", b'\x0b\x04\x80hello br\n\x03')
    for f, expect in (("z.lz4", b"hello lz4\n"),
                      ("z_noext", b"hello lz4\n"),
                      ("z.br", b"hello br\n")):
        rc, out, err = run([M, "--mode", "ripgrep", "-z", "hello", f], base)
        check(rc == 0 and out == expect,
              f"search-zip {f} rc={rc} out={out!r} err={err!r}")
    w("u16le", "\ufeffhello world\n".encode("utf-16-le"))
    w("u16be", "\ufeffhello world\n".encode("utf-16-be"))
    w("bom8", b"\xef\xbb\xbfhello world\n")
    w("lat.txt", b"caf\xe9 hello\n")
    for args in (["hello", "u16le"],
                 ["-E", "utf-16le", "hello", "u16le"],
                 ["-E", "utf-16", "hello", "u16be"],
                 ["-E", "latin1", "caf\xe9", "lat.txt"],
                 ["-E", "latin1", "-b", "-o", "hello", "lat.txt"],
                 ["hello", "bom8"],
                 ["-E", "none", "hello", "bom8"],
                 ["-E", "utf-8", "hello", "bom8"]):
        diff_case(base, "rg", args)
    diff_case(base, "rg", ["hello"],
              inp=open(os.path.join(base, "u16le"), "rb").read(),
              label="encoding stdin")
    w("ml.txt", "start\nmiddle\nend\n")
    w("ml2.txt", "xx start\nmid\nend yy\n")
    w("ml3.txt", "a\nb\na\nb\n")
    w("ml_u16le", "\ufeffhello\nworld\n".encode("utf-16-le"))
    w("ml_lat", b"caf\xe9\nhello\n")
    w("ml_z.gz", gzip.compress(b"start\nmiddle\nend\n"))
    w("ml_u16.gz", gzip.compress("hello\nworld\n".encode("utf-16-le")))
    w("ml_z.lz4", b'\x04"M\x18`@\x82\x11\x00\x00\x80start\nmiddle\nend\n\x00\x00\x00\x00')
    for args in (["-U", "-n", "start\\nmiddle", "ml.txt"],
                 ["-U", "start\\nmiddle", "ml.txt"],
                 ["-U", "-n", "-o", "start\\nmiddle", "ml.txt"],
                 ["-U", "-o", "-n", "start\\nmid", "ml2.txt"],
                 ["-U", "-c", "a\\nb", "ml3.txt"],
                 ["-U", "--count-matches", "a\\nb", "ml3.txt"],
                 ["-U", "-l", "a\\nb", "ml3.txt"],
                 ["-U", "-n", "a\\nb", "ml3.txt"],
                 ["-U", "-n", "-C1", "a\\nb", "ml3.txt"],
                 ["-U", "--multiline-dotall", "start.*end", "ml.txt"],
                 ["-U", "^middle", "ml.txt"],
                 ["-U", "-v", "-n", "a\\nb", "ml.txt"],
                 ["-U", "-n", "--color=always", "a\\nb", "ml3.txt"],
                 ["-U", "-n", "-r", "X", "a\\nb", "ml3.txt"],
                 ["-U", "-n", "-o", "-r", "X", "a\\nb", "ml3.txt"],
                 ["-U", "-n", "--passthru", "start\\nmiddle", "ml.txt"],
                 ["-U", "-m1", "-n", "a\\nb", "ml3.txt"],
                 ["-U", "-m1", "--count-matches", "a\\nb", "ml3.txt"],
                 ["-U", "-m1", "-n", "--passthru", "a\\nb", "ml3.txt"],
                 ["-U", "-n", "--vimgrep", "a\\nb", "ml3.txt"],
                 ["-U", "--vimgrep", "-o", "a\\nb", "ml3.txt"],
                 ["-U", "-n", "--null-data", "a.b", "nul.dat"],
                 ["-U", "-n", "-z", "start\\nmiddle", "ml_z.gz"],
                 ["-U", "-n", "-E", "utf-16le", "hello\\nworld",
                  "ml_u16le"],
                 ["-U", "-z", "-E", "utf-16le", "-n", "hello\\nworld",
                  "ml_u16.gz"],
                 ["-U", "-n", "-E", "latin1", "caf\xe9\\nhello",
                  "ml_lat"]):
        diff_case(base, "rg", args)
    rr, ro, _ = run([RG, "-U", "-n", "-z", "start\\nmiddle", "ml_z.gz"],
                    base)
    gr, go, _ = run([M, "--mode", "ripgrep", "-U", "-n", "-z",
                     "start\\nmiddle", "ml_z.lz4"], base)
    check(rr == gr and ro == go, "multiline lz4 zip")
    rr, ro, _ = run([RG, "--json", "-U", "-n", "-r", "X", "a\\nb",
                     "ml3.txt"], base)
    gr, go, _ = run([M, "--mode", "ripgrep", "--json", "-U", "-n", "-r",
                     "X", "a\\nb", "ml3.txt"], base)
    rn = [json_strip(json.loads(x)) for x in ro.decode().splitlines()]
    gn = [json_strip(json.loads(x)) for x in go.decode().splitlines()]
    check(rr == gr and rn == gn, "json multiline replacement")
    cfgpath = os.path.join(base, "rgcfg")
    with open(cfgpath, "w") as f:
        f.write("--line-number\n# comment\n\n--color=never\n")
    env = {"RIPGREP_CONFIG_PATH": cfgpath}
    diff_case(base, "rg", ["hello", "root/a.txt"], env=env,
              label="config file")
    diff_case(base, "rg", ["--no-config", "hello", "root/a.txt"], env=env,
              label="no-config")
    rc, out, _ = run([M, "--mode", "ripgrep", "--pcre2-version"], base)
    check(rc == 0 and out.startswith(b"PCRE2 ") and b"JIT" in out,
          "pcre2-version")
    for kind in ("man", "complete-bash", "complete-zsh", "complete-fish"):
        rc, out, _ = run([M, "--mode", "ripgrep", "--generate=" + kind], base)
        check(rc == 0 and len(out) > 0, f"generate {kind}")
    # grep -D/--devices handling on /dev/null (non-blocking device)
    for dv in ("read", "skip"):
        diff_case(base, "grep", ["--devices=" + dv, "hello", "/dev/null"])
        diff_case(base, "grep", ["-D" + dv, "hello", "/dev/null"])
    # multiline edge combinations
    for args in (["-U", "-n", "-v", "--passthru", "start\\nmiddle", "ml.txt"],
                 ["-U", "-n", "-v", "--passthru", "a\\nb", "ml3.txt"],
                 ["-U", "-n", "-x", "a\\nb", "ml3.txt"]):
        diff_case(base, "rg", args)
    diff_case(base, "rg", ["-E", "latin1", "café", "lat.txt"])
    # JSON --stats must not mix human stats into JSON stream
    rr, ro, _ = run([RG, "--json", "--stats", "hello", "root/a.txt"], base)
    gr, go, _ = run([M, "--mode", "ripgrep", "--json", "--stats",
                     "hello", "root/a.txt"], base)
    rn = [json_strip(json.loads(x)) for x in ro.decode().splitlines()]
    gn = [json_strip(json.loads(x)) for x in go.decode().splitlines()]
    check(rr == gr and rn == gn, "json stats output")
    # ignore-file patterns are relative to CWD
    w("igroot/nested/c.txt", "x\n")
    w("rootignore", "igroot/nested/c.txt\n")
    diff_case(base, "rg", ["--ignore-file", "rootignore", "x", "igroot"])
    # corrupt compressed file reports error and exits 2
    w("bad.gz", b"not gzip")
    rr, ro, _ = run([RG, "-z", "hello", "bad.gz"], base)
    gr, go, _ = run([M, "--mode", "ripgrep", "-z", "hello", "bad.gz"], base)
    check(rr == gr == 2 and ro == go == b"", f"corrupt gz rc={rr}/{gr}")
    # empty --files result exits 1
    os.makedirs(os.path.join(base, "emptydir"), exist_ok=True)
    diff_case(base, "rg", ["--files", "emptydir"])
    # interleaved --in/positional ordering
    w("inb.txt", "root/b.txt\n")
    diff_case(base, "rg", ["--in=inb.txt", "hello", "root/a.txt"])
    diff_case(base, "rg", ["--in0=listpaths0", "hello", "root/a.txt"])
    # config file supplying only --mode=ripgrep
    cfg2 = os.path.join(base, "rgcfg2")
    with open(cfg2, "w") as f:
        f.write("--mode=ripgrep\n--line-number\n")
    env2 = {"RIPGREP_CONFIG_PATH": cfg2}
    rc, out, _ = run([M, "hello", "root/a.txt"], base, env=env2)
    rrc, rout, _ = run([RG, "--line-number", "hello", "root/a.txt"], base)
    check(rc == rrc and out == rout, "config-only mode ripgrep")
    rc, out, _ = run([M, "--no-config", "hello", "root/a.txt"], base,
                     env=env2)
    check(rc == 0 and out == b"hello world\nhello hello\n",
          "no-config ignores mode config")


def random_diff(base):
    rng = random.Random(424242)
    tree = os.path.join(base, "rnd")
    os.makedirs(tree)
    words = ["alpha", "beta", "gamma", "delta", "hello", "world",
             "needle", "haystack", "foo", "bar", "x", "HELLO", "a_b", "123"]
    dirs = []
    for d in range(6):
        dp = os.path.join(tree, f"d{d}")
        os.makedirs(dp)
        dirs.append(dp)
    for i in range(60):
        ext = rng.choice([".txt", ".c", ".py", ".log", ".md", ""])
        lines = []
        for _ in range(rng.randint(0, 40)):
            if rng.random() < 0.15:
                lines.append("")
            else:
                lines.append(" ".join(rng.choice(words)
                                      for _ in range(rng.randint(1, 8))))
        data = "\n".join(lines)
        if lines and rng.random() < 0.85:
            data += "\n"
        if rng.random() < 0.08:
            pos = len(data) // 2
            data = data[:pos] + "\r\n" + data[pos:]
        if rng.random() < 0.05:
            data = data.replace("hello", "hel_lo", 1)
        p = os.path.join(rng.choice(dirs), f"f{i}{ext}")
        with open(p, "wb") as f:
            f.write(data.encode("latin1"))
    with open(os.path.join(tree, ".gitignore"), "w") as f:
        f.write("*.log\n!keep.log\n")
    os.makedirs(os.path.join(tree, ".git"), exist_ok=True)
    open(os.path.join(tree, ".hidden.txt"), "w").write("hello hidden\n")

    gpatterns = ["hello", "HELLO", "needle", "foo", "he.lo", "h[a-z]llo",
                 "hello\\|foo", "h\\+ello", "hel+o", "\\(hello\\)",
                 "^hello", "world$", "\\<hello\\>", ""]
    rpatterns = ["hello", "HELLO", "needle", "foo", "he.lo", "h[a-z]llo",
                 "hello|foo", "hel+o", "(hello)", "^hello", "world$",
                 "\\bhello\\b"]
    gopts = [[], ["-i"], ["-v"], ["-n"], ["-b"], ["-c"], ["-l"], ["-L"],
             ["-o"], ["-w"], ["-x"], ["-F"], ["-E"], ["-q"], ["-m", "2"],
             ["-A", "1"], ["-B", "1"], ["-C", "1"], ["-n", "-C1"], ["-a"],
             ["-H"], ["-h"], ["-e", "hello"], ["-F", "-w"], ["-F", "-x"],
             ["-r", "--color=always"]]
    ropts = [[], ["-i"], ["-S"], ["-v"], ["-n"], ["--column"], ["-b"],
             ["-c"], ["--count-matches"], ["-l"], ["-o"], ["-w"], ["-x"],
             ["-F"], ["-q"], ["-m", "2"], ["-A", "1"], ["-C", "1"],
             ["-n", "-C1"], ["-a"], ["-H"], ["-I"], ["--hidden"],
             ["--no-ignore"], ["-u"], ["-g", "*.txt"], ["-t", "c"],
             ["-d", "2"], ["--crlf"], ["-M", "5"], ["--passthru"],
             ["--color=always", "-n"]]
    for it in range(180):
        mode = "grep" if rng.random() < 0.45 else "rg"
        if mode == "grep":
            opts = list(rng.choice(gopts))
            if "-r" not in opts:
                opts = ["-r"] + opts
            pat = rng.choice(gpatterns)
            if "-e" in opts:
                args = opts + ["rnd"]
            else:
                args = opts + [pat, "rnd"]
            diff_case(base, "grep", args, label=f"rand{it} {args}")
        else:
            opts = list(rng.choice(ropts))
            pat = rng.choice(rpatterns)
            args = opts + [pat, "rnd"]
            diff_case(base, "rg", args, label=f"rand{it} {args}")



def test_locale_utf8(base):
    """Differential tests for LC_ALL=C.UTF-8 grep semantics."""
    global TOTAL
    e = {"LC_ALL": "C.UTF-8"}
    write_file(base, "loc/utf.txt",
               "éa Éb αβ 123 中文 a_b a\u00a0b a\u2003b e\u0301\n".encode())
    write_file(base, "loc/mixed.txt",
               "Straße STRASSE ẞ ß ı I i İ\n".encode())
    write_file(base, "loc/invalid.txt", b"abc\xffdef\nzzz\n")
    write_file(base, "loc/high.txt", b"\xf4\x90\x80\x80\ny\n")
    write_file(base, "loc/surrogate.txt", b"\xed\xa0\x80\nx\n")

    def ldiff(args, inp=None, label=None):
        global TOTAL
        TOTAL += 1
        try:
            rr, ro, re_ = run([GREP] + args, base, inp=inp, env=e)
            gr, go, ge = run([M] + args, base, inp=inp, env=e)
        except subprocess.TimeoutExpired:
            fail(f"locale timeout {args}")
            return
        import re as _re
        ren = _re.sub(rb"(?m)^(?:[^\n:]*/)?grep:", b"mtgrep:", re_)
        if (rr, ro, ren) != (gr, go, ge):
            fail(f"locale {label or ' '.join(args)} ref={(rr, ro, ren)!r} "
                 f"got={(gr, go, ge)!r}")

    patterns = [
        ".", "[[:alpha:]]", "[[:alnum:]]", "[[:lower:]]", "[[:upper:]]",
        "[[:space:]]", "[[:punct:]]", "[[:print:]]", "[[:graph:]]",
        "[[:digit:]]", "\\w", "\\W", "\\s", "\\S", "\\b", "\\<", "\\>",
        "[é]", "[^é]", "[éÉ]", "[α-ω]", "中文", "α+", "σ+", "é|a",
        "\\<中文\\>", "\\b中文\\b", "\\w+", "\\x{3b1}", "\\u03b1",
        "x{3b1}", "[[:word:]]",
    ]
    opts = [[], ["-o"], ["-i"], ["-i", "-o"], ["-w"], ["-n"], ["-b"],
            ["--color=always"], ["-c"], ["-v"]]
    content = "éa Éb αβ 123 中文 a_b\n".encode()
    for pat in patterns:
        for opt in opts:
            if pat == "[[:word:]]":
                continue
            ldiff(opt + [pat], inp=content)

    # Error messages for invalid classes / collation characters.
    for pat in ["[[:word:]]", "[α-ω]"]:
        ldiff([pat], inp=content)
    for inp in [b"abc\xffdef\nzzz\n", b"\xf4\x90\x80\x80\ny\n",
                b"\xed\xa0\x80\nx\n", b"\xc0\xaf\nok\n"]:
        for args in [["abc"], ["-v", "abc"], ["."], ["-o", "."],
                     ["-v", "."], ["-c", "abc"], ["-l", "abc"]]:
            ldiff(args, inp=inp)

    # Case folding and locale classification.
    content2 = "Straße STRASSE ẞ ß ı I i İ\n".encode()
    for pat in ["[[:lower:]]", "[[:upper:]]", "[a-z]", "[A-Z]", "[É]",
                "i", "I", "ß"]:
        for opt in [["-i", "-o"], ["-o"], ["-i"], ["-w"]]:
            ldiff(opt + [pat], inp=content2)

    # Locale class/space behavior under NBSP and em-space.
    content3 = "a\u00a0b a\u2003b a\tb a b e\u0301\n".encode()
    for pat in ["[[:space:]]", "\\s", "[[:print:]]", "[[:graph:]]",
                "[[:punct:]]", "\\w", "\\W", "[a-z]"]:
        for opt in [[], ["-o"], ["-i", "-o"]]:
            ldiff(opt + [pat], inp=content3)

    # File inputs with invalid UTF-8.
    for path, pats in [("loc/invalid.txt", ["abc", "."]),
                       ("loc/high.txt", ["y"]),
                       ("loc/surrogate.txt", ["x"])]:
        for pat in pats:
            ldiff([pat, path])
            ldiff(["-v", pat, path])


def test_locale_collating(base):
    """Differential tests for locale collating/equivalence and ranges."""
    global TOTAL
    try:
        avail = set(subprocess.run(["locale", "-a"], stdout=subprocess.PIPE)
                    .stdout.decode(errors="ignore").split())
    except Exception:
        avail = {"C"}
    locales = [l for l in ["C", "C.utf8", "C.UTF-8", "en_US.utf8",
                           "zh_CN.utf8"] if l in avail]
    if "C" not in locales:
        locales.insert(0, "C")
    content = ("a A å Å ä Ä æ Æ e E é É è È ê Ê α Α β Β σ Σ ς ω Ω "
               "ı I i İ ß ẞ 0 1 abc xyz _- . !@#\n").encode()
    patterns = [
        "[[=a=]]", "[[=A=]]", "[[=e=]]", "[[=é=]]", "[[=α=]]",
        "[[=0=]]", "[[=a=][=e=]]", "[[.a.]]", "[[.é.]]",
        "[[.a.]-[.z.]]", "[[.a.]-[.f.]]", "[[=a=]-[=e=]]",
        "[[.-.]-[.z.]]", "[a-z]", "[A-Z]", "[α-ω]", "[é-ê]",
        "[é-z]", "[a-é]", "[z-a]", "[ω-α]", "[^a-z]",
        "[a\\-z]", "[[:alpha:]]", "[[:upper:]]", "[[:digit:]]",
        "^[a-z][[:digit:]]", "([a-z])[[:digit:]]", "[[=a=]]*",
    ]
    opts = [[], ["-o"], ["-i", "-o"], ["-w"], ["-x"], ["-v"], ["-c"],
            ["-E"], ["-E", "-o"]]
    import re as _re
    for loc in locales:
        env = {"LC_ALL": loc}
        for pat in patterns:
            for opt in opts:
                TOTAL += 1
                rr, ro, re_ = run([GREP] + opt + [pat], base,
                                  inp=content, env=env)
                gr, go, ge = run([M] + opt + [pat], base,
                                 inp=content, env=env)
                re_ = _re.sub(rb"(?m)^(?:[^\n:]*/)?grep:", b"mtgrep:", re_)
                if (rr, ro, re_) != (gr, go, ge):
                    fail(f"collate {loc} {opt} {pat} "
                         f"ref={(rr, ro, re_)!r} got={(gr, go, ge)!r}")


def test_multiline_replace_edges(base):
    """Exact differential coverage for active multiline replace edge cases."""
    import json

    d = "mlp"
    files = {
        "a.txt": b"aa aa\n",
        "b.txt": b"PRE aa\nmid\ncc POST aa\nNEXT\n",
        "nonl.txt": b"aa\nbb",
        "nul.dat": b"aa\x00bb\x00X\x00cc\x00",
        "crlf.txt": b"aa\r\nbb\r\nX\r\ncc\r\n",
    }
    for name, data in files.items():
        write_file(base, f"{d}/{name}", data)

    def scrub(obj):
        if isinstance(obj, dict):
            return {k: scrub(v) for k, v in obj.items()
                    if k not in ("elapsed", "elapsed_total")}
        if isinstance(obj, list):
            return [scrub(v) for v in obj]
        return obj

    def norm_json(b):
        out = []
        for line in b.splitlines():
            try:
                out.append(json.dumps(scrub(json.loads(line)),
                                      sort_keys=True).encode())
            except Exception:
                out.append(line)
        return b"\n".join(out)

    def mldiff(fn, pat, repl, flags, json_mode=False):
        global TOTAL
        TOTAL += 1
        ff = list(flags) + (["--json"] if json_mode else [])
        args = ff + ["-r", repl, pat, f"{d}/{fn}"]
        rr, ro, _ = run([RG] + args, base)
        gr, go, _ = run([M, "--mode", "ripgrep"] + args, base)
        if json_mode:
            ro, go = norm_json(ro), norm_json(go)
        if (rr, ro) != (gr, go):
            fail(f"mlp {fn} {pat!r} {repl!r} {ff!r} rc={rr}/{gr} "
                 f"ref={ro[:220]!r} got={go[:220]!r}")

    pats = [r"aa\nbb", r"^aa|^cc", r"(\w+)\n(\w+)", r"\s", r"aa$"]
    repls = ["R1\nR2", "", "[$1:$2]"]
    flagsets = [
        ["-U", "-n", "--column", "-b"],
        ["-U", "-n", "-o", "--column", "-b"],
        ["-U", "-n", "-v", "--passthru"],
        ["-U", "-n", "--color=always"],
        ["-U", "-n", "-m1"],
        ["-U", "-n", "-C1"],
    ]
    for fn in ("a.txt", "b.txt", "nonl.txt"):
        for pat in pats:
            for repl in repls:
                for fl in flagsets:
                    mldiff(fn, pat, repl, fl)
    # max-columns / preview inclusive of CRLF replacement bytes
    for fn in ("a.txt", "b.txt"):
        for pat in (r"\s", r"^aa|^cc", r"aa\n"):
            for repl in (r"R1\r\nR2", "R1\nR2", ""):
                for fl in (["-U", "-n", "--max-columns=5"],
                           ["-U", "-n", "--max-columns=5",
                            "--max-columns-preview"]):
                    mldiff(fn, pat, repl, fl)
    # trim, null-data, crlf, JSON, no trailing newline
    for fn, pat in (("a.txt", "^aa|^cc"), ("b.txt", "^aa|^cc"),
                    ("b.txt", "aa$"), ("nonl.txt", "^bb")):
        for repl in ("", "X"):
            mldiff(fn, pat, repl, ["-U", "-n", "--trim"])
    for pat in ("^cc", "^aa|^cc", "aa$"):
        for repl in ("X", "R1\nR2"):
            mldiff("nul.dat", pat, repl, ["-U", "-n", "--null-data"])
    for pat in ("aa$", "^aa|^cc", r"aa\n"):
        for repl in ("X", "R1\r\nR2"):
            mldiff("crlf.txt", pat, repl, ["-U", "-n", "--crlf"])
    for fn in ("a.txt", "b.txt"):
        for pat in (r"aa\n", r"(\w+)\n(\w+)", r"\s"):
            for repl in (r"R1\nR2", "", "X"):
                for fl in (["-U", "-n"], ["-U", "-n", "-m1"],
                           ["-U", "-n", "-v", "--passthru"]):
                    mldiff(fn, pat, repl, fl, json_mode=True)



def test_leftmost_longest_fallback(base):
    """Differential tests for POSIX leftmost-longest -o/-w/backref paths."""
    def lldiff(args, inp, env=None, label=None):
        global TOTAL
        TOTAL += 1
        rr, ro, re_ = run([GREP] + args, base, inp=inp, env=env)
        gr, go, ge = run([M] + args, base, inp=inp, env=env)
        if (rr, ro, re_) != (gr, go, ge):
            fail(f"ll {label or ' '.join(args)} ref={(rr, ro, re_)!r} "
                 f"got={(gr, go, ge)!r}")

    contents = [
        b"192.168.1.1 10.0.0.1\n", b"a.b.c\n", b"abab aa ab\n",
        b"abcabc abcd\n", b"zz aa z aa\n", b"x-y-z a b c\n",
        b"foo foobar barfoo\n", b"aaaa abab ababab\n",
    ]
    patterns = [
        ".\\{1,2\\}", ".\\{1,3\\}", "a\\|ab\\|abc",
        "\\(a\\|ab\\)\\(b*\\)", "\\(.\\|..\\)\\1",
        "\\(a\\|aa\\)b*", "\\(.\\)\\1", "\\(a\\+\\)\\1",
        "\\(foo\\|foobar\\)", "\\(a\\|b\\)*",
        "a\\{1,3\\}", "[a-z]\\+",
    ]
    opts = [
        ["-o", "-w"], ["-w"], ["-o"], ["-o", "-b"],
        ["-o", "--color=always"], ["-w", "--color=always"],
        ["-w", "-i", "-o"], ["-o", "-n"], ["-c"],
    ]
    for c in contents:
        for pat in patterns:
            for opt in opts:
                lldiff(opt + [pat], inp=c)

    # Under UTF-8 locale, -i + -w must not be defeated by ASCII prefilters
    # or byte-level word checks.
    utf = "AÉ Aé aé É é Aé Éa αβ ΑΒ\n".encode()
    for pat in ["é", "[é]", "é\\+", "αβ", "\\w\\+"]:
        for opt in [["-o", "-w"], ["-w"], ["-o"], ["-o", "-w", "-i"],
                    ["-o", "--color=always"], ["-o", "-w", "-b"]]:
            lldiff(opt + [pat], utf, env={"LC_ALL": "C.UTF-8"})

    # C locale: high-byte bracket expressions are byte classes.
    high = b"\xc3\xa9\xc3\xa9 \xc3\n"
    for pat in ["[é]\\+", "[é]", "[\\xc3]"]:
        lldiff(["-o", "-w", pat], high)



def test_grep_cli_compat(base):
    """GNU grep 3.12 CLI compatibility (options, errors, abbreviations)."""
    def cli_norm(x):
        x = re.sub(rb"(?m)^(?:[^\n:]*/)?grep:", b"mtgrep:", x)
        x = x.replace(b"Usage: grep", b"Usage: mtgrep")
        x = x.replace(b"Try 'grep --help'", b"Try 'mtgrep --help'")
        x = x.replace(b"grep (GNU grep) 3.12", b"mtgrep 1.0.0")
        return x

    d = "cli"
    w = lambda rel, data: write_file(base, d + "/" + rel, data)
    w("a.txt", b"a\r\nb\nA\nfoo bar\n\tindent\n")
    w("b.txt", b"foo\na\n")
    w("bin.dat", b"a\x00b\n")
    w("sub/c.txt", b"a\n")
    w("pats", b"a\nb\n")

    def cli_diff(args, inp=b"", label=None):
        global TOTAL
        TOTAL += 1
        g = run([GREP] + args, os.path.join(base, d), inp=inp)
        m = run([M] + args, os.path.join(base, d), inp=inp)
        gn = (g[0], cli_norm(g[1]), cli_norm(g[2]))
        mn = (m[0], cli_norm(m[1]), cli_norm(m[2]))
        if gn != mn:
            fail(f"cli {label or ' '.join(args)} ref={gn!r} got={mn!r}")

    cases = [
        ["-y", "a", "a.txt"], ["-yfoo", "a", "a.txt"],
        ["--no-ignore-case", "a", "a.txt"],
        ["--no-ignore-case", "-i", "a", "a.txt"],
        ["-i", "--no-ignore-case", "a", "a.txt"],
        ["--no-ignore", "a", "a.txt"],
        ["--fixed-regexp", "a", "a.txt"],
        ["--silent", "a", "missing"],
        ["-U", "a", "a.txt"], ["--binary", "a", "a.txt"],
        ["--line-buffered", "a", "a.txt"],
        ["--line-buffered=x", "a", "a.txt"],
        ["--no-ignore-case=1", "a", "a.txt"],
        ["-Ufoo", "a", "a.txt"],
        ["--binary-files=text", "a", "bin.dat"],
        ["--binary-files=binary", "a", "bin.dat"],
        ["--binary-files=without-match", "a", "bin.dat"],
        ["--binary-files=nope", "a", "a.txt"],
        ["-r", "a", "sub"],
        ["-d", "recurse", "a", "sub"], ["-d", "skip", "a", "sub"],
        ["--directories=nope", "a", "a.txt"],
        ["-D", "read", "a", "a.txt"], ["--devices=nope", "a", "a.txt"],
        ["--color=always", "a", "a.txt"], ["--colour=always", "a", "a.txt"],
        ["--color=nope", "a", "a.txt"],
        ["--label=LBL", "a", "-"], ["--exclude-from=nofile", "a", "."],
        ["-C", "1", "--group-separator=XX", "a", "a.txt"],
        ["-m", "1", "a", "a.txt"], ["-m", "-1", "a", "a.txt"],
        ["-a123", "a", "a.txt"], ["-123a", "a", "a.txt"],
        ["-A", "1", "a", "a.txt"], ["-C1", "a", "a.txt"],
        ["--context=1", "a", "a.txt"], ["--context=x", "a", "a.txt"],
        ["-m", "-1", "a", "a.txt"], ["-m", "x", "a", "a.txt"],
        ["-m", "0", "a", "a.txt"],
        ["--line", "a", "a.txt"], ["--line=1", "a", "a.txt"],
        ["--col=never", "a", "a.txt"], ["--colo=always", "a", "a.txt"],
        ["--co", "a", "a.txt"], ["--no-", "a", "a.txt"],
        ["--f=1", "a", "a.txt"], ["--foo"], ["-Q"],
        ["--unix-byte-offsets", "a", "a.txt"], ["--mmap", "a", "a.txt"],
        ["--no-mmap", "a", "a.txt"], ["-u", "a", "a.txt"],
        ["-d"], ["-D"], ["-m"], ["--label"], ["-f"], ["-e"],
        ["--regexp"], ["--file"], ["--binary-files"], ["--color="],
        ["--include"], ["--exclude"], ["--exclude-from"],
        ["--exclude-dir"], ["--directories"], ["--devices"],
        ["--group-separator"], ["--context"], ["--colour"],
        ["--help"], ["--version"], ["-V"],
    ]
    for args in cases:
        inp = b"a\n" if "-" in args else b""
        cli_diff(args, inp=inp)

    # --line-buffered must flush each matching line before stdin EOF.
    def flushed_before_eof(tool):
        env = os.environ.copy()
        env["LC_ALL"] = "C"
        p = subprocess.Popen([tool, "--line-buffered", "a"],
                             cwd=os.path.join(base, d),
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, env=env)
        try:
            p.stdin.write(b"a\n")
            p.stdin.flush()
            ready, _, _ = select.select([p.stdout], [], [], 2.0)
            if not ready:
                return False, b""
            line = p.stdout.readline()
            return line == b"a\n", line
        finally:
            try:
                p.stdin.close()
            except OSError:
                pass
            try:
                p.wait(timeout=2)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()

    for tool, name in ((GREP, "grep"), (M, "mtgrep")):
        ok, got = flushed_before_eof(tool)
        check(ok, f"line-buffered flush {name}: got={got!r}")


def test_fd_pressure(base):
    """Low RLIMIT_NOFILE + high -j must cap workers and avoid EMFILE."""
    import resource as _res
    d = "fdp"
    for i in range(80):
        sub = f"dir{i % 8}/sub{i % 3}"
        write_file(base, f"{d}/{sub}/f{i}.txt", f"needle {i}\n")
    write_file(base, f"{d}/.gitignore", "skip*\n")
    write_file(base, f"{d}/skip-me.txt", "needle hidden\n")
    cwd = os.path.join(base, d)
    cmd = [M, "--color=never", "--mode", "ripgrep", "-n", "needle", "."]
    base_rc, base_out, base_err = run(cmd, cwd)
    check(base_rc == 0, f"fd pressure baseline rc={base_rc}")

    def lower_fds(n):
        _res.setrlimit(_res.RLIMIT_NOFILE, (n, n))

    for limit, jobs in ((64, 64), (24, 64)):
        env = os.environ.copy()
        env["LC_ALL"] = "C"
        p = subprocess.run(cmd[:1] + ["-j", str(jobs)] + cmd[1:], cwd=cwd,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           env=env, timeout=60,
                           preexec_fn=lambda n=limit: lower_fds(n))
        check(p.returncode == base_rc and
              sorted(p.stdout.splitlines()) == sorted(base_out.splitlines())
              and p.stderr == base_err,
              f"fd pressure limit={limit} j={jobs}: rc={p.returncode} "
              f"lines={len(p.stdout.splitlines())}/{len(base_out.splitlines())} "
              f"err={p.stderr!r}")


def test_memory_zip_limits(base):
    """Multiline/encoding capture limits and decompression bomb limits."""
    import gzip
    d = "memlim"
    text = b"hello world\n" * 400
    write_file(base, f"{d}/big.txt", text)
    write_file(base, f"{d}/nomatch.txt", b"abcdefghij\n" * 400)
    with gzip.open(os.path.join(base, d, "bomb.gz"), "wb") as f:
        f.write(b"abcdefghij\n" * 400)

    def run_env(args, extra):
        env = os.environ.copy()
        env.update(extra)
        return subprocess.run([M] + args, cwd=base, env=env,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              timeout=30)

    txt = f"{d}/big.txt"
    gz = f"{d}/bomb.gz"

    p = run_env(["--mode", "ripgrep", "-U", "hello", txt],
                {"MTGREP_MAX_CAPTURE_BYTES": "1024"})
    check(p.returncode == 2 and b"exceeds limit" in p.stderr and
          p.stdout == b"",
          f"multiline capture limit: rc={p.returncode} out={p.stdout[:80]!r} "
          f"err={p.stderr!r}")

    p = run_env(["--mode", "ripgrep", "-U", "hello", txt],
                {"MTGREP_MAX_CAPTURE_BYTES": "8192"})
    check(p.returncode == 0 and p.stdout.count(b"hello world") == 400,
          f"multiline within capture limit: rc={p.returncode}")

    p = run_env(["--mode", "ripgrep", "-U", "--max-bytes", "20", "hello",
                 txt], {"MTGREP_MAX_CAPTURE_BYTES": "1024"})
    check(p.returncode == 0 and b"exceeds limit" not in p.stderr,
          f"multiline max-bytes soft truncation: rc={p.returncode} "
          f"err={p.stderr!r}")

    p = run_env(["--mode", "ripgrep", "-z", "nomatch", gz],
                {"MTGREP_MAX_DECOMPRESS_BYTES": "1024"})
    check(p.returncode == 2 and b"decompressed data exceeds limit" in p.stderr,
          f"zip decompress limit: rc={p.returncode} err={p.stderr!r}")

    p = run_env(["--mode", "ripgrep", "-U", "-z", "nomatch", gz],
                {"MTGREP_MAX_DECOMPRESS_BYTES": "1024"})
    check(p.returncode == 2 and b"decompressed data exceeds limit" in p.stderr,
          f"multiline zip decompress limit: rc={p.returncode} "
          f"err={p.stderr!r}")

    p = run_env(["--mode", "ripgrep", "-z", "nomatch", gz],
                {"MTGREP_MAX_DECOMPRESS_BYTES": "8192"})
    check(p.returncode == 1 and p.stderr == b"",
          f"zip within decompress limit: rc={p.returncode} err={p.stderr!r}")


def test_compat_edges(base):
    """Non-UTF-8 paths/content, >PATH_MAX dirfd chains, DT_UNKNOWN, errors."""
    d = "edge"
    os.makedirs(os.path.join(base, d), exist_ok=True)
    raw_dir = os.fsencode(os.path.join(base, d))
    nuf = os.path.join(raw_dir, b"nuf_\xff.txt")
    with open(nuf, "wb") as f:
        f.write(b"needle nonutf8\n")
    inv = os.path.join(base, d, "invalid.bin")
    with open(inv, "wb") as f:
        f.write(b"needle \xff\xfe\n")
    env = os.environ.copy()
    env["LC_ALL"] = "C"
    p = subprocess.run([os.fsencode(M), b"--color=never", b"needle",
                        b"edge/nuf_\xff.txt"], cwd=base, env=env,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       timeout=30)
    check(p.returncode == 0 and p.stdout == b"needle nonutf8\n",
          f"non-UTF8 path grep: rc={p.returncode} out={p.stdout!r} err={p.stderr!r}")
    p = subprocess.run([os.fsencode(M), b"--mode", b"ripgrep", b"-n",
                        b"needle", b"edge/nuf_\xff.txt"], cwd=base, env=env,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       timeout=30)
    check(p.returncode == 0 and b"needle nonutf8" in p.stdout,
          f"non-UTF8 path ripgrep: rc={p.returncode} out={p.stdout!r}")
    e = env.copy(); e["LC_ALL"] = "C.UTF-8"
    r = subprocess.run([M, "--color=never", "needle", inv], cwd=base, env=e,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       timeout=30)
    check(r.returncode == 0 and b"binary file matches" in r.stderr,
          f"invalid UTF-8 content grep: rc={r.returncode} err={r.stderr!r}")
    r = subprocess.run([M, "--mode", "ripgrep", "--color=never", "-n",
                        "needle", inv], cwd=base, env=e,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       timeout=30)
    check(r.returncode == 0,
          f"invalid UTF-8 content ripgrep: rc={r.returncode} err={r.stderr!r}")

    bd = os.path.join(base, "edge_bin")
    os.makedirs(bd, exist_ok=True)
    bfiles = {
        "b1": b"aa\x00bb\n",
        "b2": b"\x00\n",
        "b3": b"foo\x00bar\nbaz\n",
        "b4": b"abc\x00def",
    }
    for name, data in bfiles.items():
        write_file(bd, name, data)
    rpats = ["", "aa", "^$", "nomatch"]
    rflags = [[], ["-v"], ["--passthru"], ["-v", "--passthru"],
              ["-a", "--passthru"], ["-I"], ["-o"], ["-c"], ["-l"],
              ["-U"], ["-U", "--passthru"], ["-U", "-v", "--passthru"]]
    for name in ("b1", "b2", "b3", "b4"):
        rel = f"edge_bin/{name}"
        for pat in rpats:
            for fl in rflags:
                args = fl + ["--", pat, rel]
                rr, ro, re_ = run([RG] + args, base)
                gr, go, ge = run([M, "--mode", "ripgrep"] + args, base)
                check(rr == gr and ro == go and re_ == ge,
                      f"binary rg {rel} pat={pat!r} fl={fl}: rc={rr}/{gr} "
                      f"out={ro[:80]!r}/{go[:80]!r} err={re_!r}/{ge!r}")
    for name in ("b1", "b3"):
        rel = f"edge_bin/{name}"
        for fl in ([], ["-I"], ["-c"], ["-l"], ["-o"]):
            args = fl + ["--", "aa", rel]
            rr, ro, re_ = run([GREP] + args, base)
            gr, go, ge = run([M] + args, base)
            re_norm = re.sub(rb"(?m)^[^:\n]*grep: ", b"TOOL: ", re_)
            ge_norm = re.sub(rb"(?m)^[^:\n]*grep: ", b"TOOL: ", ge)
            check(rr == gr and ro == go and re_norm == ge_norm,
                  f"binary grep {rel} fl={fl}: rc={rr}/{gr} "
                  f"out={ro[:80]!r}/{go[:80]!r} err={re_!r}/{ge!r}")

    deep_root = tempfile.mkdtemp(prefix="mtgrep-deep-", dir=base)
    dfd = os.open(deep_root, os.O_RDONLY | os.O_DIRECTORY)
    parts = []
    for i in range(28):
        name = (f"d{i:02d}" + "x" * 148)[:151]
        os.mkdir(name, dir_fd=dfd)
        nfd = os.open(name, os.O_RDONLY | os.O_DIRECTORY, dir_fd=dfd)
        os.close(dfd)
        dfd = nfd
        parts.append(name)
    with os.fdopen(os.open("leaf.txt",
                           os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644,
                           dir_fd=dfd), "w") as f:
        f.write("deep needle\n")
    os.close(dfd)
    deep_leaf = os.path.join(deep_root, *parts, "leaf.txt")
    deep_dir = os.path.join(deep_root, *parts)
    check(len(deep_leaf) > 4096, f"deep path len={len(deep_leaf)}")
    r = subprocess.run([M, "--color=never", "deep needle", deep_leaf],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       timeout=30)
    check(r.returncode == 0 and r.stdout == b"deep needle\n" and not r.stderr,
          f"long path single: rc={r.returncode} err={r.stderr[:80]!r}")
    r = subprocess.run([M, "--mode", "ripgrep", "-n", "deep needle", deep_dir],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       timeout=30)
    check(r.returncode == 0 and b"deep needle" in r.stdout and not r.stderr,
          f"long path recursive: rc={r.returncode} err={r.stderr[:80]!r}")
    subprocess.run(["rm", "-rf", deep_root], check=False)

    shim_src = r'''
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <dirent.h>
struct ld64 { unsigned long long ino; long long off; unsigned short reclen;
              unsigned char type; char name[]; };
long syscall(long number, ...) {
    va_list ap; va_start(ap, number);
    long a1 = va_arg(ap, long), a2 = va_arg(ap, long), a3 = va_arg(ap, long);
    va_end(ap);
    static long (*real_fn)(long,...);
    if (!real_fn) real_fn = dlsym(RTLD_NEXT, "syscall");
    long r = real_fn(number, a1, a2, a3);
#ifdef SYS_getdents64
    if (number == SYS_getdents64 && r > 0 && getenv("MTGREP_TEST_DT_UNKNOWN")) {
        char *buf = (char *)(long)a2;
        long pos = 0;
        while (pos + 19 <= r) {
            struct ld64 *d = (struct ld64 *)(buf + pos);
            if (!d->reclen) break;
            d->type = DT_UNKNOWN;
            pos += d->reclen;
        }
    }
#endif
    return r;
}
static int fail_name(const char *path) {
    const char *n = getenv("MTGREP_TEST_FAIL_NAME");
    if (!n || !*n || !path) return 0;
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    return strcmp(b, n) == 0;
}
static int fail_name(const char *path);
int openat(int dirfd, const char *path, int flags, ...) {
    if (fail_name(path)) {
        const char *e = getenv("MTGREP_TEST_FAIL_ERRNO");
        errno = (e && atoi(e)) ? atoi(e) : EACCES;
        return -1;
    }
    static int (*real_openat)(int,const char*,int,...);
    if (!real_openat) real_openat = dlsym(RTLD_NEXT, "openat");
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, int); va_end(ap);
    }
    return real_openat(dirfd, path, flags, mode);
}
int __openat_2(int dirfd, const char *path, int flags) {
    return openat(dirfd, path, flags);
}
'''
    shim_c = os.path.join(base, "edge_shim.c")
    shim_so = os.path.join(base, "edge_shim.so")
    with open(shim_c, "w") as f:
        f.write(shim_src)
    cc = shutil.which("cc") or shutil.which("gcc")
    if cc:
        cp = subprocess.run([cc, "-shared", "-fPIC", "-O2", "-o", shim_so,
                             shim_c, "-ldl"], stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE)
        check(cp.returncode == 0, f"shim compile: {cp.stderr!r}")
        if cp.returncode == 0:
            dt = os.path.join(base, "edge_dt")
            os.makedirs(os.path.join(dt, "sub"), exist_ok=True)
            write_file(dt, "a.txt", "needle a\n")
            write_file(dt, "sub/b.txt", "needle b\n")
            base_cmd = [M, "--mode", "ripgrep", "--color=never", "-n",
                        "needle", "."]
            brc, bo, be = run(base_cmd, dt)
            env_dt = env.copy()
            env_dt["LD_PRELOAD"] = shim_so
            env_dt["MTGREP_TEST_DT_UNKNOWN"] = "1"
            p = subprocess.run(base_cmd, cwd=dt, env=env_dt,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                               timeout=30)
            check(p.returncode == brc and
                  sorted(p.stdout.splitlines()) == sorted(bo.splitlines()) and
                  p.stderr == be,
                  f"DT_UNKNOWN: rc={p.returncode}/{brc} out={p.stdout!r}/{bo!r} "
                  f"err={p.stderr!r}")

            for fname, eno, needle in (("denied.txt", 13, b"Permission denied"),
                                        ("gone.txt", 2, b"No such file")):
                ed = os.path.join(base, "edge_err_" + fname)
                os.makedirs(ed, exist_ok=True)
                write_file(ed, "good.txt", "needle good\n")
                write_file(ed, fname, "needle bad\n")
                e = env_dt.copy()
                e.pop("MTGREP_TEST_DT_UNKNOWN", None)
                e["MTGREP_TEST_FAIL_NAME"] = fname
                e["MTGREP_TEST_FAIL_ERRNO"] = str(eno)
                p = subprocess.run([M, "--mode", "ripgrep", "--color=never",
                                    "-n", "needle", "."], cwd=ed, env=e,
                                   stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, timeout=30)
                check(p.returncode != 0 and needle in p.stderr and
                      b"needle good" in p.stdout,
                      f"open error {fname}: rc={p.returncode} "
                      f"out={p.stdout!r} err={p.stderr!r}")




def test_stress_pipeline(base):
    """Slow consumer / closed pipe / signals / threaded queue cleanup stress."""
    global TOTAL
    d = os.path.join(base, "stress")
    os.makedirs(d, exist_ok=True)
    big = os.path.join(d, "big.txt")
    with open(big, "w") as f:
        for i in range(50000):
            f.write(f"hello world line {i}\n")
    # Slow consumer: output exceeds pipe buffer; read small chunks with pauses.
    for mode_args in (["--mode", "ripgrep"], []):
        cmd = [M] + mode_args + ["--color=never", "hello", big]
        rr, ro, _ = run(cmd, base)
        p = subprocess.Popen(cmd, cwd=base, stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL,
                             env={**os.environ, "LC_ALL": "C"})
        chunks = []
        while True:
            chunk = p.stdout.read(1024)
            if not chunk:
                break
            chunks.append(chunk)
            time.sleep(0.0002)
        try:
            rc = p.wait(timeout=10)
        except subprocess.TimeoutExpired:
            p.kill()
            rc = None
        p.stdout.close()
        check(rc == 0 and b"".join(chunks) == ro,
              f"slow consumer {mode_args}: rc={rc} bytes={sum(map(len, chunks))}")

    # Early-closed pipe on recursive/threaded output must not hang/crash.
    for mode_args in (["--mode", "ripgrep"], ["-r"]):
        cmd = [M] + mode_args + ["--color=never", "hello", d]
        p = subprocess.Popen(cmd, cwd=base, stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL,
                             env={**os.environ, "LC_ALL": "C"})
        try:
            p.stdout.read(128)
        finally:
            p.stdout.close()
        try:
            rc = p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            rc = None
        check(rc in (0, 1, 2), f"closed pipe {mode_args}: rc={rc}")

    # SIGTERM while blocked writing a full pipe must terminate promptly.
    for sig in (signal.SIGTERM, signal.SIGINT):
        cmd = [M, "--mode", "ripgrep", "--color=never", "hello", big]
        p = subprocess.Popen(cmd, cwd=base, stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL,
                             env={**os.environ, "LC_ALL": "C"})
        time.sleep(0.03)
        p.send_signal(sig)
        try:
            rc = p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            rc = None
        try:
            p.stdout.close()
        except Exception:
            pass
        check(rc is not None and rc not in (-signal.SIGSEGV, -signal.SIGABRT),
              f"signal {sig} writer: rc={rc}")

    # SIGTERM while blocked reading stdin (both modes).
    for cmd in ([M, "--mode", "ripgrep", "hello", "-"],
                [M, "hello", "-"]):
        p = subprocess.Popen(cmd, cwd=base, stdin=subprocess.PIPE,
                             stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL,
                             env={**os.environ, "LC_ALL": "C"})
        time.sleep(0.03)
        p.send_signal(signal.SIGTERM)
        try:
            rc = p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            rc = None
        try:
            p.stdin.close()
        except Exception:
            pass
        check(rc is not None and rc not in (-signal.SIGSEGV, -signal.SIGABRT),
              f"SIGTERM stdin {cmd}: rc={rc}")

    # --line-buffered flushes a complete line before stdin reaches EOF.
    p = subprocess.Popen([M, "--mode", "ripgrep", "--line-buffered",
                          "--color=never", "hello", "-"],
                         cwd=base, stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                         env={**os.environ, "LC_ALL": "C"})
    p.stdin.write(b"hello first\n")
    p.stdin.flush()
    ready, _, _ = select.select([p.stdout], [], [], 1.0)
    line = p.stdout.readline() if ready else b""
    p.stdin.close()
    try:
        rc = p.wait(timeout=5)
    except subprocess.TimeoutExpired:
        p.kill()
        rc = None
    p.stdout.close()
    check(ready and b"hello first" in line and rc == 0,
          f"line-buffered live: ready={bool(ready)} line={line!r} rc={rc}")

    # Repeated multi-worker recursive runs should cleanly finish every time.
    ok = True
    for i in range(5):
        rc, out, err = run([M, "--mode", "ripgrep", "--threads", "8",
                            "--color=never", "hello", d], base,
                           timeout=20)
        if rc != 0 or b"hello" not in out:
            ok = False
            break
    check(ok, "repeated threaded recursive runs")



def test_structured_diff(base):
    """Structured differential corpus for regex/glob/JSON/replace/multiline."""
    global TOTAL
    import gzip
    import json
    import codecs
    write_file(base, "sd/basic.txt",
               "alpha beta\nGamma delta\nalpha gamma\n123 abc\n\n"
               "aa bb ab 123\nfoo_bar baz\none two\n")
    write_file(base, "sd/ml.txt", "start\nmiddle\nend\n")
    write_file(base, "sd/uni.txt",
               "café CAFÉ Straße STRASSE ΑΒΓ αβγ 中文 e\u0301\n"
               "foo_bar baz\none two three\n".encode("utf8"))
    # gzip and UTF-16 fixtures
    with gzip.open(os.path.join(base, "sd/data.txt.gz"), "wb") as f:
        f.write(b"hello gzip\nneedle gzip\n")
    write_file(base, "sd/utf16.txt",
               codecs.BOM_UTF16_LE + "hello utf16\nneedle utf16\n".encode("utf-16-le"))
    os.makedirs(os.path.join(base, "sd/gtree/.git"), exist_ok=True)
    gt = os.path.join(base, "sd/gtree")
    write_file(base, "sd/gtree/.gitignore", "*.log\n!keep.log\n")
    write_file(base, "sd/gtree/a.txt", "hello a\n")
    write_file(base, "sd/gtree/base.log", "hello log\n")
    write_file(base, "sd/gtree/keep.log", "hello keep\n")
    write_file(base, "sd/gtree/.hidden", "hello hidden\n")
    write_file(base, "sd/gtree/sub/b.py", "hello py\n")
    write_file(base, "sd/gtree/sub/c.c", "hello c\n")
    write_file(base, "sd/gtree/sub/d.txt", "hello d\n")

    # GNU grep BRE / ERE boundaries
    bre = ["alpha", r"alpha\|gamma", r"\(a\)\1", r"a\{2\}", r"alpha\+",
           r"foo\?bar", r"\<beta", r"beta\>", r"[[:digit:]]\+",
           r"[[:alpha:]]\+", "^alpha", "beta$", "^$", "he.lo",
           "[^a-z]", "b*", r"\<ab\>", r"[a-c]\{1,2\}"]
    for pat in bre:
        diff_case(base, "grep", ["-n", pat, "sd/basic.txt"],
                  label=f"bre {pat}")
    ere = ["alpha|gamma", "(alpha|beta)", "a{1,2}", "[[:alpha:]]+",
           "a?b", "^a.*a$", "(ab|cd)+", "a{2,3}", "[^[:space:]]+",
           r"\<beta\>", "foo|bar|baz"]
    for pat in ere:
        diff_case(base, "grep", ["-E", "-n", pat, "sd/basic.txt"],
                  label=f"ere {pat}")
    for pat in ("alpha", r"(alpha|gamma)", r"\(a\)\1"):
        for opt in (["-o"], ["-i"], ["-w"], ["-x"], ["-v"], ["-b"],
                    ["-A", "1"], ["-m", "1"]):
            diff_case(base, "grep", opt + [pat, "sd/basic.txt"],
                      label=f"gopts {opt} {pat}")

    # ripgrep Rust regex boundaries
    rpatterns = ["alpha", "alpha|gamma", r"\p{Greek}+", r"\p{Lu}+",
                 r"\p{Ll}+", r"[a-z&&[^aeiou]]+", r"\bfoo\w*\b",
                 r"\d+", r"\s+", r"(?m)^one$", r"(?i)café",
                 r"(?s)one.*three", "[a-z]{2,3}", r"\x{41}", "foo_bar"]
    for pat in rpatterns:
        diff_case(base, "rg", ["-n", pat, "sd/uni.txt"],
                  label=f"rust {pat}")
    for opt in (["-n"], ["-o"], ["-i"], ["-w"], ["-x"], ["--column"],
                ["-S"], ["-r", "X"], ["-r", "$2-$1"]):
        diff_case(base, "rg", opt + ["(one) (two)", "sd/basic.txt"],
                  label=f"rust opts {opt}")
    diff_case(base, "rg", ["-U", "-n", "start\\nmiddle", "sd/ml.txt"])
    diff_case(base, "rg", ["-U", "-n", "-r", "X", "start\\nmiddle",
                           "sd/ml.txt"])
    diff_case(base, "rg", ["-U", "-n", "--passthru", "-r", "X",
                           "start\\nmiddle", "sd/ml.txt"])
    diff_case(base, "rg", ["-U", "--multiline-dotall", "-n",
                           "start.*end", "sd/ml.txt"])

    # PCRE2 (-P) boundaries, captures and replace
    for args in (["-P", "-n", r"(?<=a)l", "sd/basic.txt"],
                 ["-P", "-n", r"(?=pha)", "sd/basic.txt"],
                 ["-P", "-n", r"(a)\1", "sd/basic.txt"],
                 ["-P", "-n", "-r", "${w}X", r"(?P<w>alpha)", "sd/basic.txt"],
                 ["-P", "-n", "-o", r"(?<=a)l", "sd/basic.txt"],
                 ["-P", "-n", r"(?i)alpha(?= )", "sd/basic.txt"]):
        diff_case(base, "rg", args, label=f"pcre {args}")

    # glob / ignore rules
    for args in (["--files", "sd/gtree"],
                 ["--files", "-g", "*.txt", "sd/gtree"],
                 ["--files", "-g", "!*.log", "sd/gtree"],
                 ["--files", "-g", "**/sub/*.py", "sd/gtree"],
                 ["--files", "--hidden", "sd/gtree"],
                 ["--files", "--no-ignore", "sd/gtree"],
                 ["--files", "-t", "c", "sd/gtree"],
                 ["-n", "hello", "sd/gtree"],
                 ["-n", "-g", "*.txt", "hello", "sd/gtree"],
                 ["-n", "--no-ignore", "hello", "sd/gtree"]):
        diff_case(base, "rg", args, label=f"glob {args}")

    # replace / encoding / compression
    for args in (["-n", "-r", "X", "alpha", "sd/basic.txt"],
                 ["-n", "-r", "$0!", "alpha", "sd/basic.txt"],
                 ["-o", "-r", "[$0]", "alpha", "sd/basic.txt"],
                 ["--passthru", "-n", "-r", "Z", "alpha", "sd/basic.txt"],
                 ["--encoding", "utf-16le", "hello", "sd/utf16.txt"],
                 ["hello", "sd/utf16.txt"],
                 ["--search-zip", "hello", "sd/data.txt.gz"],
                 ["--search-zip", "needle", "sd/data.txt.gz"],
                 ["hello", "sd/data.txt.gz"]):
        diff_case(base, "rg", args, label=f"combo {args}")

    # JSON output normalized (drop elapsed timing fields)
    for args in (["--json", "-n", "alpha", "sd/basic.txt"],
                 ["--json", "-n", "-r", "X", "alpha", "sd/basic.txt"],
                 ["--json", "-n", "-C", "1", "alpha", "sd/basic.txt"],
                 ["--json", "-U", "-n", "-r", "X", "start\\nmiddle",
                  "sd/ml.txt"]):
        TOTAL += 1
        rr, ro, _ = run([RG] + args, base)
        gr, go, _ = run([M, "--mode", "ripgrep"] + args, base)
        try:
            rn = [json_strip(json.loads(x)) for x in
                  ro.decode("utf8", "replace").splitlines()]
            gn = [json_strip(json.loads(x)) for x in
                  go.decode("utf8", "replace").splitlines()]
        except Exception as exc:
            fail(f"json parse {args}: {exc}")
            continue
        if rr != gr or rn != gn:
            fail(f"json {args}: rc={rr}/{gr} ref={rn[:3]} got={gn[:3]}")


def test_limits_overflow(base):
    """Extreme context/-m/-M values, saturation and numeric overflow edges."""
    global TOTAL
    write_file(base, "lim/f.txt", "a\nb\nc\nd\n")
    write_file(base, "lim/ml.txt", "aa\nbb\ncc\ndd\n")

    for val in ("+1", "4294967296", "18446744073709551615",
                "18446744073709551616", "999999999999999999999999999999"):
        for opt in ("-A", "-B", "-C"):
            diff_case(base, "grep", [opt, val, "c", "lim/f.txt"],
                      label=f"grep {opt} {val}")
        diff_case(base, "grep", ["-m", val, "a", "lim/f.txt"],
                  label=f"grep -m {val}")
        if val != "18446744073709551616" and len(val) < 24:
            for opt in ("-C", "-m", "-M"):
                diff_case(base, "rg", [opt, val, "a", "lim/f.txt"],
                          label=f"rg {opt} {val}")

    # ring growth beyond initial 64 entries + huge before-context
    lines = "".join(f"{i}\n" for i in range(130))
    write_file(base, "lim/many.txt", lines)
    for mode in ("grep", "rg"):
        for n in ("100", "18446744073709551615"):
            diff_case(base, mode, ["-n", "-B", n, "129", "lim/many.txt"],
                      label=f"{mode} huge -B {n}")

    # multiline context saturation
    for val in ("18446744073709551615", "4294967296"):
        diff_case(base, "rg", ["-U", "-n", "-C", val, "aa\\ncc",
                               "lim/ml.txt"], label=f"rg -U -C {val}")

    # invalid context/max-count diagnostics (C locale GNU grep compatibility)
    for val in ("-1", "+", "1K", "-"):
        for opt in ("-A", "-B", "-C", "-m"):
            args = [opt, val, "a", "lim/f.txt"]
            rr, ro, re_ = run([GREP] + args, base)
            gr, go, ge = run([M] + args, base)
            TOTAL += 1
            nre = re_.replace(b"/usr/bin/grep:", b"mtgrep:").replace(
                b"grep:", b"mtgrep:")
            if nre.startswith(b"mtmtgrep:"):
                nre = nre[2:]
            if rr != gr or ro != go or nre != ge:
                fail(f"invalid {opt} {val}: rc={rr}/{gr} out={ro!r}/{go!r} "
                     f"err={nre!r}/{ge!r}")

    # ripgrep rejects >u64 numeric options
    for opt in ("-C", "-m", "-M"):
        p = subprocess.run([M, "--mode", "ripgrep", opt,
                            "18446744073709551616", "a", "lim/f.txt"],
                           cwd=base, stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE,
                           env={**os.environ, "LC_ALL": "C"})
        check(p.returncode == 2 and not p.stdout,
              f"rg overflow {opt}: rc={p.returncode} out={p.stdout!r}")


def main():
    global M, RG, GREP
    ap = argparse.ArgumentParser()
    ap.add_argument("--mtgrep", default="build/mtgrep")
    ap.add_argument("--rg", default=shutil.which("rg") or
                    "/opt/code/C/tools/ripgrep/rg")
    ap.add_argument("--grep", default=shutil.which("grep") or "/usr/bin/grep")
    args = ap.parse_args()
    M = os.path.abspath(args.mtgrep)
    RG = os.path.abspath(args.rg)
    GREP = os.path.abspath(args.grep)
    for tool in (M, RG, GREP):
        if not os.access(tool, os.X_OK):
            print(f"missing required executable: {tool}", file=sys.stderr)
            return 2
    base = tempfile.mkdtemp(prefix="mtgrep-test-")
    try:
        make_tree(base)
        run_diff_matrix(base)
        test_invariants(base)
        test_todo_options(base)
        test_locale_utf8(base)
        test_locale_collating(base)
        test_multiline_replace_edges(base)
        test_leftmost_longest_fallback(base)
        test_grep_cli_compat(base)
        test_fd_pressure(base)
        test_memory_zip_limits(base)
        test_compat_edges(base)
        test_limits_overflow(base)
        test_stress_pipeline(base)
        test_structured_diff(base)
        random_diff(base)
    finally:
        shutil.rmtree(base, ignore_errors=True)
    if FAILS:
        print(f"RESULT {TOTAL - FAILS}/{TOTAL} checks passed, {FAILS} failed")
        return 1
    print(f"RESULT {TOTAL}/{TOTAL} checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
