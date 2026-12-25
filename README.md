# mtgrep

`mtgrep` 是一个跨平台（Linux/POSIX 与 Windows）、C11、多线程的 grep 类文本搜索工具。它在同一套
目录遍历、流式读取、匹配、输出与线程池实现之上提供两种兼容模式：

- **默认模式（grep 模式）**：对齐 GNU grep 3.12 的常用子集，支持 BRE/ERE/
  PCRE2/固定字符串、`-r/-R`、stdin、上下文、计数、文件列表、颜色和退出码。
- **ripgrep 模式（`--mode ripgrep`）**：对齐 ripgrep 16.0.0 的常用子集，默认
  递归当前目录，遵守 `.gitignore`/`.ignore`/`.rgignore`，支持 glob、类型过滤、
  隐藏文件、NUL 分隔、heading、`--passthru`、`--files` 等。

两种模式只在参数解析、默认配置、正则语法前端和输出格式上不同，内部共享同一套
调度、搜索、AI/SIMD 预过滤、输出缓冲与早停逻辑。

## 构建

依赖：C11 编译器（GCC/Clang/MSVC）、CMake ≥ 3.16、Python 3（仅测试与基准脚本
需要）。默认通过 CMake FetchContent 自动获取并静态构建 PCRE2 10.44（8-bit + JIT）、
zlib 1.3.1 与 xz 5.6.3；离线构建可用 `FETCHCONTENT_SOURCE_DIR_<NAME>`
指向本地源码，或使用 `-DMTGREP_USE_SYSTEM_DEPS=ON` 改用系统
`libpcre2-8`/`liblzma`/zlib（需要 pkg-config）。参考工具默认从 `PATH` 查找
`rg`/`grep`，本仓库开发环境也兼容 `/opt/code/C/tools/ripgrep/rg` 与
`/usr/bin/grep`。

Linux/glibc 上若 libc 提供 GNU regex API，则直接使用 libc 实现；其他平台自动
编译 `third_party/gnulib_regex` 作为回退（可用
`-DMTGREP_FORCE_VENDORED_REGEX=ON` 强制使用）。线程层、文件系统遍历、进程管道、
信号处理与字符编码转换均已提供 POSIX/Win32 两套实现：
`src/platform/mt_platform_{posix,win32}.c`、`mt_iconv_win32.c`。Windows 构建默认
使用 FetchContent 静态依赖，已通过 MinGW-w64 交叉编译与链接验证；原生 Windows
MSVC 构建、平台层测试、CLI smoke 与 ZIP 打包由 `.github/workflows/ci.yml` 中的
`windows-latest` job 持续验证。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

可选构建配置：

```bash
# ASan + UBSan + LSan
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DMTGREP_ASAN=ON
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
ctest --test-dir build-asan --output-on-failure

# TSan
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DMTGREP_TSAN=ON
cmake --build build-tsan -j
ctest --test-dir build-tsan --output-on-failure

# 关闭 SIMD（标量回退差分测试）
cmake -S . -B build-scalar -DMTGREP_SIMD=OFF -DCMAKE_BUILD_TYPE=Release
```

安装：`cmake --install build`（可用 `--prefix` 指定前缀）。安装内容包括
`bin/mtgrep`、`share/man/man1/mtgrep.1`、bash/zsh/fish shell 补全以及
`share/doc/mtgrep` 下的 README/TODO/CHANGELOG/NOTICE 与基准基线。补全文件源码位于
`completions/`；`mtgrep --mode ripgrep --generate=man|complete-bash|complete-zsh|complete-fish`
的输出与安装文件逐字节一致。

发布打包（TGZ、DEB 与 RPM，含 SHA256 校验和）：

```bash
cd build
cpack --config CPackConfig.cmake           # TGZ/DEB/RPM 包 + .sha256
cpack --config CPackSourceConfig.cmake     # 源码包 + .sha256
```

CI workflow 位于 `.github/workflows/ci.yml`，覆盖 Linux Release 构建/测试/安装验收/
打包（TGZ/DEB/RPM）、ASan+UBSan+LSan、TSan、valgrind、cppcheck、scan-build、
bench smoke、`MTGREP_SIMD=OFF` 标量回退、系统依赖与 vendored regex 变体，以及
Windows MSVC 构建、平台层测试、CLI smoke 和 CPack ZIP 打包；tag 发布同时上传
Linux 与 Windows 产物。

## 使用示例

```bash
# grep 模式（默认）
mtgrep -n -C2 'foo.*bar' file.txt
mtgrep -r -F needle .

# ripgrep 模式
mtgrep --mode ripgrep -n needle .
mtgrep --mode ripgrep -g '*.c' -t c -n needle .
mtgrep --mode ripgrep --hidden --no-ignore needle .
mtgrep --mode ripgrep --files -g '*.txt' .
```

