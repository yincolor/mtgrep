# C/C++ 项目内存安全预防指南

> 来源：fnd v0.4.1 → v0.4.2 内存安全审查与修复复盘。适用于后续 C/C++ 项目，可作为代码审查、CI 门禁和发布前检查清单使用。

## 1. 目标与原则

目标不是“跑通 sanitizer 测试”，而是让内存安全成为开发流程的一部分：

1. **边界明确**：所有缓冲区读写都有明确长度上限，禁止依赖“通常不会超过”。
2. **生命周期清晰**：不保存指向已结束作用域的指针；所有权和释放路径可追踪。
3. **所有退出路径都清理**：正常结束、错误返回、提前停止、信号中断都要释放资源。
4. **算术先检查再计算**：长度、偏移、时间、宽度、计数等用户可控数值必须检查溢出和上限。
5. **并发访问有明确同步**：共享数据的读写、引用计数、队列唤醒都要有同步策略。
6. **测试覆盖边界而非只覆盖主流程**：长路径、极端数值、早停、异常文件系统、并发压力必须进入回归用例。
7. **修复不牺牲性能**：优化前有基线，修复后同环境同参数对比，设置回归阈值。

---

## 2. 编码规范

### 2.1 字符串与缓冲区

- **`snprintf` 必须检查返回值，不能直接当作实际写入长度。**

```c
// 错误：截断时 on > sizeof(buf)-1，后续按 on 读取会越界
int on = snprintf(buf, sizeof(buf), "...", s);
write(fd, buf, (size_t)on);

// 正确：截断时使用动态缓冲区，或把长度限制在缓冲区容量内
int on = snprintf(buf, sizeof(buf), "...", s);
if (on < 0)
    return;
if ((size_t)on < sizeof(buf)) {
    append_bytes(out, buf, (size_t)on);
} else {
    char *big = xmalloc((size_t)on + 1);
    snprintf(big, (size_t)on + 1, "...", s);
    append_bytes(out, big, (size_t)on);
    free(big);
}
```

- **固定大小的栈缓冲区不能承载用户可控的长路径。**
  - 路径、URL、命令参数、错误消息等优先动态分配或直接流式写入输出缓冲区。
  - 必须使用固定缓冲时，检查 `len < sizeof(buf)`，并明确截断策略。
- `readlink` / `readlinkat` 返回的是实际写入字节数，写入 `buf[n] = '\0'` 前确认 `n >= 0 && n < sizeof(buf)`。
- 复制数据前先验证 `src` 可用范围和 `n` 上界，尤其是 `memcpy`、`memmove`、`memcmp`。
- 不要把非 NUL 结尾的切片当作字符串传给 `strlen`、`strcmp`、`%s`；使用 `(ptr, len)` 显式长度接口。

### 2.2 生命周期与作用域

- **禁止把块内局部变量的地址保存到外层指针、上下文结构或异步任务中。**

```c
// 错误：tstx 在块结束时失效，target_used 变成悬空指针
if (cond) {
    struct statx tstx;
    statx(..., &tstx);
    target_used = &tstx;
}
use(target_used->st_size);

// 正确：扩大变量生命周期，或在块内读取并复制值
struct statx tstx;
const struct statx *target_used = NULL;
if (cond) {
    if (statx(..., &tstx) == 0)
        target_used = &tstx;
}
if (target_used)
    use(target_used->st_size);
```

- C++ 中特别注意：
  - 不要返回局部变量的引用或指针。
  - 不要从函数返回 `std::string_view`、指针或迭代器指向已销毁的临时对象。
  - lambda 捕获引用时确认被引用对象的生命周期覆盖 lambda 调用。
  - 智能指针、容器元素引用在 `erase`/`realloc` 后可能失效。

### 2.3 所有权与资源清理

- 每个堆内存、文件描述符、锁、临时目录、线程资源都要有**唯一负责人**。
- C 项目推荐 **单一清理出口**：

```c
int rc = -1;
char *a = NULL;
char *b = NULL;

a = xstrdup(...);
if (!a)
    goto out;

b = xstrdup(...);
if (!b)
    goto out;

rc = 0;

out:
    free(a);
    free(b);
    return rc;
```

