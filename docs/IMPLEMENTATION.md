# mtgrep 实施文档（Multi-Threaded grep）

> 目标读者：负责从零实现 `mtgrep` 的 coding agent。
> 参考项目：`/opt/code/C/fnd`（fnd v0.5.0，C11，多线程 find/fd 兼容工具）。
> 参考内存安全文档：`/opt/code/C/fnd/docs/memory-safety-guide.md`（已复制到 `/opt/code/C/mtgrep/docs/memory-safety-guide.md`）。
> fnd 参考代码合集：`/opt/code/C/mtgrep/code_sample`（AGPL-3.0，含模块目录与改编说明）。
> 性能对照二进制（已确认存在）：
> - ripgrep 16.0.0：`/opt/code/C/tools/ripgrep/rg`
> - fd 10.5.2：`/opt/code/C/tools/fd/fd`（仅作目录遍历参考，不是 mtgrep 的功能目标）
>
> 项目目录：`/opt/code/C/mtgrep/`（当前包含本实施文档、`LICENSE`、`docs/` 与 `code_sample` 参考代码合集）。
>
> 版本说明：本文档最初对应 v0.1.0 实施计划；v1.0.0 在此基础上补齐了 Windows
> 平台层（文件系统/遍历/进程/编码/线程/原子操作）、跨平台构建与打包、vendored
> GNU regex 回退、平台层/CLI smoke 测试以及 Windows MSVC CI。

---

## 1. 项目定位与验收目标

### 1.1 定位

`mtgrep` 是一个 Linux 平台、C11、多线程、面向大目录树和高吞吐文本内容的 grep 类工具，
命令行与输出行为尽量兼容 ripgrep 16.0.0 的常用子集。核心目标：

1. **功能可用且可验证**：默认递归搜索当前目录，遵守 `.gitignore` 等忽略规则，默认忽略隐藏
   文件与二进制文件，支持正则/固定字符串、大小写、上下文、计数、只列文件名、线程数、glob/type
   过滤、输出颜色与行号。
2. **输出与 ripgrep 可差分**：在定义的兼容子集内，排序后的输出集合、行格式与退出码与
   `/opt/code/C/tools/ripgrep/rg` 一致（明确列出的差异除外）。
3. **性能超过 ripgrep**：在统一基准脚本、同一机器、同一数据、同一参数下，核心 workload 的
   中位耗时优于 ripgrep 16.0.0；不能靠牺牲正确性或功能后门换速度。
4. **并发与内存安全**：ASan/UBSan/LSan、TSan、valgrind（可用时）、fuzz 冒烟测试全部通过；
   遵守 fnd 内存安全指南（边界、生命周期、溢出、早停清理、并发同步、性能基线）。
5. **实现简洁可维护**：不追求 ripgrep 的 100% 选项覆盖；P0/P1 功能完整、代码模块化、测试
   可重复，P2 作为可选项。

### 1.2 非目标（v0.1 不做或明确后置）

- 非 Linux 平台（macOS/Windows）；v1.0.0 已引入 POSIX/Win32 平台层，v0.1.0 初始
  计划中的 Linux 专用实现已被平台抽象替代（macOS 尚未专门验证）。
- `--search-zip`、`--pre`、`--hyperlink`、JSON 输出、完整 `--multiline` 语义、完整编码转换
  （`-E/--encoding`）、完整 Unicode 高级匹配语义。
- 完整复制 ripgrep 全部选项、全部内置 type 列表、所有边界输出格式（例如复杂 TTY heading
  布局）；优先保证 P0/P1 与常见脚本用法。
- 排序输出（mtgrep 默认并行、不保证输出顺序；`--sort` 不实现）。
- Windows 路径/大小写规则等高级兼容细节；v1.0.0 已覆盖 Windows 基本路径/Unicode
  文件名/平台层行为，更多边界差异仍需持续补测。

### 1.3 许可证与代码复用（已确认）

**mtgrep 采用 GNU AGPL-3.0 许可证**，与 fnd 一致；`/opt/code/C/mtgrep/LICENSE` 已放置
AGPL-3.0 全文。可直接复制、改编 fnd 的代码，但必须：

- 保留 AGPL-3.0 许可与出处说明（源码头部/README/NOTICE 注明“部分目录遍历、忽略规则、
  SIMD 预过滤与内存安全模式改编自 fnd，AGPL-3.0”）。
- 修改后的 mtgrep 分发时按 AGPL-3.0 提供对应源码。
- 仍建议按 mtgrep 语义裁剪代码并补齐测试，不要因为许可兼容就盲目整文件复制。

fnd 中有参考价值的代码已汇总到 `/opt/code/C/mtgrep/docs/code_sample`（单文件代码合集，含来源
commit、文件清单与改编注意事项）；内存安全指南已复制到
`/opt/code/C/mtgrep/docs/memory-safety-guide.md`。实现时可直接从 `code_sample` 查阅/抽取，
但在正式源码中按 mtgrep 模块布局拆分并保留出处注释。

---

## 2. 从 fnd 提炼的可复用方案

以下模块的 fnd 参考实现已复制到 `/opt/code/C/mtgrep/code_sample`（AGPL-3.0，保留出处；
分支/快照见其文件头）。阅读时重点参考以下机制，不要盲目整文件复制，要按 mtgrep 语义裁剪：

| fnd 文件 | 可复用的机制 | mtgrep 中如何改造 |
|---|---|---|
| `src/traverse.c` | `getdents64` 大缓冲读取、DT_* 分类少 stat、目录项分片（shard）、Chase-Lev 双端队列 + 全局队列 + 批量窃取、惰性创建 helper 线程、`outstanding` 计数 + condvar 唤醒、worker 本地缓冲、`openat` 目录 fd 链支持超长路径、`PATH_MAX` 阈值 | 目录扫描保留；工作项从“目录/目录分片”扩展为“目录分片 + 文件批次”；文件搜索也作为可窃取工作项；控制 FD 预算 |
| `src/ignore.c` | 忽略规则父链引用计数共享、`require_git`、嵌套 git 仓库边界、`.git` 文件支持、`.git/info/exclude`、父目录/全局 gitignore、完整目录扫描时跳过 `fstatat` 探测、目录忽略整棵剪枝 | 增加 `.rgignore`，语义对齐 ripgrep；规则匹配用 `(ptr,len)` 避免长路径 NUL 假设；保留链式共享减少分配 |
| `src/glob.c` | glob/`**`/`!`/锚定/目录限定匹配 | 用于 `-g/--glob`、`--iglob`、`-G/--glob-not`、`--type-add` 与 ignore 规则 |
| `src/fastscan.c` | 运行时分派 AVX2 + 标量回退、ASCII 大小写折叠 SIMD、环境变量强制标量（差分测试）、`memchr`/`memmem` 快速路径 | 扩展为内容搜索 SIMD：字面量查找、大小写不敏感查找、换行/字节扫描、二进制 NUL 检测；所有 SIMD 路径必须与标量路径输出完全一致 |
| `src/regex.c` | PCRE2 8-bit + JIT、保守提取 mandatory literal 前缀、线程局部 `match_data`/JIT stack | mtgrep 需要多模式、整行/整文件预过滤、逐行匹配；预过滤必须保守，宁可漏提取不可错误跳过 |
| `src/output.c` | 每 worker 256KB 输出缓冲、单输出锁、`write_all` 处理 EINTR/partial write/EPIPE、`pipe_error` 触发停止 | 增加行/路径/上下文/颜色/列号格式化；输出锁粒度按整块 write，不按单行 |
| `src/cli.c` | 显式模式与选项校验、错误码区分（参数错误 2）、fd/find 语义隔离 | mtgrep 只一套 grep 语义，但必须以 ripgrep 为基准做差分测试 |
| `src/queue.c` | 单元素 CAS 窃取（避免批量 read-before-CAS 重复槽位）、内存序清晰 | 直接复用设计；工作项类型区分目录分片/文件批次 |
| `src/uring.c` | 运行时探测 io_uring、每 worker ring、提交/回收/清理路径、`EINTR`、失败回退同步、环境变量关闭 | v0.1 不强制使用 io_uring；若用，仅用于批量 statx/可选批量读；必须有同步回退与 `MTGREP_NO_URING=1` |
| `src/main.c` | 信号处理只做原子置位、SIGPIPE 策略 | grep 语义需对齐 ripgrep：SIGINT/SIGTERM 快速停止并清理；EPIPE 处理见输出章节 |
| `tests/test_integration.py` | 固定树 + 随机树差分、与参考工具比较完整输出集合/退出码、边界测试 | 改为与 `rg` 差分；对非确定性输出排序比较；覆盖 gorilla 边界（长行、二进制、非 UTF-8、忽略、上下文、早停、信号） |
| `bench/bench.py` | 生成可复现合成数据集、预热+多轮中位数、min/p50/p95、基线 JSON、`--check-baseline`、输出集合校验、rusage 指标、strace/perf | 改造为 mtgrep vs rg 基准，必须默认指向 `/opt/code/C/tools/ripgrep/rg` 或 `--rg PATH` |
| `docs/memory-safety-guide.md` | 内存安全规范、sanitizer 流程、边界测试矩阵、审查清单 | 复制并适配为 mtgrep `docs/memory-safety-guide.md`，保留来源说明；CI 必须执行其中门禁 |

