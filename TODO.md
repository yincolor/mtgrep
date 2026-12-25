# mtgrep TODO / 下一步工作

本文件记录尚未实现或与参考工具仍有差异的内容。**当前原则：所有未实现选项都必须
明确报错并返回 2，不能静默忽略**；后续工作按优先级推进。

## 1. 正则引擎（当前优先项）

- [x] 在 `src/regex.c` 的匹配接口之后实现自研正则引擎，最终替换/减少对 PCRE2 的
      依赖（当前 PCRE2 8-bit + JIT 已通过统一 `struct pattern_set` 接口隔离）。
- 当前状态：自研引擎阶段完成；默认 grep BRE/ERE 与 ripgrep 模式（非 `--pcre2` /
  `-P` / `--auto-hybrid-regex`）已走 `src/engine.c`，PCRE2 仅保留给显式
  `--pcre2`/`-P` 与 PCRE 语法/auto-hybrid 回退。
  引擎路线与目标已确认：
  - 先统一语法前端（BRE/ERE/Rust/PCRE）与执行后端接口，再逐步替换 PCRE2。
  - grep 模式需要完整独立 POSIX BRE/ERE 引擎（含 GNU 扩展、反向引用、最左最长、
    collating/equivalence class 与非 ASCII locale 语义）。
  - ripgrep 模式需要 Rust regex 语法/拒绝规则、左最先语义、Unicode 属性与大小写折叠。
- 当前进展：独立引擎 `src/engine.c` / `src/engine.h`、UTF-8 解码与 Unicode 属性表
  `src/unicode_tables.c` 已落地；支持反向引用、POSIX 最左最长、Rust Unicode 属性/
  大小写折叠等。grep 模式括号表达式在 locale 下由 glibc GNU regex API
  （`re_compile_pattern`/`re_match`，`RE_SYNTAX_GREP` + `RE_ICASE`）负责编译与匹配，
  完整覆盖 collating symbol/range、equivalence class、非 ASCII locale 及 GNU 报错
  文案（`Invalid collation character` / `Invalid range end` 等）。
- [x] 自研引擎需覆盖：
  - [x] grep 模式：POSIX BRE/ERE 完整语义（GNU 扩展、反向引用、最左最长匹配区间，
    以保证 `-o`/颜色高亮与 GNU grep 一致）、locale/多字节语义。
  - [x] ripgrep 模式：Rust regex 语法与拒绝规则、左最先语义、Unicode 类/属性、
    大小写折叠；完整错误信息兼容。
- [ ] 演进：抽离语法前端（BRE/ERE/Rust/PCRE）与执行后端（NFA/DFA/回溯/JIT）。

## 2. 命令行选项（已完成大部分，剩余项如下）

### 2.1 已完成（0.1.0 本轮补齐）

ripgrep 模式：
- [x] `--json`（begin/match/context/end/summary JSON Lines，含 multiline、quiet、
      count/list 降级文本行为；见 README 差异）
- [x] `--multiline` / `-U`、`--multiline-dotall`、`--no-multiline`
- [x] `--search-zip` / `-z`：gzip/liblzma 原生解压，bzip2/zstd 通过外部命令；
      普通文本自动透传
- [x] `--pre` / `--pre-glob` / `--no-pre`（子进程同时获得文件参数与 stdin）
- [x] `--encoding` / `-E`（iconv 转码，自动 UTF-8/UTF-16/UTF-32 BOM 检测；`none`）
- [x] `--replace` / `-r`（`$1`/`${name}`/`$$` 展开、捕获组、`-o`、`--passthru`、
      颜色高亮、多行替换基础支持）
- [x] `--sort` / `--sortr` / `--sort-files`（path/modified/accessed/created/none，
      文件模式同排序）
- [x] `--mmap` / `--no-mmap`（配合内部自动 mmap 阈值与 `MTGREP_NO_MMAP`）
- [x] `--hyperlink-format`（default/file/cursor/grep+/kitty/macvim/textmate/
      vscode/vscode-insiders/vscodium/zed/自定义变量，`{host}` 可用 `--hostname-bin`）
