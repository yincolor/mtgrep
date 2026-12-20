# mtgrep benchmark

`bench/bench.py` 在同一台机器、同一份可复现数据集上测试以下工具（参考工具按需启用）：

1. GNU grep（单线程，`-r`；未指定 `--grep` 时从 `PATH` 查找）
2. ripgrep（默认多线程 / 显式 `-j`；仅在传入 `--rg PATH` 时参与比较）
3. `mtgrep` 默认 grep 模式（递归时自动映射 `-r`）
4. `mtgrep --mode ripgrep`（同样仅在传入 `--rg PATH` 时参与比较）

## 数据集（固定种子 20251221）

- `small-tree`：多目录小文件树，含 `.gitignore`、`.git`、隐藏文件和
  `node_modules` 忽略场景，约 30% 文件命中。quick=2000 文件，完整=20000。
- `large-files`：多个 1MiB 文本文件，稀疏命中与不命中混合。quick=24 个，
  完整=128 个。
- `single-dir`：单目录大量文件，测试大目录扫描与文件批次。
  quick=1500，完整=15000。
- `deep-tree`：深层目录链（每层 1 文件 + 周期性子目录）。
  quick=24 层，完整=48 层。
- `mixed-real`：混合 `.c/.h/.py/.json/.md/.txt/.yaml` 源文件树，用于 glob/type
  过滤。quick=400，完整=4000。

数据缓存在 `--data-dir`（默认系统临时目录下的 `mtgrep-bench-data`），存在
`dataset-meta.json` 记录 quick/完整参数；参数变化时自动重建受管数据集。

## 线程阶梯

默认阶梯为 `1, 2, 4, 8, ...` 直到不超过逻辑核心数的最大 2 的幂，再补上逻辑核心
数（本机 12 核：`1,2,4,8,12`），可用 `--threads 1,2,4,8,12` 覆盖。`--quick`
只缩小数据集和运行次数，仍使用完整线程阶梯。核心 workload（`fixed_hit`、`fixed_nohit`、`regex`、
`files_only`、`quiet`）跑完整阶梯；其他 workload（`ignore_case`、`count`、
`context`、`glob_txt`、`type_c`、`no_ignore`、`hidden`）在 `auto`（默认线程，
即逻辑核心数）下运行。GNU grep 自身单线程，只出现在 1/auto 参考列；grep 模式
的 mtgrep 仍会测试显式 `-j` 阶梯。

## 参数映射与输出校验

- grep/ripgrep 语法不同，脚本按“等价 workload”构造各自 argv：grep 与
  mtgrep grep 模式递归时加 `-r`；ripgrep 与 mtgrep ripgrep 模式使用默认递归；
  `-g/-t/--no-ignore/--hidden` 仅在 ripgrep 模式工具上运行。
- 统一加 `--color=never`；运行环境 `LC_ALL=C`。
- 每个 mtgrep 配置都运行参考工具（grep 模式对 GNU grep；ripgrep 模式对同线程
  的 rg）比较排序后的 stdout 集合与退出码；不一致会使基准失败。
- 计时用 `fork/exec + wait4` 重定向 stdout/stderr 到 `/dev/null`，记录
  min/p50/p95/median、maxrss、page faults、context switches、user/sys 时间。
  先预热 1 次，再跑 `--runs` 次（默认 5）。

## 运行方式

结果表与 speedup 摘要打印到终端；`--output PATH` 可同时写出完整 JSON 报告
（schema_version、运行环境、线程阶梯、全部结果、输出校验与 speedup），用于
归档或机器回归比较。

```bash
# 快速基准（未传 --rg 时只比较 grep 与 mtgrep grep 模式）
python3 bench/bench.py --quick

# 指定 ripgrep 后同时比较 ripgrep 模式
python3 bench/bench.py --quick --rg /path/to/rg

# 完整数据/线程阶梯与扩展 rusage 指标
python3 bench/bench.py --metrics

# 归档基线与回归检查（默认允许中位数变慢 20%，忽略 <2ms 的极小项）
python3 bench/bench.py --quick --rg /path/to/rg \
  --output bench/baseline_quick.json
python3 bench/bench.py --rg /path/to/rg \
  --output bench/baseline_full.json
python3 bench/bench.py --quick --rg /path/to/rg \
  --baseline bench/baseline_quick.json --regression-threshold 0.20
```

归档基线位于 `bench/baseline_quick.json`（quick 数据集/矩阵）与
`bench/baseline_full.json`（完整数据集与完整线程阶梯）；报告记录 `cpus` 与
`ladder`，回归检查应在同一台机器/同一线程阶梯上进行，或按需放宽
`--regression-threshold`。

## 其他选项

- `--enforce-targets`：检查核心 workload 的几何平均加速比（默认线程目标
  ≥1.10x，单线程目标 ≥1.00x；单个默认线程 workload 不得慢于参考 >5%）。
- `--profile`：对代表性 workload 用 `strace -c -f` 统计 syscall（`strace`
  不可用时跳过并提示）。
- `--metrics`：在终端结果表中额外打印 maxrss(KB)、page faults、context switches、user/sys 时间(ms)。终端时间列默认统一使用毫秒。
- `--output PATH`：写出完整 JSON 报告（默认只打印终端表格）。
- `--baseline PATH`：与归档 JSON 比较中位数，超过 `--regression-threshold`
  （默认 0.20 即 +20%）则退出 1；缺失的配置跳过，基线 `<2ms` 的项不参与。
- `--datasets`、`--workloads`、`--threads`、`--runs`、`--warmups` 可缩小或
  定制测试矩阵。