### 2.1 fnd 中已经验证有效的关键性能点

1. **直接 `getdents64` 大缓冲**：一次读取数万目录项，避免 `readdir` 封装与小块读取；
   在完整扫描时从目录项直接拿到 `.git`/`.gitignore` 等存在性信息，减少 `stat`。
2. **大目录分片并行**：按 `shard_chunk`（默认 16384，可 `MTGREP_SHARD_CHUNK` 调整）把单个大
   目录的目录项切成多个工作项，避免单线程扫描超大目录成为瓶颈；小目录直接内联处理。
3. **目录项批量传递**：不为每个目录项分配一个堆对象；把一批名字复制到连续 `char *` 块，
   工作项只保留零拷贝切片，显著降低 malloc/free 与缓存 miss。
4. **工作窃取 + 惰性线程**：每 worker 本地 deque，空闲时环形窃取，仍空则从全局队列取；
   首个任务只有单线程时避免启动线程，确有并发工作再创建 helper，降低空/小目录启动延迟。
5. **少 syscall / 少 stat**：只有需要元数据（跟随符号链接、类型过滤需要未知类型、`-L` 等）
   才批量 `statx`；纯名称/内容匹配不做 per-file stat。
6. **路径拼接复用 worker 缓冲**：避免每个条目 `malloc` 路径字符串；显示路径与文件系统路径
   分离，支持超长路径（超过 `PATH_MAX` 用目录 fd 链 + `openat`）。
7. **SIMD 运行时分派 + 标量回退**：`pthread_once` 检测 AVX2，`MTGREP_SIMD=0` 强制标量；
   基准与测试都验证两路输出一致。
8. **PCRE2 JIT + mandatory literal 预过滤**：先用 SIMD 找必须出现的字面量，不在则整文件
   不调用正则引擎。
9. **有界缓冲输出**：worker 本地大缓冲，批量加锁 write，避免逐行 syscall/锁竞争。
10. **启动快速失败/环境降级**：io_uring 探测失败自动同步回退；所有可选加速都可通过环境变量
    关闭以便调试与差分。

### 2.2 fnd 内存安全教训（必须在新项目预演）

来自 `docs/memory-safety-guide.md`，与 grep 实现最相关的风险：

- **切片必须有长度**：内容行、路径、匹配片段都可能包含非 NUL 字节或超长；禁止把
  `(buf + off, len)` 当 C 字符串传给 `strlen`/`printf("%s")`。
- **`snprintf` 返回值**：格式化行号/列号/路径/颜色时检查截断，不能把返回值直接作为写入长度。
- **realloc 失效**：行缓冲扩容后旧指针失效；匹配区间保存为偏移量而非指向行缓冲的裸指针；
  多线程下输出缓冲/路径缓冲均是 worker 私有，不能跨 worker 传递指向可扩容缓冲的指针。
- **整数溢出**：行号（`uint64_t`）、字节偏移、列号、`offset + len`、`cap * size` 必须检查
  上界；超长行/超大上下文/`-m`/`-A/-B/-C` 上限要校验，错误输入返回 2 而不是 UB 或巨量分配。
- **早停清理**：`-q`、`-l`、`-m`、SIGINT、EPIPE、写入错误导致停止时，必须释放当前文件
  批次、行缓冲、匹配数据、目录 fd、工作队列中未处理项；参考 fnd 中 deferred 清理的教训。
- **FD 所有权**：目录 fd、dup 的 fd、文件 fd 在所有错误/成功路径只关闭一次；`openat` 失败
  不关闭 `dirfd`，`dup` 失败要回退路径打开而非泄漏。
- **线程安全**：共享只读配置/编译好的 PCRE2 code 在启动后不再修改；`match_data`/JIT stack/
  缓冲每 worker 私有；输出锁只保护写入与 `pipe_error`；信号处理只置原子标志。

---

## 3. 总体架构

### 3.1 模块布局

```text
/opt/code/C/mtgrep/
  CMakeLists.txt
  LICENSE                      # AGPL-3.0（已放置）
  README.md
  CHANGELOG.md
  src/
    mtgrep.h                   # 公共类型、options、version、原子/统计声明
    main.c                     # 入口、信号、参数解析、traverse_run 调度
    cli.c / cli.h              # ripgrep 兼容子集解析、类型表、帮助
    util.c / util.h            # checked 分配/增长、路径、时间、UTF-8/字节工具
    queue.c / queue.h          # Chase-Lev deque、全局队列、work item 生命周期
    ignore.c / ignore.h        # .gitignore/.ignore/.rgignore/全局/嵌套仓库
    glob.c / glob.h            # glob 与 ignore 规则底层匹配
    traverse.c / traverse.h    # 目录扫描、分片、ignore 栈、符号链接环检测
    work.c / work.h            # 文件批次构造、FD 预算、调度优先级（可合并进 traverse）
    simd.c / simd.h            # 运行时 AVX2/标量：字面量/CI/换行/NUL
    regex.c / regex.h          # PCRE2 编译/JIT/预过滤/逐行匹配
    search.c / search.h        # 单文件流式搜索、匹配行/上下文/二进制检测
    output.c / output.h        # 输出缓冲、颜色、格式、计数/列表模式、EPIPE
    stats.c / stats.h          # MTGREP_STATS=1/JSON 计数（可选）
  tests/
    CMakeLists.txt
    test_unit.c                # cli/glob/ignore/simd/line chunker/整数边界
    test_fuzz.c                # 随机模式/随机内容/分片边界冒烟
    test_integration.py        # 与 rg 差分 + 边界/并发/信号/EPIPE
  bench/
    README.md
    bench.py                   # 合成数据、计时、差分校验、基线检查
    baseline_small.json
  docs/
    memory-safety-guide.md     # 已从 fnd 复制，保留来源说明
    mtgrep.1                   # 手写或生成 man page
```