- [x] `--colors`（path/line/column/match/highlight 的 fg/bg/style/none 基础设置）
- [x] `--engine`（default/auto/pcre2；regex/rust 与当前 rg 构建一致报错退出 2）
- [x] `--auto-hybrid-regex`、`--no-pcre2-unicode`
- [x] `--debug`、`--trace`、`--stats`、`--pcre2-version`
- [x] `--in` / `--in0`、`--max-bytes`、`--stop-on-nonmatch`
- [x] `--trim`、`--vimgrep`、`--field-context-separator`
- [x] `--no-ignore-vcs`、`--no-ignore-dot`、`--no-ignore-exclude`、
      `--no-ignore-files`、`--no-ignore-messages`
- [x] `--no-context-separator`、`--null-data`（两种模式）、`--no-crlf`
- [x] `--no-config` 与 `RIPGREP_CONFIG_PATH` 配置文件读取
- [x] `--generate=man|complete-bash|complete-zsh|complete-fish`
- [x] `--regex-size-limit` / `--dfa-size-limit`（解析校验，PCRE2 后端忽略具体上限）
- [x] 完整内置 type 列表（由 rg 16 `--type-list` 生成，231 项）与
      `--type-list` 输出逐项一致
- [x] `--ignore-file` 基本优先级/相对当前目录解析
- [x] `--max-depth-ignore` 经确认在 rg 16 中不存在，已从 TODO 与代码中移除

grep 模式：
- [x] `--null-data` / `-z`（NUL 行分隔与 NUL 输出终止符）
- [x] `--include` / `--exclude` / `--exclude-dir` / `--exclude-from`
- [x] `-T` / `--initial-tab`（按文件大小位数对齐字段并插入制表符）
- [x] `-d read` / `--directories=read|skip|recurse`
- [x] `--label`（stdin 文件名）
- [x] `--group-separator` / `--no-group-separator`
- [x] `-o` POSIX 最左最长匹配区间（grep 模式使用 PCRE2 DFA，特殊构造自动回退）
- [x] `-f` 文件模式、二进制/退出码常用行为对齐（`LC_ALL=C` 字节差分通过）

### 2.2 仍待补齐/已知差距

- [x] `--search-zip` 的 lz4/brotli 格式支持（LZ4 原生 dlopen 解压 + brotli
      `.br` 扩展名检测；无运行时库时回退外部命令；gzip/xz/bzip2/zstd 已支持）。
- [x] `--multiline` 高级组合：与 `-z`/`-E` 同时使用、与 `--passthru`/`-m`/
      `--count-matches`/上下文/`--vimgrep`/`--null-data`/`-v --passthru`/`-x`/
      replace 的 rg 边界组合；multiline 支持 GZIP/LZ4 等压缩输入。
- [x] multiline replace 在跨行替换同时改变行号/列号的极端展开细节。
      - 已完成：
        - `-U` 下 pattern 是否能匹配换行的判定；不能匹配换行时改走逐行处理路径。
        - 多行匹配块合并/相邻行分组、替换后 `dst` 与 `rmatches` 展开渲染。
        - 正常输出、`-o`、`--vimgrep`、JSON 的多行 replace 渲染框架。
        - 对齐 `--passthru`/`-v --passthru` 上下文替换、`-m1`、`--crlf`（含
          `$` 锚点与 CRLF 替换）、`--color=always` 相邻 match 着色合并、
          `--null-data` 多行锚点、`--trim` 行前缀裁剪。
        - 对齐 `--max-columns`/`--max-columns-preview` 的替换后长度、原文 match
          计数与 preview remaining 计数。
        - 对齐 `--column`/`-b` 在替换产生多行时的列号与绝对字节偏移；JSON
          多行字段/统计/offsets/submatches 与 rg 16 一致。
      - 验证：`/tmp/analyze_active.py` 27104 组（含 JSON、所有文件/模式/替换/选项
        组合）与 ripgrep 16.0.0 差分 0 不一致；新增
        `test_multiline_replace_edges`；`ctest` 3/3 全部通过。
- [x] `--colors` 的 intense/bright、256/hex 颜色、无效 color spec 报错文案、
      highlight 语义与 rg 属性组合差分通过。
- [x] `--json` 在二进制文件、`--binary`、`--files`、`--stats`、异常编码/解压
      错误等边界场景的字段细节与 rg schema 对齐（解压错误文案仍为通用
      `decompression failed`，退出码 2 对齐）。
