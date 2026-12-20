#!/usr/bin/env python3
"""Reproducible benchmark: grep, ripgrep, mtgrep grep mode, mtgrep ripgrep mode.

Generates deterministic synthetic datasets (cached under --data-dir), measures
wall time over a thread ladder, validates sorted output and exit codes against
the reference tool for each mode, and prints results to stdout.  Use --output
to archive the full JSON report and --baseline for regression checks.

Reference tools are optional: --rg enables ripgrep comparisons, and --grep
defaults to grep found in PATH.  If --rg is omitted, ripgrep workloads are
skipped entirely.
"""
import argparse
import json
import math
import os
import random
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

TOOLS = ("grep", "rg", "mtgrep-grep", "mtgrep-ripgrep")

# Workload definitions.  "common" applies to all tools; "rg_only" only to
# tools that implement ripgrep filtering (rg and mtgrep-ripgrep).
WORKLOADS = {
    "fixed_hit": {"common": ["-F", "needle"], "core": True},
    "fixed_nohit": {"common": ["-F", "zzz_no_such_needle"], "core": True},
    "regex": {"common": ["needle"], "core": True},
    "ignore_case": {"common": ["-i", "-F", "NEEDLE"], "core": False},
    "files_only": {"common": ["-l", "-F", "needle"], "core": True},
    "count": {"common": ["-c", "-F", "needle"], "core": False},
    "quiet": {"common": ["-q", "-F", "needle"], "core": True},
    "context": {"common": ["-C", "2", "-n", "-F", "needle"], "core": False},
    "glob_txt": {"rg_only": ["-g", "*.txt", "-F", "needle"], "core": False},
    "type_c": {"rg_only": ["-t", "c", "-F", "needle"], "core": False},
    "no_ignore": {"rg_only": ["--no-ignore", "-F", "needle"], "core": False},
    "hidden": {"rg_only": ["--hidden", "-F", "needle"], "core": False},
}

WORDS = ["alpha", "beta", "gamma", "delta", "hello", "world", "haystack",
         "foo", "bar", "qux", "lorem", "ipsum", "dolor", "sit", "amet"]


def die(msg):
    print("bench: " + msg, file=sys.stderr)
    sys.exit(2)


def nproc():
    try:
        return len(os.sched_getaffinity(0))
    except Exception:
        return os.cpu_count() or 1


def default_threads():
    n = nproc()
    vals = []
    p = 1
    while p < n:
        vals.append(p)
        p *= 2
    vals.append(n)
    return sorted(set(vals))


def parse_threads(spec):
    vals = []
    for part in spec.split(","):
        part = part.strip()
        if not part:
            continue
        v = int(part)
        if v < 1:
            die(f"invalid thread count: {part}")
        vals.append(v)
    return sorted(set(vals))


# ---------------- dataset generation ----------------

