# Changelog

## 1.0.0

### Added
- Cross-platform portability layer:
  - `src/platform/mt_platform.h` with POSIX and Win32 implementations
    (`mt_platform_posix.c`, `mt_platform_win32.c`).
  - Win32 filesystem layer: UTF-8/UTF-16 path conversion, long path prefixing,
    synthetic directory handles for openat/fstatat/getdents semantics, custom
    stat metadata, directory enumeration via `FindFirstFileW`.
  - Process abstraction (`mt_spawn`, wait/terminate/free) using POSIX
    fork/pipe/exec and Windows `CreateProcessW` with UTF-16 command-line quoting
    and handle-inherited pipes; used by hostname, `--pre` and external
    decompression paths.
  - Win32 iconv-compatible implementation for UTF-8, Latin-1, CP1252,
    UTF-16LE/BE/UTF-16, UTF-32LE/BE/UTF-32 and common Windows code pages.
  - Windows thread/condition/once layer (`mt_thread_win32.c`) and MSVC atomic
    fallback (`mt_atomic.h` using Interlocked intrinsics).
- Bundled GNU regex fallback (`third_party/gnulib_regex`) for platforms without
  libc GNU regex API; `MTGREP_FORCE_VENDORED_REGEX=ON` can force it on Linux.
- CMake FetchContent dependency management: PCRE2 10.44 (8-bit + JIT), zlib
  1.3.1, xz/liblzma 5.6.3 statically by default; `MTGREP_USE_SYSTEM_DEPS=ON`
  switches to system libraries. Windows CPack ZIP packaging.
- New tests:
  - `tests/test_platform.c`: path/fs/getdents/binary IO/stat, process spawn
    quoting/pipes/exit/terminate, iconv, threads/cond/once, atomics.
  - `tests/mt_test_helper.c`: cross-platform helper for spawn/pre tests.
  - `tests/test_cli_smoke.py`: external-tool-independent CLI smoke coverage
    (recursive/ignore/UTF-8 filenames/CRLF/UTF-16/`--pre`/hyperlinks).
- CI expanded with:
  - `windows-latest` MSVC build, CTest (unit/fuzz/platform/cli_smoke/release),
    install smoke check, and CPack ZIP artifact validation.
  - Linux dependency variants matrix (`system-deps`, `vendored-regex`).
  - Release publishing job gated on both Linux and Windows jobs, publishing
    Linux packages and Windows ZIP together.

### Changed
- `src/regex.h` renamed to `src/mt_regex.h` to avoid collision with system
  regex headers; all sources updated.
- `fnmatch` use in engine.c replaced with internal `glob_match_raw`.
- Thread APIs use `mt_thread.h` abstraction instead of direct pthreads.
- README/man page updated for cross-platform builds, tests, CI and Windows
  support; project version bumped to 1.0.0.

## 0.1.0

### Added
- C11/CMake project with `mtgrepcore` static library, `mtgrep` CLI, unit/fuzz
  tests, Python differential integration tests, benchmark harness and man page.
- Dual compatibility modes on one shared pipeline:
  - default `grep` mode targeting GNU grep 3.12 common subset (BRE/ERE/PCRE2/F,
    recursive `-r/-R`, stdin, context, count/list, colors, exit codes);
  - `--mode ripgrep` targeting ripgrep 16.0.0 common subset (recursive by
    default, `.gitignore/.ignore/.rgignore`, hidden/ignore/glob/type filters,
    CRLF, null output, heading, passthru, `--files`).
- Mode-aware CLI prescan for conflicting short options and explicit exit-2
  errors for unsupported options.
- Multi-threaded traversal with two-lane priority queue (file batches before
  directories), lazy helper thread creation, file-batch splitting, symlink
  follow with cycle/broken-link detection, `-j` thread control and default
  logical-CPU threads.
- Streaming reader with 256KiB chunks, large-file chunked mmap fast path (with
  `MTGREP_NO_MMAP=1` fallback), binary NUL detection, chunk-boundary handling
  and final-line-without-newline semantics.
- PCRE2 8-bit JIT regex backend with conservative mandatory-literal prefilter,
  plain-literal regex fast path, BRE/ERE translation, Rust-superset validation
  in ripgrep mode, fixed-string word/line matching and AVX2/scalar runtime
  dispatch (`MTGREP_SIMD=0`).
- Buffered per-worker output with record-atomic writes, EPIPE handling and
  grep/ripgrep default color escape sequences.
- Ignore chain with parent/global/custom ignore files, `.git/info/exclude`,
  nested repo boundaries/require-git semantics, `.rgignore`, and fnd-derived
  glob matcher.