模块依赖方向：`main -> cli -> {traverse, search, output, regex, ignore, glob, simd, util}`；
`traverse` 只负责发现候选文件并投递文件批次，不包含内容匹配逻辑；`search` 只处理单个文件
及其行/匹配，不负责目录扫描；`output` 不感知遍历队列，只接收“待输出记录/原始字节”。

### 3.2 核心数据结构（建议）

```c
struct mtgrep_options {
    /* 模式/匹配 */
    bool fixed_strings;       /* -F */
    bool ignore_case;         /* -i */
    bool smart_case;          /* -S */
    bool invert_match;        /* -v */
    bool word_regexp;         /* -w */
    bool line_regexp;         /* -x */
    bool pcre2;               /* -P（默认也使用 PCRE2 引擎，选项保留） */
    bool multiline;           /* v0.1 可报未实现或仅单行 */
    struct pattern_set patterns; /* -e/-f/位置 PATTERN，支持 OR */
    uint64_t max_count;       /* -m，0 表示不限 */
    uint32_t before_ctx, after_ctx; /* -B/-A/-C */
    bool count_only;          /* -c */
    bool files_with_matches;  /* -l */
    bool files_without_match; /* --files-without-match（P1） */
    bool quiet;               /* -q */
    bool line_number;         /* -n / 默认自动 */
    bool column;              /* --column */
    bool byte_offset;         /* -b */
    bool only_matching;       /* -o */
    bool no_heading;          /* 默认非 tty 无 heading */
    bool color;               /* --color=never/auto/always */
    bool null_sep;            /* -0 */
    bool text;                /* -a 搜索二进制 */
    uint32_t max_columns;     /* -M，0 不限 */
    bool max_columns_preview;
    bool follow;              /* -L */
    uint32_t max_depth;       /* -d */
    int threads;              /* -j，0=available_cpus 自动 */
    /* 目录/过滤 */
    bool hidden;              /* --hidden */
    bool no_ignore;           /* --no-ignore */
    bool require_git;         /* 默认 true */
    bool ignore_parent;
    bool global_ignore;
    char **ignore_files; size_t n_ignore_files;
    struct glob_set *globs;   /* -g / -G / --iglob */
    struct type_set *types;   /* -t / -T / --type-add/clear */
    bool one_file_system;
    uint32_t shard_chunk;     /* 默认 16384，MTGREP_SHARD_CHUNK */
    uint32_t batch_files;     /* 每个文件批次名字数上限，默认 256~1024 */
};
```

```c
/* 工作项类型：目录分片 / 文件批次 */
enum work_kind { WORK_DIR, WORK_DIR_SHARD, WORK_FILES };

struct work_item {
    enum work_kind kind;
    /* 目录工作项 */
    char *fs_dir, *disp_dir;      /* 绝对/相对显示路径（按需分配） */
    struct ignore_set *ignore;    /* 引用计数共享父链 */
    struct id_node *chain;        /* -L 环检测祖先 (dev,ino) 链 */
    int dirfd;                    /* 拥有所有权，-1 表示无 */
    /* 目录分片：名字连续块，切片零拷贝 */
    char *names; size_t names_len;
    struct dent_ref *dents; size_t ndents;
    /* 文件批次：目录路径或 dup 的 dirfd + 名字块 */
    int file_dirfd;               /* 可为 -1，需按预算/EMFILE 回退路径打开 */
    char *file_dir_fs, *file_dir_disp;
    char *file_names; size_t file_names_len;
    struct file_ent *files; size_t nfiles;
    /* 通用 */
    uint32_t depth;
    int root_idx;
    bool in_git_repo;
    struct work_item *next;       /* 若需批量窃取/链表 */
};
```

关键约定：

- **文件名与内容都不是 C 字符串安全假设**：用 `(ptr,len)` 传递；显示路径允许非 UTF-8 原样
  输出（默认不做 lossy 转换；颜色模式下只对匹配片段做字节级包裹）。
- **目录扫描不 stat 每个文件**：`d_type` 足够区分普通文件/目录/符号链接；只有 `DT_UNKNOWN`
  且需要类型/跟随/`-L` 时才批量 `statx`。
- **文件批次不保存指向目录工作项缓冲的指针**：复制名字到连续块（与 fnd 相同），或直接由
  扫描 worker 同步搜索小目录中的文件；异步投递必须复制所有权。
- **FD 预算**：文件批次若携带 dup 的 dirfd，全局同时持有的目录 fd 必须有上限（例如
  `max(64, threads * 8)`）。超过预算时：不再为批次保留 dirfd，改为发布目录路径，由消费
  worker 打开目录 fd；遇到 `EMFILE`/`ENFILE` 时降级路径打开、减少并发或报错退出，不能
  fd 泄漏或静默丢结果。所有 `dup` 的 fd 在批次销毁时关闭。
- **队列生命周期**：`outstanding` 统计“已入队未完成”的工作项数；worker 空闲时在
  `outstanding > 0` 时等待条件变量，generation 防止丢失唤醒；停止时释放队列中所有项。
  可复用 fnd 的 `ws_*`/`gq_*` 设计，但把共享的 `worker_pop` 中的临时数组改为 worker
  私有存储或固定小栈数组，避免大对象栈溢出。

### 3.3 执行流程

```text
parse_cli
  -> 编译 pattern（fixed/literal 或 PCRE2+JIT，并提取 conservative 预过滤字面量）
  -> 初始化 outputs / worker 池（惰性启动 helpers）
  -> 校验 roots：grep 语义与 rg 对齐（不存在/非目录根报错并最终退出 2；不可访问目录按
     rg 行为处理并验证，不允许崩溃）
  -> 根目录 work_item 入队
worker loop:
  pop work_item（本地 deque -> 窃取 -> 全局队列）
  switch kind:
    WORK_DIR / WORK_DIR_SHARD:
      getdents64 大缓冲读取（分片起始 offset 用 lseek 或逐个跳过已处理项）
      过滤隐藏/忽略/glob/type/max-depth/one-file-system
      目录项分类：
        - 目录 -> 构造子目录 work_item（忽略规则子链）
        - 常规文件 -> 放入当前目录的待搜文件列表
        - 符号链接：默认不跟随（与 rg 一致）；-L 时按目标类型处理/环检测
        - 特殊文件：默认跳过（FIFO/设备/socket；-a 也不应阻塞打开）
      对大型目录项列表按 MTGREP_SHARD_CHUNK 切分目录分片（如 fnd），
      对文件列表按 batch_files 构造 WORK_FILES 批次
    WORK_FILES:
      逐个文件：
        openat(dirfd 或 dir path, name, O_RDONLY|O_CLOEXEC)（不阻塞特殊文件；
         可先按 d_type/已知类型过滤，仅普通文件打开）
        流式读取 + 搜索（见第 4 节）
        结果写入 worker 私有输出缓冲；达到阈值/批次结束 flush
        按 -q/-l/-m/全局停止条件更新原子 stop
  worker 退出：flush 输出、释放缓冲/PCRE2 match_data/ring
主线程：join workers -> flush -> 输出错误/统计 -> 返回退出码
```

### 3.4 退出码与错误语义（对齐 ripgrep）

- `0`：至少找到一个匹配（或 `-l` 找到至少一个匹配文件 / `-q` 找到匹配）。
- `1`：没有找到匹配（包括 `-v` 下无反向匹配、`-l` 无匹配文件）。
- `2`：参数错误、正则编译错误、I/O 错误（缺失/非目录根等）；与 rg 一致。
- `-q/--quiet`：找到第一个匹配立即停止并返回 0；没有返回 1；错误仍为 2。
- 管道关闭（EPIPE）：写 stdout 失败后立即置停止标志、停止遍历/搜索并清理，退出码与 rg
  对齐（实现后实测确认；v0.1 至少不能因 SIGPIPE 崩溃或无限写，需在集成测试中固定）。