- [x] `--in`/`--in0` 与命令行位置参数交错时的严格顺序；`--ignore-file` 以
      CWD 为 base 并覆盖嵌套仓库/global/parent 优先级组合。
- [x] `--no-config` 对"仅由配置文件提供 `--mode ripgrep`"的边角情况；配置行
      按单参数解析，与 rg 行为对齐。
- [x] `--generate` 内容为 mtgrep 自身 man/补全（非 rg 字节内容，但格式可用）。
- [x] 其余长尾 rg 选项/组合：`--hostname-bin` 失败回退、`--no-ignore-messages`
      （无 ignore 诊断可抑制）、`--max-bytes` 与统计字节数对齐；
      `--no-ignore-filters` 在 rg 16 中不存在，无需实现。
- [x] grep 模式 locale/UTF-8 多字节语义、非法字节的二进制判定与 GNU grep
      在 UTF-8 locale 下对齐。
      - 风险：不同 locale 与 GNU grep 版本行为差异较大；UTF-8 locale 下的
        `\w`/`\d` 等字符类、多字节边界和非法字节二进制判定可能影响现有
        C-locale 差分结果。
      - 已确认：尽可能覆盖全部 locale/语义；基准固定 GNU grep 3.12；接受按差分
        语料分阶段覆盖。
      - **状态：全部完成并对齐。**
        - 已实现 `setlocale(LC_ALL, "")`、UTF-8 输入/模式解码，grep 模式在 UTF-8
          locale 下启用 Unicode 输入；POSIX 字符类/`\w`/`\s`/`-i` 大小写折叠和
          `-w` 边界改为 glibc `wctype`/`towupper` 语义；多字节括号表达式/非法
          range 报错文案对齐 GNU grep 3.12；非法 UTF-8 命中行输出
          `binary file matches` 并抑制普通输出（`-o`/`-v` 行为对齐）；
          `\x{}`/`\u`/`\xHH` 在 BRE/ERE 中按字面处理。
        - locale 括号表达式（range、collating symbol/range、equivalence class、
          `-i` 折叠与错误校验）由 glibc GNU regex API 编译/匹配，覆盖 C、C.UTF-8、
          en_US.utf8、zh_CN.utf8。
        - 差分：`locprobe.py` 0/335；`locprobe2.py` 在 C.UTF-8/en_US.utf8/
          zh_CN.utf8 各 0/2198；`colprobe2.py` 在 C/C.UTF-8/en_US.utf8/
          zh_CN.utf8 各 0/1152；`bracketprobe.py`（四 locale、5568 组）0 不一致；
          新增 `tests/test_integration.py::test_locale_utf8` 与
          `test_locale_collating` 回归。
- [x] grep 的 `-D/--devices`（read/skip/recurse）。
- [x] grep 部分 GNU grep 废弃/长尾选项（GNU grep 3.12 行为/文案/错误信息）。
      - 已完成：
        - 长选项缩写解析与规范化：按 GNU getopt 规则支持唯一缩写、等价别名合并
          （`--colour`/`--color`、`--fixed-regexp`/`--fixed-strings`、
          `--silent`/`--quiet`），对歧义前缀输出完全一致的候选列表与错误文案；
          未知选项、无参数选项带 `=value`、缺少参数、非法参数均输出 usage 并返回 2。
        - 补齐/对齐 `-U`/`--binary`、`--no-ignore-case`、`--fixed-regexp`、
          `-y` 等别名与无操作选项；`-u`、`--unix-byte-offsets`、`--mmap`/
          `--no-mmap` 等按 GNU grep 3.12 同样报错退出 2。
        - 数字前缀选项（如 `-123a`、`-a123`）、`-m`/`-A`/`-B`/`-C` 的
          数值溢出、负数、非法值语义及错误文案对齐；`-d`/`-D`/`--devices`/
          `--directories` 非法值行为对齐；`--binary-files`、`--color` 非法值
          与 usage 文案对齐。
        - GNU grep 3.12 的 usage/help/version 文案与退出码对齐（程序名/版本按
          mtgrep 自身输出）。
        - `--line-buffered` 真正生效：每输出一行立即 flush（普通路径、快速路径、
          `out_append`、stdin/管道流式路径）；修复非普通文件（pipe/FIFO）读取
          8 字节头部时阻塞导致行缓冲不实时的问题。
        - 递归模式二进制文件命中警告行为对齐 GNU grep。
      - 验证：`/tmp/optprobe.py` 0 不一致；`/tmp/optprobe_broad.py` 222 组 0 不一致；
        新增 `tests/test_integration.py::test_grep_cli_compat`（选项行为/错误文案/
        缩写/歧义/`--line-buffered` 实时刷新对比），`ctest` 全部通过。