def write_file(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    if isinstance(data, str):
        with open(path, "w", encoding="latin1") as f:
            f.write(data)
    else:
        with open(path, "wb") as f:
            f.write(data)


def gen_small_tree(base, count, seed):
    rng = random.Random(seed)
    root = os.path.join(base, "small-tree")
    dirs = []
    for d in range(64):
        sub = rng.choice(["", "s0", "s1", "sub"])
        p = os.path.join(root, f"d{d:02d}", sub)
        os.makedirs(p, exist_ok=True)
        dirs.append(p)
    for i in range(count):
        d = dirs[i % len(dirs)]
        ext = rng.choice([".txt", ".c", ".h", ".py", ".js", ".json", ".md",
                          ".log", ""])
        lines = []
        for _ in range(rng.randint(5, 35)):
            words = [rng.choice(WORDS) for _ in range(rng.randint(3, 12))]
            lines.append(" ".join(words))
        if i % 10 < 3:  # ~30% of files contain the target
            lines.insert(rng.randrange(len(lines) + 1), "the needle is here")
        if i % 7 == 0:
            lines.append("/* c source */ int main(void) { return 0; }")
        write_file(os.path.join(d, f"f{i:05d}{ext}"), "\n".join(lines) + "\n")
    open(os.path.join(root, ".gitignore"), "w").write(
        "node_modules/\n*.log\n!keep.log\n")
    os.makedirs(os.path.join(root, ".git"), exist_ok=True)
    write_file(os.path.join(root, ".hidden.txt"), "hidden needle\n")
    # Ignored directory with matches to make ignore behavior matter.
    for i in range(max(5, count // 200)):
        write_file(os.path.join(root, "node_modules", f"m{i}.js"),
                   "needle in ignored dependency\n" * 3)


def gen_large_files(base, nfiles, seed):
    rng = random.Random(seed)
    root = os.path.join(base, "large-files")
    os.makedirs(root, exist_ok=True)
    target_size = 1024 * 1024
    for i in range(nfiles):
        chunk_lines = []
        total = 0
        has_hit = (i % 8 == 0)
        while total < target_size - 4096:
            words = [rng.choice(WORDS) for _ in range(10)]
            line = " ".join(words) + "\n"
            chunk_lines.append(line)
            total += len(line)
        text = "".join(chunk_lines)
        if has_hit:
            text += "the needle is here\n"
        else:
            text += "no target in this file\n"
        write_file(os.path.join(root, f"file{i:04d}.txt"), text)
    os.makedirs(os.path.join(root, ".git"), exist_ok=True)


def gen_single_dir(base, count, seed):
    rng = random.Random(seed)
    root = os.path.join(base, "single-dir")
    os.makedirs(root, exist_ok=True)
    for i in range(count):
        words = [rng.choice(WORDS) for _ in range(rng.randint(20, 120))]
        if i % 4 == 0:
            words.insert(rng.randrange(len(words) + 1), "needle")
        ext = rng.choice([".txt", ".c", ".py", ".md", ".json"])
        write_file(os.path.join(root, f"f{i:05d}{ext}"), " ".join(words) + "\n")
    os.makedirs(os.path.join(root, ".git"), exist_ok=True)


def gen_deep_tree(base, depth, seed):
    rng = random.Random(seed)
    root = os.path.join(base, "deep-tree")
    p = root
    for level in range(depth):
        p = os.path.join(p, f"level{level:02d}")
        os.makedirs(p, exist_ok=True)
        words = [rng.choice(WORDS) for _ in range(30)]
        if level % 5 == 0:
            words.append("needle")
        write_file(os.path.join(p, f"file{level:02d}.txt"),
                   " ".join(words) + "\n")
        if level % 7 == 0:
            write_file(os.path.join(p, f"file{level:02d}.c"),
                       "/* needle */ int main(void) { return 0; }\n")
    os.makedirs(os.path.join(root, ".git"), exist_ok=True)


def gen_mixed_real(base, count, seed):
    rng = random.Random(seed)
    root = os.path.join(base, "mixed-real")
    for d in range(16):
        os.makedirs(os.path.join(root, f"mod{d:02d}"), exist_ok=True)
    for i in range(count):
        d = os.path.join(root, f"mod{i % 16:02d}")
        ext = rng.choice([".c", ".h", ".py", ".json", ".md", ".txt", ".yaml"])
        lines = []
        for j in range(rng.randint(10, 40)):
            if ext == ".c":
                lines.append(f"int func_{i}_{j}(void) {{ /* {rng.choice(WORDS)} */ return {j}; }}")
            elif ext == ".json":
                lines.append(f'  "{rng.choice(WORDS)}": {j},')
            elif ext == ".py":
                lines.append(f"def f_{i}_{j}(): return {rng.choice(WORDS)!r}")
            else:
                lines.append(" ".join(rng.choice(WORDS)
                                      for _ in range(rng.randint(2, 8))))
        if i % 3 == 0:
            lines.append("needle " + rng.choice(WORDS))
        write_file(os.path.join(d, f"f{i:05d}{ext}"), "\n".join(lines) + "\n")
    os.makedirs(os.path.join(root, ".git"), exist_ok=True)
    open(os.path.join(root, ".gitignore"), "w").write("*.log\n")


def ensure_data(data_dir, quick):
    seed = 20251221
    counts = {
        "small_tree": 2000 if quick else 20000,
        "large_files": 24 if quick else 128,
        "single_dir": 1500 if quick else 15000,
        "deep_depth": 24 if quick else 48,
        "mixed_real": 400 if quick else 4000,
    }
    meta_path = os.path.join(data_dir, "dataset-meta.json")
    meta = None
    if os.path.exists(meta_path):
        try:
            meta = json.load(open(meta_path))
        except Exception:
            meta = None
    if meta == {"seed": seed, "quick": quick, "counts": counts}:
        # Ensure the tree marker still exists.
        if os.path.isdir(os.path.join(data_dir, "small-tree")):
            return
    # Regenerate the managed datasets.
    if os.path.isdir(data_dir):
        for name in ("small-tree", "large-files", "single-dir", "deep-tree",
                     "mixed-real"):
            shutil.rmtree(os.path.join(data_dir, name), ignore_errors=True)
    else:
        os.makedirs(data_dir, exist_ok=True)
    print(f"bench: generating datasets in {data_dir} (quick={quick})",
          flush=True)
    gen_small_tree(data_dir, counts["small_tree"], seed + 1)
    gen_large_files(data_dir, counts["large_files"], seed + 2)
    gen_single_dir(data_dir, counts["single_dir"], seed + 3)
    gen_deep_tree(data_dir, counts["deep_depth"], seed + 4)
    gen_mixed_real(data_dir, counts["mixed_real"], seed + 5)
    with open(meta_path, "w") as f:
        json.dump({"seed": seed, "quick": quick, "counts": counts}, f)


# ---------------- command building / running ----------------

def build_argv(tool, exe, dataset, workload, thread):
    spec = WORKLOADS[workload]
    if "common" in spec:
        flags = spec["common"]
        rg_only = False
    else:
        flags = spec["rg_only"]
        rg_only = True
    threads_args = []
    if tool in ("rg", "mtgrep-ripgrep") and isinstance(thread, int):
        threads_args = ["-j", str(thread)]
    elif tool in ("mtgrep-grep",) and isinstance(thread, int):
        threads_args = ["-j", str(thread)]
    if tool == "grep":
        argv = [exe, "--color=never", "-r"] + flags + [dataset]
    elif tool == "rg":
        argv = [exe, "--color=never"] + threads_args + flags + [dataset]
    elif tool == "mtgrep-grep":
        argv = [exe, "--color=never", "-r"] + threads_args + flags + [dataset]
    else:
        argv = [exe, "--color=never", "--mode", "ripgrep"] + threads_args + \
               flags + [dataset]
    return argv


def norm(out):
    if not out:
        return []
    if b"\n" not in out and b"\0" in out:
        parts = out.split(b"\0")
        if parts and parts[-1] == b"":
            parts = parts[:-1]
        return sorted(parts)
    return sorted(out.splitlines(keepends=True))


def run_capture(argv, cwd):
    env = os.environ.copy()
    env["LC_ALL"] = "C"
    p = subprocess.run(argv, cwd=cwd, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, env=env, timeout=180)
    return p.returncode, p.stdout


def run_timed(argv, cwd):
    env = os.environ.copy()
    env["LC_ALL"] = "C"
    devnull = os.open(os.devnull, os.O_WRONLY)
    t0 = time.perf_counter()
    pid = os.fork()
    if pid == 0:
        try:
            os.dup2(devnull, 1)
            os.dup2(devnull, 2)
            os.chdir(cwd)
            os.execvpe(argv[0], argv, env)
        except Exception:
            os._exit(127)
    _, status, ru = os.wait4(pid, 0)
    wall = time.perf_counter() - t0
    os.close(devnull)
    rc = os.waitstatus_to_exitcode(status)
    return {
        "wall": wall,
        "rc": rc,
        "maxrss": ru.ru_maxrss,
        "page_faults": ru.ru_minflt + ru.ru_majflt,
        "voluntary_ctxt": ru.ru_nvcsw,
        "involuntary_ctxt": ru.ru_nivcsw,
        "user": ru.ru_utime,
        "sys": ru.ru_stime,
    }


def percentile(sorted_vals, q):
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return sorted_vals[0]
    pos = (len(sorted_vals) - 1) * q
    lo = int(math.floor(pos))
    hi = int(math.ceil(pos))
    if lo == hi:
        return sorted_vals[lo]
    return sorted_vals[lo] + (sorted_vals[hi] - sorted_vals[lo]) * (pos - lo)


def median_metrics(runs):
    walls = sorted(r["wall"] for r in runs)
    return {
        "median": statistics.median(walls),
        "min": walls[0],
        "p50": statistics.median(walls),
        "p95": percentile(walls, 0.95),
        "max": walls[-1],
        "maxrss": max(r["maxrss"] for r in runs),
        "page_faults": int(statistics.median(r["page_faults"] for r in runs)),
        "voluntary_ctxt": int(statistics.median(r["voluntary_ctxt"] for r in runs)),
        "involuntary_ctxt": int(statistics.median(r["involuntary_ctxt"] for r in runs)),
        "user": statistics.median(r["user"] for r in runs),
        "sys": statistics.median(r["sys"] for r in runs),
    }


def validate_pair(ref_cmd, got_cmd, cwd):
    rr, ro = run_capture(ref_cmd, cwd)
    gr, go = run_capture(got_cmd, cwd)
    ok = (rr == gr and norm(ro) == norm(go))
    return ok, rr, gr


# ---------------- main benchmark ----------------

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap.add_argument("--mtgrep",
                    default=os.path.join(repo_root, "build", "mtgrep"),
                    help="mtgrep executable (default: build/mtgrep in repo)")
    ap.add_argument("--rg", default=None,
                    help="ripgrep executable; omit to skip all ripgrep comparisons")
    ap.add_argument("--grep", default=None,
                    help="GNU grep executable (default: grep found in PATH)")
    ap.add_argument("--data-dir",
                    default=os.path.join(tempfile.gettempdir(),
                                         "mtgrep-bench-data"),
                    help="dataset cache directory (default: system temp dir)")
    ap.add_argument("--quick", action="store_true",
                    help="smaller datasets, fewer runs and thread levels")
    ap.add_argument("--runs", type=int, default=None,
                    help="timed runs per configuration (default 5)")
    ap.add_argument("--warmups", type=int, default=1)
    ap.add_argument("--threads", default=None,
                    help="comma-separated thread ladder (default 1,2,4,8,...,nproc)")
    ap.add_argument("--datasets", default=None,
                    help="comma-separated dataset subset")
    ap.add_argument("--workloads", default=None,
                    help="comma-separated workload subset")
    ap.add_argument("--enforce-targets", action="store_true",
                    help="fail if ripgrep/grep mode speedup targets are missed")
    ap.add_argument("--metrics", action="store_true",
                    help="include rusage metrics in the terminal results")
    ap.add_argument("--profile", action="store_true")
    ap.add_argument("--output", default=None,
                    help="write the complete JSON report to this path")
    ap.add_argument("--baseline", default=None,
                    help="compare results against a baseline JSON report")
    ap.add_argument("--regression-threshold", type=float, default=0.20,
                    help="allowed median slowdown vs baseline (default 0.20 = 20%%)")
    args = ap.parse_args()
    if args.regression_threshold < 0:
        die("--regression-threshold must be >= 0")

    mtgrep = os.path.abspath(args.mtgrep)
    rg = os.path.abspath(args.rg) if args.rg else None
    if args.grep:
        grep = os.path.abspath(args.grep)
    else:
        found = shutil.which("grep")
        grep = os.path.abspath(found) if found else None
    checked = [("mtgrep", mtgrep)]
    if rg:
        checked.append(("rg", rg))
    if grep:
        checked.append(("grep", grep))
    for name, path in checked:
        if not (os.path.isfile(path) and os.access(path, os.X_OK)):
            die(f"{name} executable not found or not executable: {path}")
    if not grep and not rg:
        die("no reference tool available: provide --rg and/or --grep")
    exe = {}
    if grep:
        exe.update({"grep": grep, "mtgrep-grep": mtgrep})
    if rg:
        exe.update({"rg": rg, "mtgrep-ripgrep": mtgrep})
    active_tools = [t for t in TOOLS if t in exe]
    cpus = nproc()
    if args.threads:
        ladder = parse_threads(args.threads)
    else:
        ladder = default_threads()
    runs = args.runs if args.runs is not None else 5
    if runs < 1:
        die("--runs must be >= 1")

    data_dir = os.path.abspath(args.data_dir)
    ensure_data(data_dir, args.quick)

    all_datasets = ["small-tree", "large-files", "single-dir", "deep-tree",
                    "mixed-real"]
    if args.datasets:
        datasets = [d.strip() for d in args.datasets.split(",") if d.strip()]
        for d in datasets:
            if d not in all_datasets:
                die(f"unknown dataset {d}")
    else:
        datasets = all_datasets
    if args.workloads:
        wl_names = [w.strip() for w in args.workloads.split(",") if w.strip()]
        for w in wl_names:
            if w not in WORKLOADS:
                die(f"unknown workload {w}")
    else:
        wl_names = list(WORKLOADS)

    results = []
    validations = []
    mismatches = 0
    print(f"bench: cpus={cpus} ladder={ladder} runs={runs} quick={args.quick} "
          f"tools={','.join(active_tools)}", flush=True)

    for ds in datasets:
        for wl in wl_names:
            spec = WORKLOADS[wl]
            rg_only = "rg_only" in spec
            core = spec["core"]
            if rg_only:
                if not rg:
                    continue
                tools = ["rg", "mtgrep-ripgrep"]
            else:
                tools = list(active_tools)
            # Thread levels: core workloads use the full ladder; extras use
            # auto (which is equivalent to the logical core count for rg/mt).
            if core:
                levels = ladder
            else:
                levels = ["auto"]
            for tool in tools:
                if tool == "grep":
                    tool_levels = [1] if core else ["auto"]
                else:
                    tool_levels = levels
                for thread in tool_levels:
                    label = "auto" if thread == "auto" else int(thread)
                    cmd = build_argv(tool, exe[tool], ds, wl, thread)
                    # Validate mtgrep output against the reference of its mode.
                    if tool in ("mtgrep-grep", "mtgrep-ripgrep"):
                        ref_tool = "grep" if tool == "mtgrep-grep" else "rg"
                        ref_thread = thread
                        if ref_tool == "grep":
                            ref_thread = None
                        ref_cmd = build_argv(ref_tool, exe[ref_tool], ds, wl,
                                             ref_thread if ref_thread != "auto" else "auto")
                        ok, rr, gr = validate_pair(ref_cmd, cmd, data_dir)
                        validations.append({
                            "dataset": ds, "workload": wl, "tool": tool,
                            "threads": label, "ok": ok,
                            "ref_rc": rr, "got_rc": gr,
                        })
                        if not ok:
                            mismatches += 1
                            print(f"VALIDATION FAIL {ds} {wl} {tool} "
                                  f"threads={label} rc={rr}/{gr}",
                                  flush=True)
                    # Warmups and timed runs.
                    for _ in range(max(0, args.warmups)):
                        run_timed(cmd, data_dir)
                    timed = []
                    for _ in range(runs):
                        timed.append(run_timed(cmd, data_dir))
                    if any(r["rc"] < 0 for r in timed):
                        die(f"crashed/signalled: {' '.join(cmd)}")
                    stat = median_metrics(timed)
                    entry = {
                        "dataset": ds,
                        "workload": wl,
                        "tool": tool,
                        "threads": label,
                        "mode": "grep" if tool in ("grep", "mtgrep-grep") else "ripgrep",
                        "rc": timed[0]["rc"],
                        "cmd": cmd[1:],
                        **stat,
                    }
                    results.append(entry)
        print(f"bench: finished dataset {ds}", flush=True)

    if mismatches:
        print(f"bench: {mismatches} output validation mismatches", flush=True)
    else:
        print(f"bench: output validation passed ({len(validations)} checks)",
              flush=True)

    # Print full results to stdout; optionally archive the same matrix as JSON.
    # Group entries by dataset, with a titled table header for each group.
    hdr = (f"{'workload':<11} {'tool':<16} {'thr':>4} "
           f"{'rc':>3} {'median(ms)':>11} {'min(ms)':>10} {'p95(ms)':>10}")
    if args.metrics:
        hdr += (f" {'maxrss(KB)':>10} {'faults':>8} {'vctx':>7} {'ictx':>7} "
                f"{'user(ms)':>10} {'sys(ms)':>10}")
    for ds in datasets:
        entries = [e for e in results if e["dataset"] == ds]
        if not entries:
            continue
        print(f"[{ds}]")
        print(hdr)
        print("-" * len(hdr))
        for e in entries:
            line = (f"{e['workload']:<11} {e['tool']:<16} "
                    f"{str(e['threads']):>4} {e['rc']:>3} "
                    f"{e['median'] * 1000:>11.3f} "
                    f"{e['min'] * 1000:>10.3f} "
                    f"{e['p95'] * 1000:>10.3f}")
            if args.metrics:
                line += (f" {e['maxrss']:>10} {e['page_faults']:>8} "
                         f"{e['voluntary_ctxt']:>7} {e['involuntary_ctxt']:>7} "
                         f"{e['user'] * 1000:>10.3f} "
                         f"{e['sys'] * 1000:>10.3f}")
            print(line)
        print(flush=True)

    # Compute speedups (reference / mtgrep, >1 means mtgrep faster).
    by_key = {}
    for e in results:
        by_key[(e["dataset"], e["workload"], e["tool"], str(e["threads"]))] = e
    speedups = []
    for e in results:
        if e["tool"] not in ("mtgrep-grep", "mtgrep-ripgrep"):
            continue
        if e["tool"] == "mtgrep-grep":
            ref = by_key.get((e["dataset"], e["workload"], "grep", "auto")) or \
                  by_key.get((e["dataset"], e["workload"], "grep", "1"))
        else:
            ref = by_key.get((e["dataset"], e["workload"], "rg",
                              str(e["threads"])))
        if ref and e["median"] > 0:
            speed = ref["median"] / e["median"]
            speedups.append({
                "dataset": e["dataset"], "workload": e["workload"],
                "mode": e["mode"], "threads": e["threads"],
                "reference": ref["tool"], "ratio": speed,
            })

    # Print a compact summary of the core matrix.
    core_speed = {}
    for sp in speedups:
        if WORKLOADS[sp["workload"]]["core"]:
            key = (sp["mode"], str(sp["threads"]))
            core_speed.setdefault(key, []).append(sp["ratio"])
    if core_speed:
        print("speedups (reference/mtgrep, >1 means mtgrep faster):")
        for (mode, thr), vals in sorted(core_speed.items()):
            if mode == "grep" and thr not in ("1", "auto"):
                continue
            geo = math.exp(sum(math.log(max(v, 1e-9)) for v in vals) / len(vals))
            worst = min(vals)
            print(f"  mode={mode} threads={thr} n={len(vals)} "
                  f"geomean={geo:.3f}x worst={worst:.3f}x")

    report = {
        "schema_version": 1,
        "generated_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "quick": bool(args.quick),
        "cpus": cpus,
        "ladder": ladder,
        "runs": runs,
        "warmups": args.warmups,
        "datasets": datasets,
        "workloads": wl_names,
        "tools": active_tools,
        "validation_checks": len(validations),
        "validation_mismatches": mismatches,
        "results": results,
        "validations": validations,
        "speedups": speedups,
    }
    if args.output:
        out_dir = os.path.dirname(os.path.abspath(args.output))
        if out_dir:
            os.makedirs(out_dir, exist_ok=True)
        with open(args.output, "w", encoding="utf-8") as f:
            json.dump(report, f, indent=2, sort_keys=True)
            f.write("\n")
        print(f"bench: wrote JSON report to {args.output}", flush=True)

    baseline_failures = []
    if args.baseline:
        try:
            with open(args.baseline, encoding="utf-8") as f:
                baseline = json.load(f)
        except Exception as exc:
            die(f"cannot read baseline {args.baseline}: {exc}")
        base_results = baseline.get("results")
        if not isinstance(base_results, list):
            die(f"invalid baseline report: {args.baseline}")
        base_by_key = {
            (e["dataset"], e["workload"], e["tool"], str(e["threads"])): e
            for e in base_results
            if isinstance(e, dict) and "dataset" in e and "workload" in e
            and "tool" in e and "threads" in e and "median" in e
        }
        compared = 0
        regressions = []
        for e in results:
            key = (e["dataset"], e["workload"], e["tool"], str(e["threads"]))
            b = base_by_key.get(key)
            if not b or b["median"] <= 0 or e["median"] <= 0:
                continue
            if b["median"] < 0.002:
                continue
            ratio = e["median"] / b["median"]
            compared += 1
            if ratio > 1.0 + args.regression_threshold:
                regressions.append((ratio, key, b["median"], e["median"]))
        print(f"bench: baseline comparison vs {args.baseline}: "
              f"compared={compared} threshold=+{args.regression_threshold * 100:.1f}%",
              flush=True)
        for ratio, key, old, new in sorted(regressions, reverse=True):
            ds, wl, tool, thr = key
            msg = (f"regression {ds}/{wl} {tool} threads={thr}: "
                   f"{old * 1000:.3f}ms -> {new * 1000:.3f}ms ({ratio:.3f}x)")
            print("  " + msg)
            baseline_failures.append(msg)
        if not baseline_failures:
            print("bench: no baseline regressions", flush=True)

    if args.enforce_targets:
        failed_targets = []
        core_entries = [e for e in results
                        if WORKLOADS[e["workload"]]["core"]]
        for mode, tool, ref_tool in (
                ("ripgrep", "mtgrep-ripgrep", "rg"),
                ("grep", "mtgrep-grep", "grep")):
            if tool not in active_tools:
                continue
            for thr in (str(ladder[-1]), "1"):
                ratios = []
                for e in core_entries:
                    if e["tool"] != tool or str(e["threads"]) != thr:
                        continue
                    if ref_tool == "grep":
                        ref = next((x for x in core_entries
                                    if x["tool"] == "grep" and
                                    x["dataset"] == e["dataset"] and
                                    x["workload"] == e["workload"]), None)
                    else:
                        ref = next((x for x in core_entries
                                    if x["tool"] == ref_tool and
                                    x["dataset"] == e["dataset"] and
                                    x["workload"] == e["workload"] and
                                    str(x["threads"]) == thr), None)
                    if ref and e["median"] > 0:
                        ratio = ref["median"] / e["median"]
                        ratios.append(ratio)
                        if thr == str(ladder[-1]) and ratio < 0.95 and \
                                ref["median"] >= 0.004:
                            failed_targets.append(
                                f"{mode} {e['dataset']}/{e['workload']} "
                                f"threads={thr} ratio={ratio:.3f}")
                if ratios:
                    geo = math.exp(sum(math.log(max(r, 1e-9))
                                       for r in ratios) / len(ratios))
                    target = 1.10 if thr == str(ladder[-1]) else 1.00
                    print(f"target {mode} threads={thr} geomean={geo:.3f}x "
                          f"(need {target:.2f}x)")
                    if geo < target:
                        failed_targets.append(
                            f"{mode} threads={thr} geomean={geo:.3f} < {target}")
        if failed_targets:
            print("target failures:")
            for f in failed_targets:
                print("  " + f)
            sys.exit(1)

    profile = None
    if args.profile:
        strace = shutil.which("strace")
        if strace and not rg:
            print("bench: --profile requires --rg; skipping")
        elif strace:
            profile = {}
            for tool in ("rg", "mtgrep-ripgrep"):
                cmd = build_argv(tool, exe[tool], datasets[0], "fixed_hit",
                                 ladder[-1])
                with tempfile.NamedTemporaryFile(delete=False) as tf:
                    tmp = tf.name
                subprocess.run([strace, "-c", "-f", "-o", tmp] + cmd,
                               cwd=data_dir, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL)
                profile[tool] = open(tmp, errors="replace").read()
                os.unlink(tmp)
                print(f"--- strace -c {tool} ---")
                print(profile[tool])
        else:
            print("bench: strace not available; skipping --profile")

    if mismatches or baseline_failures:
        sys.exit(1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