- 不可读目录/文件：跳过并继续，不返回 2 除非根路径本身出错；stderr 报告策略与 rg 对齐
  （差分测试只比较 stdout/rc 时可接受 stderr 文案差异，但不得把普通子目录错误升级成退出 2）。
- 输出顺序不保证；同一文件内匹配行/上下文保持递增顺序。

---

## 4. 搜索语义与性能核心设计

### 4.1 模式引擎分层

1. **字面量快速路径（最高优先级）**
   - 当 `-F/--fixed-strings` 且只有单个模式，或默认正则经保守提取得到完整字面量且无
     `^`/`$`/`\b` 等行边界/词边界约束时，走自定义字面量引擎。
   - 大小写敏感：长度 1 用 `memchr`，长度 >1 用 `memmem`（glibc 已 SIMD），或直接使用
     自写 AVX2 first-byte + `memcmp`（基准选择更快的实现并保留标量回退）。
   - 大小写不敏感（仅 ASCII 折叠）：复用 fnd `fastscan.c` 的 AVX2 fold + 标量 fallback；
     `smart-case` 规则与 rg 一致：模式不含大写 ASCII 字母时忽略大小写，否则区分大小写。
   - 多模式：逐模式匹配并合并；性能敏感时提取共同/最短字面量做预过滤，避免错误跳过（只有
     所有模式都必须包含的公共字面量才能整文件预过滤）。
2. **PCRE2 正则路径**
   - 编译一次（PCRE2 8-bit + JIT），共享只读 code；每 worker 私有 `match_data` 与 JIT stack。
   - 从模式中保守提取 mandatory literal（参考 fnd `regex_extract_literal`，但要处理
     alternation/量词/字符类/`^$`/`\b`/大小写；提取不确定就返回 NULL）。
   - 文件级预过滤：若提取到 mandatory literal（且大小写/换行处理正确），先 SIMD 搜索整个
     读入块；不存在则跳过该文件/块的逐行 PCRE2 调用。
   - 行级匹配：按行切片调用 `pcre2_match`；`-w`/`-x` 用模式包装或匹配后边界检查实现，
     与 rg 输出对齐需差分验证。`-P` 可接受，默认也可统一用 PCRE2；文档说明与 rg Rust regex
     的差异（PCRE2 backtracking 支持更多语法，不支持的语法报错信息不同）。
   - **v0.1 统一按字节匹配**（不启用 PCRE2_UTF/UCP），保证非 UTF-8 文件不报错；README 明确
     说明 Unicode 属性/编码选项为 P2。ASCII 内容与 rg 兼容，差分测试以字节/ASCII 为主。
3. **多模式与反向匹配**
   - `-v` 时不能仅凭“整文件未出现字面量”跳过：若确定整文件无任何模式匹配，则所有行都是
     匹配行；可以快速输出整文件（注意二进制检测、行号、`-m`、`-c`、上下文、`-l` 的语义）。
   - `-l`/`--files-with-matches`：单文件命中第一个匹配后立即停止读取该文件，输出路径；
     继续其他文件。
   - `-q`：全局停止。
   - `-m N`：每个文件最多输出 N 条匹配行（rg 语义：达到 N 后停止该文件；上下文处理需
     验证）。`-c` 输出每个文件匹配行数（0 是否输出取决于 rg 选项 `--include-zero`）。
   - `-o`：只输出匹配片段；同一行多个匹配的顺序与 rg 一致；需保存行内匹配区间。

### 4.2 流式读取与行边界（正确性关键）

- 每 worker 复用读缓冲（建议 128KB~256KB，实测调优）；大文件分块读取，**不整体读入内存**
  以控制 RSS 与恶意大文件风险。超过可配置 `--max-filesize`（P1）直接跳过。
- 用行状态机处理跨块行：
  - 缓冲中查找 `\n`（`memchr`，无 `\n` 的块保留为 partial line）；
  - 行内容由多个块拼接时，保存 partial 到每 worker 的可扩容行缓冲（检查溢出，不假设
    固定行长）；`\r\n` 默认保留 `\r` 还是按 rg 处理需实测对齐（P1 支持 `--crlf`）；
  - 文件末尾无换行的最后一行必须正常匹配与输出。
- **快速路径与流式行处理的结合**：
  - 对字面量且 `!invert && before==0 && after==0 && !only_matching`（可推广到 count）：
    先在块内用 SIMD 搜索整个模式；若本块内无匹配且不是跨块边界的半个模式，可跳过该块的
    逐行扫描（仍统计行号/字节偏移时用 SIMD `memchr('\n')` 或仅在需要输出时计算）。
  - 跨块匹配：保留 `pattern_len - 1` 字节重叠，或在块尾保留 partial line 到下一个块再
    统一在行内匹配，避免遗漏跨越读缓冲边界的匹配；重叠/partial 处理必须写专门单元测试。
  - 二进制检测：读取首块（或前 8KB）用 `memchr(buf, '\0', n)`；默认遇到 NUL 视为二进制并
    跳过（与 rg 默认语义对齐并用差分测试确认 “binary file matches” 消息是否输出）；`-a/--text`
    关闭跳过并允许 NUL 字节原样输出；`--binary`、`-uuu` 等 P2。
- 行号：`uint64_t`，按 `\n` 递增；列号按字节偏移 +1（`--column`）；`-b/--byte-offset`
  用 `uint64_t` 累计文件内字节偏移；所有加和检查溢出。
- 超长行：行缓冲动态增长但设置合理上限/错误处理（例如 `SIZE_MAX` 检查，可参考 rg
  `--max-columns` 跳过/预览输出长度而非崩溃）；`-M/--max-columns` 在输出阶段截断。
- 非 UTF-8：字节透明处理，不调用依赖 NUL/UTF-8 的字符串函数；输出按原始字节写。

### 4.3 上下文（-A/-B/-C）

- 每文件维护 before 环形缓冲（深度 `before_ctx`，检查上限防超大分配）；after 计数器。
- 多个匹配区间之间用分隔符 `--`（rg 在上下文分隔时的格式；具体格式以 rg 差分测试固定）。
- 上下文行格式与匹配行格式的字段分隔符不同（rg 中常见 `path-line-text` vs
  `path:line:text`；以实测/差分测试为准，不要凭记忆实现）。
- `-A/-B/-C` 与非零上下文禁用“整文件预过滤快速跳过”的简化，但仍可对无匹配块只统计而不
  输出；保持逻辑清晰，性能优化放后面。

### 4.4 输出格式

- 默认非 TTY：`path:line:content` 或多文件/目录时带路径；单文件默认无路径前缀/按 rg
  规则；`-n` 控制行号；`-H/-I`（`--with-filename/--no-filename`）P1；`--null`/`-0` 路径
  以 NUL 结尾（文件列表模式）。**不要凭记忆定死格式：集成测试直接用 `/opt/code/C/tools/ripgrep/rg`
  生成期望输出并差分。**
- 颜色 `--color=never|auto|always`：auto 仅在 stdout 为 TTY 且未 `-0`/`--json` 时启用；
  颜色码（path/line/column/match）遵循 `LS_COLORS`/rg 默认颜色，差分测试启用
  `--color=always` 对比字节序列。v0.1 至少支持 path/line/match 三类。
- 输出缓冲：每 worker `out_buf` 256KB，`append_bytes` 检查扩容溢出；flush 时单锁整块写，
  `write_all` 处理 EINTR/partial/EPIPE；EPIPE 置 `pipe_error` 与全局 stop，避免继续搜索。