- [x] `-o` 在含反向引用/`-w` 回退路径上的最左最长语义精确度。
      - 已完成：自研引擎原生支持 POSIX 最左最长（不再有 PCRE2 DFA 回退）；
        `-w` 按 GNU grep 3.12 的边界重试循环实现，并支持锚定重匹配。
      - 修复 grep 行匹配路径未使用 `posix_longest` 的问题；对齐 `-x -w`
        颜色/`-o` 输出（GNU 把换行符计入匹配区间）；非 Unicode 字节括号类
        支持高位字节，Unicode/locale `-i` 下保守禁用 ASCII 预过滤。
      - 验证：`oprobe` 0/2250、`oprobe2` C/C.UTF-8 各 0/9880、`oprobe3`
        C/C.UTF-8 各 0/2240、多重 `-e` 0/60；新增
        `test_leftmost_longest_fallback`，`ctest` 全部通过。
- [x] grep 模式编码/正则引擎完整 GNU regex 语义（BRE/ERE 边角、locale）。
      - 已完成：BRE/ERE/Rust 走自研引擎，常用语法、GNU 扩展、反向引用、最左最长
        已对齐；grep locale/UTF-8 的 C/C.UTF-8 差分已清零。
      - locale collating range、collating symbol/range、equivalence class 由
        glibc GNU regex API 完整覆盖，非 ASCII locale（en_US.utf8/zh_CN.utf8）
        与 GNU grep 3.12 差分清零。

**建议推进顺序**（用户已确认按项验收、每项后跑回归；当前调整）：
1. ~~自研正则引擎（§1，当前优先）~~（已完成：自研引擎 + glibc GNU regex API
   覆盖 locale 括号表达式与完整 collating/equivalence 语义；仅保留架构演进项）。
2. ~~multiline replace 极端组合~~（已完成：27104 组差分清零，集成测试已补）。
3. ~~`-o` 回退语义全路径最左最长~~（已完成）。
4. ~~GNU grep 长尾/废弃选项（GNU grep 3.12 行为与文案完全一致）~~（已完成）。
5. ~~grep UTF-8/locale 完整语义~~（已完成）。

## 3. 性能与 I/O

- [x] 完整基准阶梯与所有数据集上继续优化；`bench.py --enforce-targets` 纳入验收。
      - 已完成：线程池 helper 启动阈值自适应（min(nthreads,8)）；固定字面量
        fast path 在 chunk 内按候选行跳过；默认 64KiB 流式 `read`，`--mmap`
        仅显式启用，避免大文件 mmap/munmap + page fault 开销。
      - 验证：完整数据集+完整线程阶梯 `bench.py --enforce-targets` 通过：
        ripgrep threads=1 geomean 1.156x、threads=12 geomean 1.652x（worst 1.137x）；
        grep threads=1 geomean 1.285x、threads=12 geomean 3.254x。
- 暂不做：io_uring 模块（见“暂不做/后续评估”）。
- [x] 研究 dense regex/输出路径、单大文件多线程切分（当前按文件/批次并行）。
      - 研究结论：dense/多文件路径仍走 AVX2 分块预筛 + 固定字面量候选行跳行；
        单大文件目前强制单线程，分块并行需要额外保序、命中合并与多行/统计一致性，
        实测收益不足且复杂度高，保持单线程作为当前实现。
- [x] 控制 FD 预算与 EMFILE/ENFILE 降级策略的显式上限（当前每 worker 每批一个
      dirfd，需补充压力测试）。
      - 已完成：`mt_openat_retry()` 在 EMFILE/ENFILE 时退避重试；按 RLIMIT 与线程数
        计算 worker 上限（≤256），压力测试 `test_fd_pressure`（RLIMIT 24/64，`-j 64`）
        通过。