`--mode` 会被预先扫描，因此 `mtgrep -r --mode ripgrep ...` 与
`mtgrep --mode ripgrep -r ...` 都能得到一致结果；短选项含义按最终模式解释
（例如 `-r` 在 grep 模式为递归，在 ripgrep 模式对应未实现的 replace，
会明确报错退出 2）。

### 线程

默认线程数为可用逻辑 CPU 数（Linux 使用 `sched_getaffinity`，Windows 使用
Win32 处理器数量；`-j 0` 等价于自动），
`-j N` 覆盖，实际 worker 上限 256。线程按需惰性创建；文件批次优先于继续扫描
子目录，便于早停（`-q`/`-l`）尽快命中。输出顺序不保证，同一文件内匹配行按
递增顺序输出。

## 已实现的选项（主要）

- **通用**：`-e/--regexp`、`-f/--file`、`-F/--fixed-strings`、`-i/--ignore-case`、
  `-s`（grep：no-messages；ripgrep：case-sensitive）、`-S/--smart-case`（ripgrep）、
  `-v/--invert-match`、`-w/--word-regexp`、`-x/--line-regexp`、`-P/--pcre2`、
  `-E/--extended-regexp`（grep）、`-G/--basic-regexp`（grep）/
  `-G/--glob-not`（ripgrep）、`--`。
- **输出**：`-n`、`-N`（ripgrep）、`--column`（ripgrep）、`-b`、`-o`、`-c`、
  `-l`、`-L`（grep：files-without-match；ripgrep：follow）、
  `--files-without-match`、`-q`、`-m`、`-A/-B/-C`、`-H`、`-h`（grep：no-filename；
  ripgrep：help）、`-0/--null`、`-Z`（grep）、`-a/--text`、
  `--color=never|auto|always`、`--heading/--no-heading`、`--passthru`、
  `--include-zero`、`--count-matches`、`--max-columns`、
  `--max-columns-preview`、`--context-separator`、`--field-match-separator`、
  `--path-separator`、`--crlf`、`--files`。
- **过滤/遍历**：`--hidden`、`--no-ignore`、`--no-require-git`、
  `--no-ignore-parent`、`--no-ignore-global`、`--ignore-file`、`-u/--unrestricted`
  可重复、`-g/--glob`、`--iglob`、`--glob-case-insensitive`、
  `--ignore-file-case-insensitive`、`-t/--type`、`-T/--type-not`、
  `--type-add`、`--type-clear`、`--type-list`、`-d/--max-depth`、
  `--max-filesize`、`--one-file-system`、`--follow`（ripgrep）/`-R`（grep）。
- **其他**：`--binary`（ripgrep）、`-p/--pretty`（ripgrep）、`-j/--threads`、
  `-V/--version`、`--help`。
- **ripgrep 扩展（TODO §2 已实现）**：`--replace/-r`、`--json`、
  `--multiline/-U/--multiline-dotall/--no-multiline`、`--search-zip/-z`、
  `--pre/--pre-glob/--no-pre`、`--encoding/-E`、`--sort/--sortr/--sort-files`、
  `--mmap/--no-mmap`、`--hyperlink-format`、`--hostname-bin`、`--colors`、
  `--engine`、`--auto-hybrid-regex`、`--debug/--trace/--stats/--pcre2-version`、
  `--in/--in0`、`--max-bytes`、`--stop-on-nonmatch`、`--trim`、`--vimgrep`、
  `--field-context-separator`、`--no-context-separator`、`--null-data`、
  `--no-ignore-vcs/-dot/-exclude/-files/-messages`、`--no-crlf`、`--no-config`
  （支持 `RIPGREP_CONFIG_PATH`）、`--generate=man|complete-*`、
  `--regex-size-limit/--dfa-size-limit`。
- **grep 扩展（TODO §2 已实现）**：`--null-data/-z`、`--include`、`--exclude`、
  `--exclude-dir`、`--exclude-from`、`-T/--initial-tab`、`--label`、
  `--directories=read|skip|recurse`、`--group-separator`、
  `--no-group-separator`；grep 模式 `-o` 使用 POSIX 最左最长匹配区间。

未实现的选项不会静默忽略：程序输出明确错误并以退出码 2 退出；完整清单和后续
计划见 [TODO.md](TODO.md)。

## 环境变量

- `MTGREP_SIMD=0|scalar`：强制关闭 AVX2 分派，走标量回退（用于差分测试）。
- `MTGREP_NO_MMAP=1`：禁用 mmap 快路径，强制流式 `read`（默认即 64KiB 分块
  流式读取；`--mmap` 可显式启用分块只读 mmap）。
- `MTGREP_CHUNK_SIZE=<字节>`：读取/mmap 分块大小调优（默认 64KiB，范围
  4096..8MiB）。
- `MTGREP_STATS=1`：搜索结束向 stderr 输出线程数、扫描目录数、打开文件数、读取
  字节数、扫描行数、匹配行数和 SIMD 后端名称。