- 统计模式建议 `MTGREP_STATS=1` 输出（stderr）：`threads dirs_scanned files_opened
  bytes_read files_matched lines_matched outputs read_syscalls openat regex_calls
  prefilter_skips simd=avx2/scalar`，用于解释基准差异；`MTGREP_STATS_JSON=1` 可选。

### 4.5 目录遍历与过滤语义

- 默认行为对齐 rg：忽略隐藏项、遵守 `.gitignore`（默认要求处于 git 仓库，除非
  `--no-require-git`）、支持 `.ignore`、`.rgignore`、`.git/info/exclude`、父目录忽略文件、
  全局 gitignore、`--ignore-file`、嵌套仓库边界、`.git` 为目录或文件（worktree/submodule）。
- `-u/--unrestricted` 可重复：`-u` 关闭 ignore，`-uu` 同时包含隐藏，`-uuu` 同时搜索二进制
  （与 rg 对齐；实现解析时记录计数）。
- `-g/--glob`、`--iglob`、`-G/--glob-not`：支持 `!` 反选与目录剪枝；glob 匹配相对路径/
  basename 规则对齐 rg（差分测试验证）。`-t/-T/--type-add/--type-clear`：内置常见类型
  （c, cpp, go, js, ts, json, md, py, rust, sh, txt, yaml 等），`--type-list` 列出自定义表；
  type 与 glob 优先级与 rg 对齐。
- `-d/--max-depth`、`--max-filesize`、`--one-file-system`、`-L/--follow`（含环检测）：
  P1 完整实现，测试边界（深度 0/1、超大深度、loop、断链）。
- 根路径处理：普通文件根直接搜索该文件（rg 支持 rg pattern file）；目录根递归；显式缺失
  根报错并最终退出 2；多个根按 rg 语义；默认无路径用 `.`。
- 目录分片：单个大目录 `effective >= batch_threshold` 且多线程时，把目录项按
  `shard_chunk` 切片提交。**分片读取目录项需要按 `d_off`/lseek 从指定 offset 继续**，
  或直接由一个 worker 一次读完大目录后构造多个“文件批次/子目录项”，避免多个线程同时
  getdents 共享 offset 的竞态；v0.1 更简单可靠的方案：**单 worker 负责读完整目录，但把
  文件列表切成多个 `WORK_FILES` 批次和子目录工作项异步派发**。只有在基准证明单目录
  getdents 串行是瓶颈时，再实现真正并行目录分片（使用每片独立打开的 dirfd + lseek 到
  起始 offset，或 fnd 的 shard 设计），并加正确性测试（同一目录条目恰好处理一次）。
- 目录扫描顺序不影响结果；子目录工作项与文件批次都通过同一调度器派发，优先把文件批次
  排入本地队列，让内容搜索尽早与目录扫描重叠。

---

## 5. CLI 兼容子集（按优先级）

所有选项解析与校验失败返回 2；帮助 `-h/--help`、版本 `-V/--version` 返回 0。
解析采用显式 `struct options`，不自动猜测模式。P0 先实现并测试，P1 第二阶段，P2 有余力再做。

### P0（v0.1 必须）

- `PATTERN [PATH...]`，`-e/--regexp PATTERN`（可重复，OR），`-f/--file FILE`（可重复，
  每行一模式；空文件行为与 rg 对齐）。
- `-F/--fixed-strings`、`-i/--ignore-case`、`-s/--case-sensitive`、`-S/--smart-case`、
  `-v/--invert-match`、`-w/--word-regexp`、`-x/--line-regexp`。
- `-P/--pcre2`（接受；默认引擎也使用 PCRE2 + 字面量快路径）、`--no-unicode`/`--unicode`
  解析为兼容占位（v0.1 按字节，README 写明）。
- `-n/--line-number`、`-N/--no-line-number`、`--column`、`-b/--byte-offset`、
  `-o/--only-matching`、`-c/--count`、`-l/--files-with-matches`、`-L/--follow`（注意
  rg 中 `-L` 是 follow，不是 list；文件名列表用 `-l`）、`-q/--quiet`、`-m/--max-count`。
- `-A/-B/-C/--after-context/--before-context/--context`（含参数校验：负值/超大值报错 2）。
- `-j/--threads N`（`0` 或未指定=可用逻辑 CPU 数，封顶合理上限，解析错误报 2）。
- `-H/--with-filename`、`-I/--no-filename`、`-h/--help`（rg `-h` 是 help）、`-V/--version`。
- 忽略/隐藏：`--hidden`、`--no-ignore`、`--no-require-git`、`--no-ignore-parent`、
  `--no-ignore-global`、`--ignore-file PATH`、`-u/--unrestricted`（可重复，P0 至少支持
  `-u`/`-I`/`-H` 单次语义，重复计数 P1）。
- 过滤：`-g/--glob`、`--iglob`、`-G/--glob-not`（P0 至少 glob 主路径）、`-d/--max-depth`、
  `--max-filesize`（P1）、`-t/--type`、`-T/--type-not`（P0 常见类型）、`--type-add`。
- 输出：`--color=never|auto|always`、`-0/--null`、`-M/--max-columns`（P1）、
  `--max-columns-preview`（P2）、`-a/--text`、`--no-ignore` 等。
- `--` 结束选项；以 `-` 开头的模式需用 `-e` 或 `--`；参数缺失/重复冲突/非法值返回 2 并
  在 stderr 给出清晰错误。

### P1（第二阶段）

- `--files`（列出将搜索的文件）、`--files-without-match`、`--include-zero`、
  `--count-matches`（rg 有）、`--passthru`、`--heading`/`--no-heading`、
  `--null-data`/`-z` 中的 `--null-data`（注意 `-z` 在 rg 是 search-zip，不要混淆）、
  `--field-match-separator`、`--context-separator`、`--path-separator`、`--block-buffered`/
  `--line-buffered`、`--binary`、`--crlf`、`--one-file-system`、`--type-list`、
  `--type-clear`、`--ignore-file-case-insensitive`/`--glob-case-insensitive`。
- `-uuu` 完整展开、`-p/--pretty`（等价 `--color=always --heading -n` 的常用组合，按 rg 实测）、
  `--stats`/`--debug` 可选。
- `--multiline`（可先明确报不支持或仅支持基本跨行；不要声称完整兼容）。

### P2（后置/可选）

- `--encoding`、`--search-zip`、`--pre`、`--json`、`--hyperlink-format`、`--sort`、
  `--mmap`、`--no-unicode` 完整 Unicode 语义、`--auto-hybrid-regex`、`--engine` 等。
- 未实现选项必须报清晰的“不支持”错误（退出 2），不能静默当成无操作影响结果。

### 类型/glob 兼容策略

- 内置 type 列表从 ripgrep 常见定义精选；`--type-list` 输出格式与 rg 对齐（差分测试可
  只对共同类型做集合比较）。
- 所有 glob/ignore 规则使用 fnd 已验证的匹配器；新增 `.rgignore` 与 rg 特定 glob 语义时
  必须补单元测试和与 rg 的差分测试（包括 `!` 反选、目录模式、`**`、大小写、锚定）。

---

## 6. 性能工程：如何实际超过 ripgrep

### 6.1 基准与验收标准

**基准脚本 `bench/bench.py` 必须首先建立**，禁止在没有基线的情况下“猜优化”。要求：

- 参考二进制默认 `/opt/code/C/tools/ripgrep/rg`，可用 `--rg PATH` 覆盖；mtgrep 默认
  `build/mtgrep`；二者都必须可执行，失败直接报错。