- [x] 启动延迟与线程惰性创建的进一步调优；增加深度/宽度树自适应调度。
      - 已完成：helper 按队列宽度自适应惰性创建（`want_helpers = min(pending-1,
        nthreads-1)`），深/窄树避免无谓线程创建，宽树逐步扩容；快速基准
        `bench.py --quick --enforce-targets` 通过。
- [x] 大文件 multiline/encoding 内存上限与恶意压缩包（zip bomb）防护上限。
      - 已完成：新增 `MTGREP_MAX_CAPTURE_BYTES`（默认 256MiB）用于 multiline/encoding
        捕获缓冲、输入/解码输出上限；新增 `MTGREP_MAX_DECOMPRESS_BYTES`（默认
        256MiB）限制 `--search-zip` 解压总量（含流式与 multiline）。超限 stderr 报错
        并返回 2；`--max-bytes` 的截断语义保持不变。验证：`test_memory_zip_limits`
        与 `ctest` 全部通过（3372 项集成检查）。

## 4. 兼容性/健壮性补测

- [x] 二进制文件在 `-v`/`--passthru`/空模式等极端组合下与 rg 的 message/warning
      细节完全对齐。
      - 已完成：补齐 `-v`、`--passthru`、`--passthru -v`、空模式、`--null-data`
        与二进制/文件上下文边界；`binprobe2` 1512 组差分 0 不一致。
- [x] 非 UTF-8 路径/内容、超长路径（> PATH_MAX，dirfd 链）、DT_UNKNOWN、权限
      拒绝、文件被删除等测试补齐。
      - 已完成：新增 `test_compat_edges`；实现 `mt_open_path_retry` /
        `mt_stat_path` 组件式打开与 stat（支持 > PATH_MAX 路径）；修复
        `process_batch`/嵌套目录打开失败未设置退出码的问题（现与 rg 一样返回 2）。
      - 覆盖非 UTF-8 路径/内容、> PATH_MAX 深链、DT_UNKNOWN（LD_PRELOAD shim）、
        `openat` 返回 EACCES/ENOENT（权限拒绝/文件消失）等场景，`ctest` 全部通过。
- [x] 大上下文/超大 `-m`/行号/字节偏移上限与溢出回归测试。
      - 已完成：上下文/`-m`/`--max-columns` 改为 64 位上限；GNU grep 的
        `-A/-B/-C` 与 `-m` 支持 `+`、超长数字饱和到 `UINT64_MAX` 而非报错；
        rg 超 u64 仍报错；上下文环改为惰性增长（不再按 `-B` 预分配巨量内存），
        多行上下文区间加法防溢出；新增 `test_limits_overflow` 与
        `parse_u64_*`/`out_append_u64` 溢出边界单测。
- [x] 慢消费者、管道关闭、SIGINT/SIGTERM 与队列清理压力测试。
      - 已完成：新增 `test_stress_pipeline`，覆盖慢速管道消费者、提前关闭管道、
        输出阻塞时 SIGINT/SIGTERM、stdin 阻塞时 SIGTERM、`--line-buffered`
        实时刷新和重复多线程递归运行。
      - 修复了输出阻塞时信号退出卡死：`write_all` 现在检查全局信号停止标记，
        在 EINTR/部分写后立即放弃剩余输出并返回。
- [x] 更多随机/结构化差分语料（BRE/ERE/PCRE/Rust 边界、glob、ignore 规则、
      JSON/替换/多行/编码/压缩组合）。
      - 已完成：新增 `test_structured_diff`，覆盖 BRE/ERE 边界、Rust/PCRE2
        语法与替换、glob/ignore、JSON 归一化、多行替换、UTF-16 编码与 gzip
        压缩组合；随机差分轮次由 140 提升到 180。

## 暂不做/后续评估（经用户确认）

- [ ] io_uring 模块（当前 v1.0 **不引入 liburing 依赖**）：此前计划先用 strace/
      perf 证明 open/read/statx 瓶点，再实现 per-worker ring、运行时探测、同步
      回退、取消/早停 drain 与 `MTGREP_NO_URING=1`；经确认本轮暂不做。

