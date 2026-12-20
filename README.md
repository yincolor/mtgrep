# mtgrep

`mtgrep` 是一个 Linux 平台、C11、多线程的 grep 类文本搜索工具。它在同一套
目录遍历、流式读取、匹配、输出与线程池实现之上提供两种兼容模式：

- **默认模式（grep 模式）**：对齐 GNU grep 3.12 的常用子集，支持 BRE/ERE/
  PCRE2/固定字符串、`-r/-R`、stdin、上下文、计数、文件列表、颜色和退出码。
- **ripgrep 模式（`--mode ripgrep`）**：对齐 ripgrep 16.0.0 的常用子集，默认
  递归当前目录，遵守 `.gitignore`/`.ignore`/`.rgignore`，支持 glob、类型过滤、
  隐藏文件、NUL 分隔、heading、`--passthru`、`--files` 等。

两种模式只在参数解析、默认配置、正则语法前端和输出格式上不同，内部共享同一套
调度、搜索、AI/SIMD 预过滤、输出缓冲与早停逻辑。

## 构建

依赖：GCC/Clang、CMake ≥ 3.16、pkg-config、`libpcre2-8`、pthreads、Python 3
（仅测试与基准脚本需要）。参考工具默认路径：
`/opt/code/C/tools/ripgrep/rg`、`/usr/bin/grep`。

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

安装：`cmake --install build`（安装二进制和 `mtgrep(1)` man page）。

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

默认线程数为 `sched_getaffinity` 可见的逻辑 CPU 数（`-j 0` 等价于自动），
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

本版本按字节/ASCII 语义工作，不开启 PCRE2 UTF/UCP：

- 默认正则表达式由 PCRE2 8-bit（JIT）+ 自研字面量/预过滤快路径执行；ripgrep
  模式会对 Rust regex 的明显超集语法（lookaround、反向引用、断言等）在未加
  `-P` 时做拒绝校验，但 Unicode 默认语义、`\d`/`\w` 等类与 Rust regex 的完整
  差异尚未实现（后续替换自研引擎的计划见 TODO.md）。
- grep 模式的 BRE/ERE 通过翻译到 PCRE2 执行；常用语法和 GNU 扩展一致，但
  POSIX 最左最长匹配区间语义在 `-o`/颜色高亮与 GNU grep 个别 alternation 场景
  可能不同；UTF-8 locale 下的多字节边界处理也未完全复制 GNU grep。
- 非 UTF-8 内容/文件名按原始字节处理，适合 `LC_ALL=C` 差分；GNU grep 在某些
  UTF-8 locale 下会把非法字节序列当二进制。
- ripgrep 二进制文件目录遍历默认静默跳过（显式文件报告 binary message），与
  rg 16 的普通选项行为对齐；空模式/`-v`/`--passthru` 与 rg 在二进制边界上
  的极端组合可能不同。
- 内置 type 列表为常用子集，`--type-list` 输出格式一致但条目少于 ripgrep。
- 颜色使用与 rg/grep 默认码一致的固定样式，暂不读取 `LS_COLORS`。
- 目前仍待补齐的主要差距见 `TODO.md §2.2`：grep locale/UTF-8 多字节语义、
  完整 GNU regex/BRE/ERE 边角语义、部分 GNU grep 长尾选项与 `-o` 回退路径
  最左最长语义、multiline 跨行替换的极端行列展开细节。未实现/非法选项仍
  统一报错退出 2。
- `--encoding` 通过 iconv 支持常见编码名（utf-8/utf-16le/be/utf-32/latin1 等），
  自动识别 UTF-8/16/32 BOM；`--search-zip` 原生支持 gzip/xz/lz4/brotli（dlopen
  运行时库，缺失时回退外部命令），bzip2/zstd 通过系统命令解压。
- `--generate` 输出 mtgrep 自身的 man/补全文本，不保证与 rg 字节一致。

## 测试与基准

```bash
# 单元 + fuzz + 与 grep/rg 的差分/边界/并发/信号/EPIPE 集成测试
ctest --test-dir build --output-on-failure

# 基准：grep、rg、mtgrep grep 模式、mtgrep ripgrep 模式四项同表对比，
# 线程阶梯 1,2,4,8,...,逻辑核心数，含输出集合/退出码校验
python3 bench/bench.py --quick
python3 bench/bench.py --quick --rg /path/to/rg
python3 bench/bench.py                 # 完整数据集与完整线程阶梯
python3 bench/bench.py --quick --enforce-targets
python3 bench/bench.py --quick --profile   # strace syscall 统计（可用时）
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