- 生成可复现的合成数据集（使用固定种子；数据目录可由 `--data-dir` 复用）：
  1. `small-tree`：例如 40k~100k 个小文件（0.2KB~8KB），64 个目录 x 若干子目录，内容
     含 C/文本/日志混合，约 30% 命中，包含 `.gitignore` + `node_modules` 忽略场景。
  2. `large-files`：例如 256~512 个 1MB 文本文件（~256MB~512MB），包含目标模式与大量
     非命中内容，测试流式读取/长行/二进制 NUL。
  3. `single-dir`：单目录大量文件（如 50k）测试大目录扫描与文件批次。
  4. `deep-tree`：64 层深目录 + 文件，测试路径处理与工作窃取。
  5. `mixed-real`：可用真实源码目录或生成源文件树，测试 `-t c`/`-g '*.c'`/忽略规则。
- Workload 矩阵至少：
  - 字面量命中与完全不命中：`-F pattern`（单引号纯字面量）、默认正则简单词；
  - `-i pattern`（大小写不敏感）、`-S`；
  - `-l pattern`（只列文件）、`-c pattern`、`-q pattern`、`-n`；
  - `-g '*.txt'`、`-t c`、`--no-ignore`、`--hidden`；
  - 上下文 `-C 2`（P1）、`-v pattern`（P1）；
  - 输出 sinks：`null`（stdout=/dev/null）、普通文件、pipe、慢消费者；
  - `-j 1`、`-j 4`、默认线程；缓存 `hot`（基础）与 `cold`（fadvise drop_cache 尽力）。
- 每组命令：
  - 先跑一次预热，随后 `runs` 次计时（默认 5），记录 min/p50/p95/median；
  - **输出正确性校验**：对 stdout 排序后比较完整集合/hash 与 rc；默认对 mtgrep 与 rg
    使用相同参数（rg 的 `--color=never` 等按需加，测试脚本统一规范化）；超过阈值
    （如 2,000,000 行）可只比较行数/哈希抽样并打印提示；
  - 大输出时统一重定向 `/dev/null` 或文件，避免 Python 管道成为瓶颈；需要对 pipe/slow
    场景单独测。
- **性能验收门槛（硬性）**：
  - 功能/正确性差分测试 100% 通过。
  - 在默认多线程（12 逻辑 CPU 环境）下，`small-tree`、`large-files`、`single-dir`、
    `deep-tree`、`mixed-real` 的 P0 核心 workload（至少 `-F` 命中/不命中、默认简单正则、
    `-l`、`-i`、`-q`）中位耗时相对 rg 的几何平均加速比 **>= 1.10x**，且单 workload
    不得稳定慢于 rg 超过 5%（若某 workload 因功能差异/测量噪声慢，必须记录原因并争取
    优化到不低于 rg；不能用关闭功能/不输出结果作弊）。
  - 单线程 `-j1` 下几何平均 **>= 1.00x**（优先也争取 >1.05x），证明核心引擎不靠超线程
    堆砌；若单线程稍慢但多线程胜出，需记录并分析。
  - 启动延迟（tiny tree / empty dir）不显著慢于 rg；RSS 与 FD 不超过合理上限（基准记录
    maxrss、page faults、context switches、max_open_fds）。
  - `python3 bench/bench.py --check-baseline bench/baseline_small.json` 回归数 0；
    基线文件在首次实现通过后按当前机器生成并提交。
- 基准脚本还应支持 `--profile`（strace 统计 `openat,getdents64,statx,read,write,
  io_uring_enter`；perf stat 可选但工具缺失不失败）和 `--metrics`（fork/wait4 rusage +
  `/proc/<pid>/fd` 采样），方便解释每次优化收益。

### 6.2 针对 ripgrep 的优化路线（按收益排序）

1. **消除 per-file path 解析开销**：目录扫描持有 `dirfd`，文件批次用
   `openat(dirfd, name, O_RDONLY|O_CLOEXEC)`（配合 FD 预算/回退），避免每个文件都从
   CWD 走完整路径解析（尤其在深目录/长路径）。
2. **批量目录项 + 文件批次**：不为每个文件/目录项 malloc 工作对象；连续名字块 + 零拷贝
   切片；按目录批量提交文件任务，减少队列 CAS 和线程唤醒；FND 式工作窃取保证负载均衡。
3. **流式读缓冲复用 + 少 syscall**：每 worker 复用 128KB~256KB 缓冲（实测调优），小文件
   一次 read 读完；避免 `fstat`（仅当需要大小时才 stat）；`read` 返回 0 结束；不要
   per-file mmap（mmap/munmap TLB 与 syscall 开销对大量小文件通常更差；大文件可后续
   实验 `--mmap` 并与 rg 对比）。
4. **先字面量扫描，后逐行**：命中密度低时，用 `memmem`/AVX2 在块内找模式，未命中块不做
   行切分/正则调用；用 `pcre2_match` 前必须经过 mandatory literal 预过滤。
5. **SIMD 预过滤与行扫描**：运行时分派 AVX2（`__builtin_cpu_supports("avx2")` + target
   属性，与 fnd `fastscan.c` 同模式），标量回退 + `MTGREP_SIMD=0` 差分；用 `memchr`
   找换行/NUL；避免手写比 glibc `memchr/memmem` 更差的实现——用基准选择。
6. **减少输出与锁开销**：worker 私有 256KB 缓冲，整块加锁 write；`/dev/null` sink 下
   仍按块写避免逐行 syscall；颜色/行号等格式在缓冲区直接拼接，避免 `snprintf` 多次调用
   与临时分配（用整数转换辅助函数）。
7. **调度优先级**：目录扫描尽快产出文件批次；文件批次优先于继续扫描子目录，让内容读取
   （I/O + CPU）与目录遍历重叠；小目录内文件直接在当前 worker 同步搜索（免一次队列/
   搬运），大目录才切文件批次并行。
8. **启动与线程**：延迟创建 helper 线程（首个任务单线程跑，确有并发提交才创建），
   避免空目录/单文件启动慢于 rg；线程数绑定可用 CPU（`sched_getaffinity`），显式 `-j`
   允许覆盖但设上限（如 256）。
9. **可选 io_uring**：先不做；只有在 strace/perf 证明 open/read/stat 是瓶颈且
   `io_uring` 批量读取/statx 能稳定提升时再引入，必须有运行时探测、同步回退、
   `MTGREP_NO_URING=1` 和单独差分测试。不要为了使用 io_uring 引入不稳定复杂度。
10. **避免算法陷阱**：不在无匹配的大文件上逐行调用 PCRE2；不对每行调用 `strlen`；
    不在热路径 `printf`/`malloc`；不让输出排序；不让 Python 基准的 stdout 管道成为瓶颈；
    不默认 `-L`/stat；不把 1MB 文件整体反复拷贝（用 read 缓冲 + 行状态；跨块匹配用
    部分行/重叠正确实现）。

### 6.3 性能调优记录要求

每次优化必须：
1. 先跑 `bench.py --quick` 保存优化前结果；
2. 改动后同参数复跑，记录相对 rg 与自身基线的中位耗时变化；
3. 若使用新环境变量/阈值，写进 README 与 bench README；
4. 若性能回退超过 5% 或有稳定回退，回滚或重新设计；
5. 在 CHANGELOG/提交信息记录优化点与数据依据。

---

## 7. 内存安全与测试矩阵

### 7.1 构建配置（CMake，参考 fnd）

- 项目：`cmake_minimum_required(VERSION 3.16)`，`project(mtgrep VERSION 1.0.0 LANGUAGES C)`，
  C11/gnu11，`find_package(PkgConfig)`、`find_package(Threads)`、`pkg_check_modules`
  `liburing`（若暂不使用可先不链接 uring，但保留可选开关）、`libpcre2-8`、
  `find_library(jemalloc)`。