- `MTGREP_MAX_CAPTURE_BYTES=<字节>`：multiline/encoding 捕获缓冲与内存输入上限，
  默认 256MiB，范围 1KiB..1TiB；超限报错并返回 2（`--max-bytes` 截断优先）。
- `MTGREP_MAX_DECOMPRESS_BYTES=<字节>`：`--search-zip` 解压输出总量上限（zip bomb
  防护），默认 256MiB，范围 1KiB..1TiB；超限报错并返回 2。
- `RIPGREP_CONFIG_PATH`：ripgrep 模式下读取的默认参数文件（每行一个参数，
  空行/`#` 注释忽略；`--no-config` 禁用）。
- `MTGREP_NO_URING=1`：预留；当前版本不引入/不实现 io_uring（见 TODO.md）。

## 退出码

与 grep/ripgrep 对齐：

- `0`：找到匹配（`-q` 命中、`-l` 至少一个匹配文件等）。
- `1`：未找到匹配。
- `2`：参数/正则错误、根路径不存在或不可访问、显式文件 I/O 错误等。
- `SIGINT`/`SIGTERM`：信号处理器只置原子标志，worker 及时清理并退出，返回
  `128 + signal`（SIGINT 为 130）。
- EPIPE：忽略 SIGPIPE，写失败后置停止标志并清理，不挂起/不崩溃。

## 已知兼容差异（v0.1）

- grep 模式 BRE/ERE 与 ripgrep 模式常用 Rust regex（非 `--pcre2`/`-P`/
  `--auto-hybrid-regex`）默认使用自研引擎 `src/engine.c`；grep locale 括号表达式
  由 glibc GNU regex API 覆盖。PCRE2 8-bit + JIT 保留给显式 `--pcre2`/`-P` 与
  PCRE 语法/auto-hybrid 回退。
- grep 模式 locale/UTF-8 多字节语义、POSIX 最左最长 `-o`/颜色区间、collating/
  equivalence 类已与 GNU grep 3.12 对齐；剩余架构演进项见 TODO.md §1。
- 内置 type 列表共 231 项，`--type-list` 输出与 ripgrep 16 逐项一致。
- 颜色使用与 rg/grep 默认码一致的固定样式，暂不读取 `LS_COLORS`。
- `--encoding` 通过 iconv 支持常见编码名（utf-8/utf-16le/be/utf-32/latin1 等），
  自动识别 UTF-8/16/32 BOM；`--search-zip` 原生支持 gzip/xz/lz4/brotli（dlopen
  运行时库，缺失时回退外部命令），bzip2/zstd 通过系统命令解压。
- `--generate=man|complete-*` 输出 mtgrep 自身的完整 man page 与补全脚本，内容
  与安装文件逐字节一致（不保证与 rg 字节一致）。
- 其余极端边界与已知差距见 `TODO.md`；未实现/非法选项统一报错退出 2。

## 测试与基准

```bash
# 单元 + fuzz + 与 grep/rg 的差分/边界/并发/信号/EPIPE 集成测试 + 发布面检查
ctest --test-dir build --output-on-failure
# release 测试会校验 man page 覆盖全部 135 个长选项且 --generate 与安装文件一致

# 基准：grep、rg、mtgrep grep 模式、mtgrep ripgrep 模式四项同表对比，
# 线程阶梯 1,2,4,8,...,逻辑核心数，含输出集合/退出码校验
python3 bench/bench.py --quick
python3 bench/bench.py --quick --rg /path/to/rg
python3 bench/bench.py                 # 完整数据集与完整线程阶梯
python3 bench/bench.py --quick --enforce-targets
python3 bench/bench.py --quick --profile   # strace syscall 统计（可用时）
python3 bench/bench.py --quick --rg /path/to/rg \
  --output bench/baseline_quick.json       # 归档 quick JSON 基线
python3 bench/bench.py --rg /path/to/rg \
  --output bench/baseline_full.json         # 归档 full JSON 基线
python3 bench/bench.py --quick --rg /path/to/rg \
  --baseline bench/baseline_quick.json --regression-threshold 0.20
```

基准说明见 [bench/README.md](bench/README.md)。

## 内存安全

遵循 [docs/memory-safety-guide.md](docs/memory-safety-guide.md)：所有长度/偏移
检查溢出；零 NUL 假设的切片接口；单一清理出口；信号处理只做原子置位；早停
（`-q`、`-l`、`-m`、EPIPE、SIGINT）释放队列项/缓冲/ignore 引用；TSan 覆盖
工作窃取与惰性线程创建；ASan/UBSan/LSan 覆盖 fuzz 与集成测试。

## 许可证与来源

mtgrep 采用 **GNU AGPL-3.0**（见 `LICENSE`）。部分目录遍历、ignore 规则、
SIMD 运行时分派和内存安全模式改编自 fnd v0.5.0（commit 491a92b，AGPL-3.0），
参考代码合集位于 `docs/code_sample`；详见 `NOTICE`。