- **循环中的 `break`/`continue` 是泄漏高发点**：
  - 提前停止、`--max-results`、`-quit`、`SIGINT` 等分支必须先释放当前项，或统一由退出后的清理循环处理。
  - 不要把“已部分处理”的数组指针直接丢弃后只 `free(数组)`。
- C++ 使用 RAII 管理资源：`std::unique_ptr`、`std::vector`、`std::string`、自定义 deleter；遵循 Rule of Zero/Five，避免手写裸 owning pointer。
- 错误路径和成功路径都必须经过泄漏检查（ASan/LSan、Valgrind）。

### 2.4 整数运算与输入解析

- 对用户输入的长度、数量、时间、宽度、深度等数值，**先检查范围再计算**。
- 加法、乘法、长度计算、指针偏移都要防溢出：

```c
// 检查 a + b 是否会 signed 溢出
if (b > 0 && a > INT64_MAX - b)
    return ERROR_OVERFLOW;

// 检查 total + term
if (term > INT64_MAX - total)
    return ERROR_OVERFLOW;
total += term;
```

- 乘法/数组大小计算优先用 `size_t` 并检查 `a > SIZE_MAX / b`，或使用编译器的溢出内建函数/安全库（C++ 可用 `std::ckd_add` 等可用方案）。
- 时间/日期/持续时间解析不要只检查单项乘法，还要检查累加溢出。
- 宽度、深度、递归层数、输出长度必须有合理上限，避免溢出后变成负值或产生巨量输出 DoS。
- 区分有符号/无符号转换边界；不要把负值强转成巨大的 `size_t`。

### 2.5 资源、输出与失败处理

- 分配失败策略统一：库层返回错误，CLI 层可统一报错退出；不要在失败后继续使用 NULL。
- 输出缓冲区要支持自动扩容，并检查扩容的 `SIZE_MAX`/`PTRDIFF_MAX` 边界。
- 不允许无界输出填充（如用户指定 `%999999999p`）直接循环分配；宽度和重复次数需要上限。
- 递归匹配/目录遍历要限制深度或使用显式栈，避免恶意输入导致栈溢出。
- 检查 `read`/`write` 部分读写、`EINTR`、`EPIPE`；循环写时处理 `write` 返回 0 的异常情况。

### 2.6 并发与线程安全

- 明确哪些数据在启动线程前初始化后只读，哪些需要锁或原子操作。
- 共享引用计数使用原子操作并注意释放顺序（最后一个引用释放链式父对象）。
- 工作队列/线程唤醒逻辑要避免丢失唤醒和 use-after-free；线程退出后统一 join 再释放共享对象。
- 信号处理函数只做异步信号安全操作（如原子置位），不要在信号处理函数里 `malloc`/`printf`/加锁。
- 每次修改并发代码后运行 TSan，并用多线程压力测试验证所有权转移。

---

## 3. 工具链与构建配置

### 3.1 Sanitizer 构建

每个项目至少维护以下构建配置：

- **Debug**：常规断言和完整符号。
- **ASan + UBSan + LSan**：内存越界、use-after-scope、未定义行为、泄漏。
- **TSan**：数据竞争。
- **Release**：优化构建下的功能与性能回归。

CMake 推荐模式：

```cmake
option(FND_ASAN "Enable ASan/UBSan" OFF)
option(FND_TSAN "Enable TSan" OFF)

if(FND_ASAN)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
endif()
if(FND_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=thread)
endif()
```

Clang 可额外加 `-fsanitize-address-use-after-scope`，用于发现块作用域局部变量地址逃逸。ASan 和 TSan 不要混用在同一构建中。

### 3.2 常用验证命令

```bash
# ASan + UBSan + LSan
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DFND_ASAN=ON
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
ctest --test-dir build-asan --output-on-failure

# TSan
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DFND_TSAN=ON
cmake --build build-tsan -j
ctest --test-dir build-tsan --output-on-failure

# 部分环境（如高熵 ASLR/内核 mmap 限制）TSan 可能报
# "FATAL: ThreadSanitizer: unexpected memory mapping"。
# 仅测试环境可尝试关闭 ASLR 定位：
setarch "$(uname -m)" -R \
  ctest --test-dir build-tsan --output-on-failure

# 静态分析
cppcheck --project=build/compile_commands.json \
  --enable=all --inconclusive --suppress=missingIncludeSystem
scan-build --status-bugs -o scan-reports cmake --build build-scan -j
clang-tidy -p build src/*.c --checks='-*,clang-analyzer-*,bugprone-*,cert-*,performance-*'

# Valgrind（若有 io_uring / JIT 等需要关闭或准备 suppression）
FND_NO_URING=1 valgrind --leak-check=full \
  --show-leak-kinds=definite,indirect --track-origins=yes \
  --error-exitcode=99 ./build/tests/test_unit
```