- 选项：`MTGREP_ASAN=ON`（`-fsanitize=address,undefined -fno-omit-frame-pointer -g`，
  link 同样）、`MTGREP_TSAN=ON`（`-fsanitize=thread`）、`MTGREP_SIMD=ON`（定义
  `MTGREP_ENABLE_SIMD=1`）；警告 `-Wall -Wextra -Wno-unused-parameter`；`_GNU_SOURCE`。
- 测试目标：`mtgrepcore` 静态库 + `mtgrep` 可执行 + `tests/test_unit`、`tests/test_fuzz`、
  python 集成测试（`find_program(Python3)`，传 `MTGREP_TEST_RG` 配置/环境变量，默认
  `/opt/code/C/tools/ripgrep/rg`；显式路径不存在/不可执行直接失败）。
- 安装（P1）：binary/man/completions，GNUInstallDirs；README 写明构建、测试、sanitizer、
  基准命令。

### 7.2 单元/fuzz/集成测试最低覆盖

| 类别 | 必测内容 |
|---|---|
| 模式解析 | P0 选项、非法值/缺参数、`--`、`-e`/`-f` 多模式、空模式/空文件、冲突选项返回 2 |
| 字面量/正则 | 大小写/智能大小写、整行/词边界、多匹配、跨读缓冲边界的模式（构造 128KB 边界上匹配）、无用字面量前缀的 alternation/量词不误跳过 |
| 行/读取 | 文件末尾无换行、空文件、仅换行、CRLF、超长行（> 1MB）、多块文件、NUL/二进制、非 UTF-8 字节行、`-a` 原样输出 |
| 上下文/计数/列表 | 连续/非连续匹配上下文、首/尾行上下文、重叠上下文组、`-c`/`-l`/`-v`/`-m`/`-o`/`-q` 组合、`--max-count=0` 边界 |
| 目录/忽略 | `.gitignore`/`!`/锚定/目录限定/`**`、`.ignore`/`.rgignore`、`.git` 文件/目录、嵌套仓库、父目录/全局忽略、`--no-ignore`/`--hidden`/`-u`、`-g`/`--iglob`/`-G`、`-t/-T`、`-d`、`-L` 环与断链、不可读目录、非 UTF-8 文件名 |
| 并发/停止 | `-j 1/4/12` 输出集合一致；`-q` 早停；SIGINT 及时退出（130/信号）且无泄漏；EPIPE 立即停止、退出码稳定；慢消费者输出不丢/不损坏；队列窃取压力；TSan |
| 边界/安全 | 空/单字节/超长路径/超长参数；整数上限（`-m`、`-A/-B/-C`、`-M`、`-j`、`-d`、行号/偏移接近上限的模拟）；`realloc` 扩容溢出；`snprintf` 截断；随机 fuzz（模式/内容/选项组合）不崩溃、不泄漏、不 UB |
| 差分 | 固定树 + 随机树（固定种子）与 `/opt/code/C/tools/ripgrep/rg` 比较 stdout 排序集合、行格式、退出码；覆盖 P0/P1 选项与忽略/过滤/上下文矩阵 |

### 7.3 Sanitizer/静态分析/CI 门禁

参照 fnd memory-safety-guide 第 3、5 节执行并写入本项目 CI（若添加 workflow）：

```bash
# Release
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure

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
```

额外要求：
- `MTGREP_SIMD=0` 与默认 SIMD：集成测试所有相关用例输出一致。
- 长期早停测试（`-q` + 大目录树、SIGINT、EPIPE、`-m 1`）必须在 ASan/LSan 下无泄漏。
- `cppcheck`/`clang-tidy`/`scan-build`（可用时）无未处理高价值告警；Valgrind（禁用
  io_uring：`MTGREP_NO_URING=1`）跑单元测试无泄漏/非法读写。
- fuzz smoke 纳入 ctest（固定种子、限时 120s 内）。

---

## 8. 实施阶段与交付清单

### 阶段 0：项目骨架（半天级）

- 创建目录结构、`CMakeLists.txt`、README、`.gitignore`（`LICENSE` 与
  `docs/memory-safety-guide.md` 已存在；`code_sample` 为 fnd 参考代码合集）。
- 建立 `main`、`cli`、`util` 骨架；`mtgrep --version`/`--help` 可运行；Release/ASan/TSan
  三个构建配置可配置并编译空测试。
- 交付：`cmake ... && ctest` 通过；基础 xmalloc/checked grow 工具与单元测试。

### 阶段 1：单文件搜索正确性（核心语义）

- 实现 pattern 编译（fixed literal + PCRE2 JIT + 保守字面量预过滤）、`simd.c` 字面量/
  CI/换行/NUL 扫描（AVX2 + 标量，`MTGREP_SIMD=0`）、流式读取与行状态机、二进制检测、
  输出格式化（默认、`-n`、`-c`、`-l`、`-q`、`-v`、`-i/-S`、`-w/-x`、`-m`、`-o`、`-C`
  P1 可后移）。
- 实现 `output.c` 缓冲/EPIPE/颜色基础；退出码 0/1/2。
- 集成测试开始与 `/opt/code/C/tools/ripgrep/rg` 单文件/多文件差分（固定树）。
- 交付：单文件与显式文件列表场景功能测试全通过；unit + fuzz smoke 覆盖跨块匹配/长行/
  二进制/非 UTF-8/整数边界。

### 阶段 2：多线程目录遍历与过滤

- 移植/改编 fnd 的 `queue.c`、`ignore.c`、`glob.c`（保留来源许可）；实现目录扫描、
  ignore/隐藏/glob/type/max-depth、工作窃取调度、惰性 helper、文件批次、FD 预算与回退；
  `-j` 线程控制；`-L` 环检测（P1 完整）。
- 集成测试扩展：忽略规则边界、嵌套仓库、隐藏/`-u`、glob/type、随机树差分（固定种子，
  与 rg 比较输出集合和 rc）、不可读/缺失根、符号链接环、并发不同线程数输出一致。
- 交付：多目录树搜索正确；ASan/TSan 通过；`MTGREP_STATS=1` 输出基本计数。

### 阶段 3：性能优化与基准门禁

- 先写 `bench/bench.py`（数据集生成、预热/多轮、输出集合校验、JSON/基线、metrics/
  profile 可选项）并生成首次 baseline。
- 按第 6.2 节顺序优化：openat 相对路径、文件批次、缓冲区复用、字面量整块预过滤、
  SIMD、输出缓冲、调度优先级、启动线程优化；每次优化记录基准数据。
- 若需要可选 io_uring：仅作为实验/fallback，保留开关与测试，不达标不启用。
- 交付：`bench.py --quick` 与多轮基准可重复；达到第 6.1 节性能门槛（或记录差异并继续
  优化）；`--check-baseline` 回归 0；strace/perf 证据说明 syscall/CPU 开销。
- 注意：若首轮基准达不到超过 rg，优先分析真实瓶颈（strace/perf/统计计数）再优化；
  不要用减少输出/关闭功能/忽略二进制检测等作弊方式。

### 阶段 4：完善与发布准备

- 补齐 P1 常用选项（上下文验证、`--files`、`--files-without-match`、`--include-zero`、
  `--one-file-system`、`--type-list`、`--crlf` 等）；未实现选项清晰报错。
- 完整测试矩阵 + ASan/TSan/valgrind/静态分析；CI workflow（Release/ASan/TSan/bench
  smoke）；README 包含构建、使用、兼容差异、性能数据与环境变量；man page；CHANGELOG；
  版本 `1.0.0`；可参考 fnd 的发布打包流程（可选，不要求第一阶段）。
