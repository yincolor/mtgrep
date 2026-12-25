#!/usr/bin/env python3
"""Platform CLI smoke tests that do not depend on system grep/ripgrep."""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def run(cmd, cwd=None, inp=None):
    p = subprocess.run(cmd, cwd=cwd, input=inp,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return p.returncode, p.stdout, p.stderr


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mtgrep", required=True)
    ap.add_argument("--helper", required=True)
    args = ap.parse_args()
    m = str(Path(args.mtgrep).resolve())
    helper = str(Path(args.helper).resolve())
    failures = []

    def check(cond, msg):
        if not cond:
            failures.append(msg)

    with tempfile.TemporaryDirectory(prefix="mtgrep-smoke-") as td:
        root = Path(td)
        (root / "hello.txt").write_bytes(b"hello world\nsecond line\n")
        (root / "crlf.txt").write_bytes(b"hello\r\nworld\r\n")
        sub = root / "sub"
        sub.mkdir()
        (sub / "nested.txt").write_bytes(b"needle\n")

        udir = root / "udir"
        udir.mkdir()
        (udir / "名字_α.txt").write_bytes(b"needle\n")

        ign = root / "ign"
        (ign / ".git").mkdir(parents=True)
        (ign / ".gitignore").write_bytes(b"ignored.txt\n")
        (ign / "ignored.txt").write_bytes(b"needle\n")
        (ign / "kept.txt").write_bytes(b"needle\n")

        u16 = root / "utf16.txt"
        u16.write_bytes(b"\xff\xfe" + "hello\n".encode("utf-16-le"))

        code, out, err = run([m, "hello", "hello.txt"], cwd=root)
        check(code == 0 and b"hello world" in out, "grep mode basic")

        code, out, err = run([m, "--mode", "ripgrep", "-n", "needle", "."],
                             cwd=root)
        check(code == 0 and b"nested.txt" in out and b"needle" in out,
              "ripgrep recursive match")

        code, out, err = run([m, "--mode", "ripgrep", "--files", "."],
                             cwd=root)
        check(code == 0 and "名字_α.txt".encode("utf-8") in out,
              "ripgrep --files UTF-8 filename")

        code, out, err = run([m, "--mode", "ripgrep", "needle", "ign"],
                             cwd=root)
        check(code == 0 and b"kept.txt" in out and b"ignored.txt" not in out,
              "ignore file filtering")

        code, out, err = run([m, "-n", "hello", "crlf.txt"], cwd=root)
        check(code == 0 and b"hello" in out, "grep CRLF file")

        code, out, err = run([m, "--mode", "ripgrep", "--encoding",
                              "utf-16le", "hello", "utf16.txt"], cwd=root)
        check(code == 0 and b"hello" in out, "ripgrep UTF-16LE encoding")

        code, out, err = run([m, "--mode", "ripgrep", "--pre", helper,
                              "hello", "hello.txt"], cwd=root)
        check(code == 0 and b"hello" in out, "ripgrep --pre helper")

        code, out, err = run([m, "--mode", "ripgrep", "-H",
                              "--color=always",
                              "--hyperlink-format=default",
                              "--hostname-bin", helper,
                              "hello", "hello.txt"], cwd=root)
        check(code == 0 and b"platform-host" in out,
              "ripgrep --hostname-bin helper")

    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        return 1
    print("cli smoke tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