### 3.3 工具结果判断原则

- **sanitizer 0 错误是一个必要条件，不是充分条件。** 现有测试可能覆盖不到长路径、特殊文件系统、提前停止和极端数值，必须补充针对性用例。
- 静态分析告警要逐条确认；样式类告警可配置过滤，疑似内存安全告警必须处理或写明误报原因。
- Valgrind 对 io_uring 内核回写、PCRE2 JIT 等可能产生未初始化值假阳性；保留原始日志，确认来源后可加 suppression，不要直接忽略整个工具输出。
- TSan 环境相关错误要与真实数据竞争区分；仅在测试环境使用禁用 ASLR 的变通方法，不改变生产行为。
- 任何“工具没报错”的结论都要附带：运行了哪些工具、哪些构建、哪些测试场景。

---

## 4. 测试矩阵：必须覆盖的边界场景

| 类别 | 必测场景 |
|---|---|
| 长输入 | 超长路径（接近/超过常见 PATH_MAX）、长参数、长文件名、深目录、长 URL/超链接 |
| 字符串边界 | 空字符串、单字符、含空格/制表符/换行/非 UTF-8、末尾无 NUL 的切片路径 |
| 文件系统 | 符号链接、悬空链接、链接环、`DT_UNKNOWN` 文件系统、权限拒绝、文件被删除、特殊文件 |
| 数值边界 | `INT64_MAX`、加法/乘法溢出、负数、`0`、超大宽度/深度/数量、解析失败回滚 |
| 提前退出 | `--max-results`、`--quit`、`SIGINT`、`EPIPE`、`-depth` 延迟求值、部分结果已输出 |
| 错误路径 | 分配失败模拟、打开/读取/写入失败、部分读写、`EINTR`、非法命令行组合 |
| 并发 | 多 worker 压力、共享输出/文件写入、队列窃取、引用计数释放、启动失败 |
| 输出格式 | `printf` 格式化字段、颜色/超链接、`-print0`、`-fprint`/`-fprintf` 并发写同一文件 |

新增功能时至少补充：

1. 正常路径测试。
2. 一个边界输入测试。
3. 若涉及资源/提前退出，一个泄漏或清理测试。
4. 若涉及并发，一个压力或 TSan 测试。

---

## 5. CI 门禁建议

每次合并/发布前执行：

- [ ] Debug 构建 + 全部单元/集成测试通过。
- [ ] ASan/UBSan/LSan 构建 + 全部测试通过，`detect_leaks=1`。
- [ ] TSan 构建 + 并发测试通过，0 告警。
- [ ] cppcheck / clang-tidy / scan-build 无未处理的高价值告警。
- [ ] 至少一组真实 CLI 组合在 Valgrind 下通过（或 documented suppressions）。
- [ ] 随机/fuzz 冒烟测试通过；关键解析器和路径处理增加 fuzz 语料。
- [ ] Release 构建通过，编译器无新增警告。
- [ ] 性能基线对比通过，无超过阈值的回退。
- [ ] 回归测试包含本次修复场景。

示例性能门禁：

```bash
python3 bench/bench.py --quick \
  --rg /path/to/rg \
  --data-dir /tmp/bench-data \
  --runs 5
# 结果直接打印到终端
```

性能对比要求：
- 修复前保存基线。
- 修复后在同一机器、同一缓存状态、同一参数下重跑。
- 对小型结果允许测量波动，但不得出现稳定、可重复的显著退化。
- 只有“回归数为 0”才可合并/发布。

---

## 6. 修复流程与代码审查清单

### 6.1 修复流程