- Benchmark harness comparing GNU grep, ripgrep, mtgrep grep mode and mtgrep
  ripgrep mode together across a thread ladder (1,2,4,8,...,logical CPUs) with
  output/exit-code validation, rusage metrics, baseline JSON and regression
  checking (`bench/baseline_small.json`).
- Documentation: README, TODO (unimplemented options and PCRE2 replacement
  plan), NOTICE, CHANGELOG, bench README, man page and implementation notes.

### TODO.md §5 release engineering
- Added `.github/workflows/ci.yml`: Release build/tests/install-check/CPack
  (TGZ/DEB/RPM plus package metadata validation)/bench smoke,
  ASan+UBSan+LSan, TSan, valgrind, cppcheck+scan-build, and scalar
  (`MTGREP_SIMD=OFF`) jobs; tag pushes publish GitHub Release assets.
- Added full shell completions (`completions/mtgrep.bash`, `_mtgrep`,
  `mtgrep.fish`) covering all 135 long options, installed by CMake into standard
  bash/zsh/fish directories.
- Rewrote `docs/mtgrep.1` as a complete ~500-line man page documenting every
  long option, mode differences, regex engines, environment variables, exit
  status and installed file locations. `--generate=man|complete-*` now emits
  build-embedded copies byte-identical to the installed files.
- Added `tests/test_release.py` (man/completion coverage + `--generate` parity)
  and `tests/install_check.sh` (installed tree acceptance).
- Added CPack TGZ/DEB/RPM/source packaging with SHA256 checksums and
  documentation/baseline installation; RPM packages include license, group,
  vendor, URL and automatic shared-library requirements; benchmark harness now
  supports `--output` JSON reports and `--baseline` regression checks.
- Archived `bench/baseline_quick.json` and `bench/baseline_full.json`.

### TODO.md §2 command-line options (implemented)
- ripgrep mode: `--replace/-r`, `--json`, `--multiline/-U/--multiline-dotall`,
  `--search-zip/-z` (gzip/xz native, bzip2/zstd external), `--pre/--pre-glob`,
  `--encoding/-E` (iconv + BOM auto), `--sort/--sortr/--sort-files`,
  `--mmap/--no-mmap`, `--hyperlink-format`, `--hostname-bin`, `--colors`,
  `--engine`, `--auto-hybrid-regex`, `--debug/--trace/--stats/--pcre2-version`,
  `--in/--in0`, `--max-bytes`, `--stop-on-nonmatch`, `--trim`, `--vimgrep`,
  `--field-context-separator`, `--no-context-separator`, `--null-data`,
  `--no-ignore-vcs/-dot/-exclude/-files/-messages`, `--no-crlf`, `--no-config`
  (+ `RIPGREP_CONFIG_PATH`), `--generate`, size-limit options, full 231-entry
  builtin type list matching rg 16 `--type-list`.
- grep mode: `--null-data/-z`, `--include/--exclude/--exclude-dir/--exclude-from`,
  `-T/--initial-tab`, `--label`, `--directories`, `--group-separator`/
  `--no-group-separator`, and POSIX leftmost-longest `-o` match spans via PCRE2
  DFA in grep mode.
- Integration suite expanded to 498 differential/invariant checks; sanitizers,
  TSan, valgrind, cppcheck and scan-build re-verified clean.

### TODO.md §2.2 follow-up
- Native LZ4/Brotli `--search-zip` decompression via dlopen runtime libraries
  (`liblz4.so.1`, `libbrotlidec.so.1`), LZ4 magic / `.br` extension detection,
  external-command fallback, and compressed-input extension/error detection.
- Multiline gaps: `-U` with `-z`/`-E`/`--passthru`/`-v --passthru`/`-x`/`-m`/
  `--count-matches`/`--vimgrep`/`--null-data`, JSON replacement fields, max-count
  limits, and delimiter-aware line indexing/output.
- `--colors`: ANSI256 decimal/hex parsing, validation and rg-compatible error
  messages; `--json`: binary `bytes_searched`, `--binary`, `--files`, `--stats`
  stream alignment; `--files` empty-result exit code 1.
- `--ignore-file` patterns relative to CWD; `--in`/`--in0` interleaving;
  `--hostname-bin` failure fallback; `--max-bytes` statistics alignment;
  grep `-D/--devices`; config-only ripgrep mode handling.
- Integration suite expanded to 556 differential/invariant checks; build and
  ctest (unit, fuzz_smoke, integration) pass.

### Verified
- Release ctest: unit, fuzz smoke, integration differential suite (556 checks).
- ASan/UBSan/LSan and TSan builds, valgrind, cppcheck/scan-build (see README).
- `python3 bench/bench.py --quick` run against local ripgrep/grep.