## 5. 工程/发布

- [x] v1.0.0 跨平台与 Windows 平台层：POSIX/Win32 线程、文件系统/遍历、进程管道、
      信号、iconv 编码转换、MSVC 原子操作；vendored GNU regex 回退；CMake
      FetchContent 内置依赖与 Windows CPack ZIP。
- [x] v1.0.0 测试增强：`test_platform.c` 覆盖路径/文件/目录遍历/进程/编码/线程/原子，
      `cli_smoke` 覆盖不依赖外部 grep/rg 的 CLI 场景；Windows MSVC CI 运行
      unit/fuzz/platform/cli_smoke/release。
- [x] GitHub Actions/CI workflow：Release、ASan+UBSan+LSan、TSan、valgrind、
      cppcheck、scan-build、bench smoke、`MTGREP_SIMD=0` 差分，以及 Windows MSVC
      构建/测试/打包、Linux system-deps 与 vendored-regex 矩阵；tag 发布同时上传
      Linux 与 Windows 产物。
      - 已完成：新增 `.github/workflows/ci.yml`，包含 `release`（Release 构建、
        ctest、安装验收、bench smoke JSON、TGZ/DEB/RPM/源码包与 SHA256、包元数据与
        内容校验、tag 发布）、`asan`、`tsan`、`valgrind`、`static-analysis`（cppcheck + scan-build）、
        `scalar`（`MTGREP_SIMD=OFF` 全量测试）；CI 安装 ripgrep 16.0.0 并运行
        四种工具对比/差分。
- [x] shell completions 文件安装（`--generate` 已能输出基础补全）。
      - 已完成：`completions/mtgrep.bash`、`completions/_mtgrep`、
        `completions/mtgrep.fish` 覆盖全部 135 个长选项；CMake 安装到
        bash-completion/zsh/fish 标准目录；`--generate=complete-*` 改为在构建时
        嵌入同一份补全文件，保证输出与安装文件逐字节一致。
- [x] 完整 man page 选项逐项说明与安装验收。
      - 已完成：重写 `docs/mtgrep.1`（约 500 行），逐项说明全部 135 个长选项并
        补充模式差异、正则引擎、环境变量、退出码、文件位置等章节；`--generate=man`
        改为嵌入同一份 man 源文件；`tests/test_release.py` 校验选项覆盖与 EOF/输出
        一致性；`tests/install_check.sh` 验证安装后的二进制、man、补全和文档。
- [x] 完整发布打包与基线数据归档（full baseline 与 quick baseline）。
      - 已完成：CMake/CPack 支持 TGZ + DEB + RPM 二进制包、源码包及 SHA256 校验和，
        RPM 包含 license/group/vendor/URL 与自动共享库依赖元数据，
        安装文档/基准基线/completions；`bench/bench.py` 支持 `--output` 写出完整
        JSON 报告（含验证与 speedups）、`--baseline`/`--regression-threshold` 做
        同机回归检查；归档 `bench/baseline_quick.json` 与
        `bench/baseline_full.json`；bench README 记录用法与阈值。

## 已完成（摘要）

- [x] 双模式外部参数/输出预设 + 内部共享搜索/遍历/输出流水线。
- [x] P0 功能与常用 P1 功能（见 README）、上下文、颜色、CRLF、null 输出、
      `--binary`、`--count-matches`、`--include-zero`、`--passthru`、heading、
      字段/上下文分隔符、path separator、类型/glob 过滤、ignore 层次。
- [x] 多线程调度、惰性 helper、高优先级文件批次、文件批次切分、工作窃取等价
      并发、`-j` 线程阶梯、SIGINT/EPIPE 早停清理。
- [x] 自研正则引擎（BRE/ERE/Rust+JIT/最左最长/UTF-8/locale collating）；
      字面量快路径 + 保守 mandatory literal 预过滤 + 64KiB 流式读取 +
      显式 `--mmap` 分块 mmap + AVX2/标量运行时分派。
- [x] 单元/fuzz/差分集成测试（integration 现 3799 项检查）、release 发布面检查、
      bench 四项工具同表对比与 quick/full JSON 基线归档。