- 交付：全部测试通过、文档完整、性能基线提交、可复现构建。

---

## 9. 给实施 agent 的明确注意事项（避坑清单）

1. **不要先写优化后补正确性**：先完成单文件语义与差分测试，再上多线程/性能路径；
   否则 SIMD、预过滤、跨块读取的错误极难定位。
2. **差分测试以真实 rg 为准**：输出格式、颜色转义、上下文分隔符、退出码、忽略规则、
   二进制提示等不要凭记忆写死；测试脚本直接运行 `/opt/code/C/tools/ripgrep/rg` 生成期望。
   注意 rg 默认智能终端行为（颜色/行号/heading）；测试固定 `--color=never`、显式 `-n`/
   非 TTY 管道，确保两边可比。
3. **性能先保证不变量**：每个 worker 私有缓冲与 match_data；输出只经 output 模块；共享
   配置只读；工作项所有权清晰；停止时所有队列项/批次/缓冲释放。
4. **跨块边界是最大正确性风险**：构造专门测试让模式跨越 128KB/256KB 读边界；行跨块；
   `\r\n`；文件尾无换行；NUL 在前/在中/在后。使用 `posix_fadvise`/overlap/partial line
   都不得漏报或重报。
5. **二进制与超长行不能 DoS**：NUL 检测用 `memchr`；超长行动态增长检查溢出并支持
   `--max-columns`；超大上下文/计数校验上限；对 FIFO/设备文件默认跳过不要阻塞打开（需
   根据 `d_type` 过滤普通文件；`rg` 对显式文件参数的行为用差分确认）。
6. **FD 与路径**：不要为每个文件保留 open dirfd 不受控；处理 `EMFILE`；非 UTF-8 路径
   使用 `(ptr,len)`；超长路径不依赖 `PATH_MAX` 固定栈缓冲（fnd 用 dirfd 链，mtgrep 至少
   动态路径 + openat）。
7. **线程退出与信号**：信号处理只原子置位；worker 在等待条件变量时也要能被停止唤醒；
   `-q`/EPIPE/SIGINT 停止后 join 所有线程再释放共享对象；不要在 worker 内直接 `exit`。
8. **日志/调试输出分离**：`MTGREP_STATS`/`MTGREP_DEBUG` 只写 stderr，不能污染 stdout 结果；
   统计计数避免热路径锁竞争（worker 本地累加，结束时汇总，参考 fnd）。
9. **许可**：mtgrep 已确定为 AGPL-3.0；复制/改编 fnd 代码（`code_sample`）时保留出处说明与
   许可声明，分发时按 AGPL 提供源码。
10. **性能验收诚实**：基准必须校验输出并与 rg 对比；报告中位数与线程数；不要只跑单个
    小数据集；不要改基准脚本的对比逻辑或跳过校验来让结果“更快”。

---

## 10. 最终交付判定（Definition of Done）

- [ ] 功能：P0 全部实现，P1 常用项实现；未支持选项明确报错；README 列出兼容差异。
- [ ] 正确性：`ctest` 在 Release/ASan+UBSan+LSan/TSan 全通过；random differential 与
      `/opt/code/C/tools/ripgrep/rg` 输出集合/退出码一致；边界/早停/EPIPE/信号/并发/非
      UTF-8/长行/二进制测试通过。
- [ ] 内存安全：`docs/memory-safety-guide.md` 落地；fuzz smoke、valgrind/静态分析（可用
      工具）无未处理告警；无已知泄漏/越界/数据竞争。
- [ ] 性能：`bench/bench.py` 可复现；默认多线程核心 workload 几何平均相对 rg >= 1.10x，
      单线程 >= 1.00x，无稳定 >5% 回退；`--check-baseline` 0 回归；记录 CPU/线程/缓存/
      文件系统环境与原始结果。
- [ ] 文档与工程：README（构建、用法、环境变量、差异、性能）、CHANGELOG、LICENSE 正确、
      CMake 安装/测试配置、基准说明；仓库可干净构建，无构建产物提交。


---

## 11. 实现补充确认（已与需求方确认）

1. **`--mode` 双模式**：缺省为 `grep` 模式（对齐 GNU grep 3.12 常用子集），
   `--mode ripgrep` 切换为 ripgrep 16.0.0 兼容模式。模式仅影响外部参数解析、
   默认配置、正则语法前端与输出格式化；目录遍历、搜索、SIMD 预过滤、输出缓冲、
   线程池和早停内部共用同一套实现。`--mode` 在解析前预扫描，解决短选项冲突
   （如 `-r`/`-L`/`-h`/`-I`/`-s`/`-z`/`-G`/`-T`/`-d`）。
2. **正则后端**：v0.1 继续使用 PCRE2 8-bit + JIT，通过统一匹配接口隔离；
   自研正则引擎替换计划列入 `TODO.md`。grep 模式翻译 BRE/ERE；ripgrep 模式
   对 Rust regex 超集语法做保守校验并保留 `-P`。
3. **不引入 liburing**：v0.1 不依赖 liburing；仅作为后续用 strace/perf 证明
   瓶颈后的可选实验模块（列入 TODO.md）。
4. **未实现选项**：全部明确报错退出 2，并登记到 `TODO.md`，后续逐步补齐至完整
   选项覆盖。
5. **基准**：`bench/bench.py` 将 GNU grep、ripgrep、mtgrep grep 模式、mtgrep
   ripgrep 模式四项放在同一脚本/数据集/表中对比；线程阶梯为
   `1,2,4,8,...,逻辑核心数`（默认测试完整阶梯，quick 缩减）；每个 mtgrep 配置
   都校验排序后的 stdout 集合与退出码；支持 rusage、strace profile、JSON、
   `--check-baseline` 与 `--enforce-targets`。mtgrep 默认线程数为逻辑 CPU 数，
   `-j` 可覆盖，实际 worker 上限 256，helper 线程惰性创建。
6. **工具缺失**：环境缺少 `clang-tidy` 和 `perf` 时相关检查跳过并记录；其余
   ASan/UBSan/LSan、TSan、valgrind、cppcheck、scan-build（clang-21）、strace
   可用。
7. **交付文件**：`TODO.md`、`README.md`、`CHANGELOG.md`、`NOTICE`、`bench/`
   与 `docs/mtgrep.1` 已加入；`baseline_small.json` 由 quick 基准生成。

8. **TODO.md §2 命令行选项**：已完成并登记于 `TODO.md §2.1`，包括 ripgrep 模式
   `--json`、`--multiline/-U`、`--search-zip/-z`、`--pre`、`--encoding/-E`、
   `--replace/-r`、`--sort/--sortr`、`--mmap/--no-mmap`、`--hyperlink-format`、
   `--colors`、`--engine`、`--auto-hybrid-regex`、`--stats/--debug/--trace`、
   `--in/--in0`、`--max-bytes`、`--stop-on-nonmatch`、`--trim`、`--vimgrep`、
   `--no-ignore-vcs/-dot/-exclude/-files/-messages`、`--no-context-separator`、
   `--null-data`、`--no-config`/`RIPGREP_CONFIG_PATH`、`--generate` 等，以及完整
   231 项内置 type 表；grep 模式 `--null-data/-z`、`--include/--exclude/
   --exclude-dir/--exclude-from`、`-T/--initial-tab`、`--label`、
   `--directories`、`--group-separator`/`--no-group-separator` 和 `-o` POSIX 最左
   最长区间（PCRE2 DFA）。剩余残项集中列于 `TODO.md §2.2`。