1. **复现**：用最小用例 + sanitizer 或明确输入触发问题，保存原始报告。
2. **定位根因**：区分越界、悬空指针、泄漏、UB、并发竞争；不要只压制告警。
3. **修复根因**：保证所有相关路径（正常、错误、早停、并发）一致。
4. **加回归测试**：优先加入自动化测试，而不是只写一次性脚本。
5. **全套验证**：sanitizer、TSan、Valgrind、静态分析、构建警告。
6. **性能验证**：重新跑基准对比，确认不退化。
7. **记录**：在 CHANGELOG/审查记录中写明问题、影响、修复和验证方式。

### 6.2 代码审查检查清单

**字符串/缓冲区**
- [ ] 所有 `snprintf`/`vsnprintf` 返回值是否检查并正确用于长度？
- [ ] `readlink`、`memcpy`、切片访问是否确认边界和 NUL 终止？
- [ ] 用户可控的长路径/长输出是否有动态缓冲区或明确上限？

**生命周期/所有权**
- [ ] 是否保存了块内局部变量、临时对象、已释放对象的地址？
- [ ] 所有 `malloc`/`new`/`fopen`/`open`/锁/线程是否在所有退出路径释放？
- [ ] 循环中的 `break`/`continue`/`return` 是否遗漏清理？
- [ ] 引用计数、共享指针和父对象链释放是否正确？

**整数/边界**
- [ ] 长度、偏移、数量、时间、宽度计算是否防溢出？
- [ ] 用户输入是否检查负数、超大值、非法组合？
- [ ] 递归深度、输出大小、批处理数量是否有上限？

**并发/错误处理**
- [ ] 共享状态是否有锁/原子保护并说明内存序？
- [ ] 线程退出是否 join 后再释放共享结构？
- [ ] 信号、`EINTR`、`EPIPE`、部分读写、分配失败是否安全处理？

**测试/性能**
- [ ] 是否新增边界回归测试？
- [ ] 是否通过 ASan/UBSan/LSan/TSan/Valgrind/静态分析？
- [ ] 是否用同一基线完成性能对比？

---

## 7. fnd 本次案例复盘（用于理解模式，而非只记具体补丁）

| 问题模式 | 本次案例 | 预防要点 |
|---|---|---|
| `snprintf` 截断返回值误用 | `record_hlink` 用 `on` 作为长度读取固定栈缓冲导致栈越界读 | 检查返回值；截断改用动态缓冲或限制长度 |
| 局部变量地址逃逸 | `PRED_SIZE` 的 `target_used` 指向块内 `struct statx tstx`，块结束后读取 `stx_size` | 扩大变量作用域或及时复制；Clang use-after-scope 构建验证 |
| 提前停止清理遗漏 | `flush_deferred_evals` 遇到 stop 直接 `break`，剩余 deferred 字符串泄漏 | 退出循环后统一释放剩余元素；测试 `-depth` + `--max-results`/`-quit` |
| 时间解析有符号溢出 | `parse_duration_seconds` 只检查单项乘法，累加 `total +=` 溢出 | 每步加/乘都检查；加入极端数值回归用例 |
| 无界宽度导致 UB/DoS | `format_printf` 宽度解析溢出且可产生巨大填充 | 宽度上限 + 溢出检查，限制输出膨胀 |
| 单元测试通过但边界未覆盖 | 原有 ctest/sanitizer 全部通过，缺陷只能靠长路径/DT_UNKNOWN/早停/极端数值触发 | 建立边界测试矩阵，修复问题必须补自动化回归用例 |

---

## 8. 模板化落地建议

新项目初始化时直接复制以下结构：

```text
project/
  CMakeLists.txt          # 提供 Debug / ASan+UBSan+LSan / TSan / Release 配置
  tests/                  # 单元、集成、fuzz smoke、边界回归
  bench/                  # 可重复性能基线与回归检查
  docs/memory-safety-guide.md
  .github/workflows/ci.yml # 或项目 CI：并行跑 sanitizer、静态分析、测试、基准
```

发布前最低要求：

1. 三种构建（Debug、ASan+UBSan+LSan、TSan）全部通过测试。
2. 静态分析无未处理内存安全告警。
3. 关键 CLI/API 场景通过 Valgrind 或明确记录 suppression。
4. 基准检查 `regressions=0`。
5. 每个已修复内存安全问题都有对应回归测试。
