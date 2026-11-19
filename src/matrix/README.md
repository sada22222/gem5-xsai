# Matrix：构建、运行与提交说明

这组修改为 RISC-V O3 CPU 接入异步 Matrix 后端，并通过真实的 Cache／XBar
处理 Matrix 内存请求。性能模型运行在 GEM5 中；启用 difftest 时，GEM5 加载
外部 NEMU 共享库检查架构状态、异步运算结果、store 和同步事件。

本文介绍独立 NEMU、GEM5 和二者联跑的入口，以及这 8 个提交的职责。
NEMU 由使用者自行准备；Matrix 运行流程不依赖 GEM5 仓库中的参考模型构建脚本。

## 1. 先选择运行方式

| 方式 | 使用的程序 | 用途 |
|---|---|---|
| NEMU 独立运行 | `riscv64-nemu-interpreter` | 检查程序能否在 NEMU 的指令／设备环境中执行 |
| GEM5 单独运行 | `gem5.opt`，使用 `--disable-difftest` | 运行 Matrix 时序模型；程序需要自行检查结果 |
| GEM5＋NEMU difftest | `gem5.opt` 加载 `riscv64-nemu-interpreter-so` | 运行 GEM5 时序模型，同时与兼容的 NEMU REF 比较 |

联跑时只启动 GEM5，NEMU `.so` 由 GEM5 进程加载，无需先启动另一个 NEMU
进程。共享库不能直接当作独立 NEMU 可执行文件运行。

## 2. 输入与适用范围

- 使用 `configs/example/kmhv2_matrix.py` 作为 Matrix full-system 入口。
  它启用 Matrix 后端、专用内存端口和相应的共享 L2 资源。
- 本轮验收范围是单核 O3、64 字节 Cache line、预设的相干内存层次。
  Matrix＋SpMT、多个线程同时运行 Matrix 不在本轮验收范围中。
- MMA 当前接受 INT8 输入、INT32 累加，`M=8..128` 且为 8 的倍数，
  `N=128`，`K=32` 或 `64`；符号类型与配置编码必须匹配。
  浮点 MMA、饱和 MMA 和其他形状会被拒绝。
- 原始输入应是为该机器环境构建的 RISC-V flat `.bin` 镜像。
  不要把宿主 ELF 文件直接当成 raw 镜像传入。
- 程序要初始化 Matrix 配置，使用支持的 XSAI 编码，在访问结果或退出前完成
  必要同步，并检查输出。只有构建成功或模拟器正常退出，不能代替结果检查。
- 非对称数据更适合检查布局：GEM5 内部 B 张量视图为 `K×N`，架构／NEMU
  使用 `N×K`；转置 store 之后，应按实际写入布局比较内存结果。

## 3. 准备 NEMU

### 已有兼容的共享库

已有配套 REF 时，直接设置其绝对路径，跳过 NEMU 构建步骤：

```bash
MATRIX_REF_SO=/absolute/path/to/riscv64-nemu-interpreter-so
test -r "$MATRIX_REF_SO"
```

普通 RISC-V NEMU 共享库不一定兼容。本实现要求：

| 检查项 | 当前要求 |
|---|---|
| `DIFFTEST_REG_SIZE` | 1544 字节，包含 Matrix CSR；普通 1376 字节版本不能替代 |
| Tile register 几何 | `TLENB=8192`、`TRLENB=64` |
| Accumulator 几何 | `ALENB=65536` |
| 同步寄存器数量 | `MSYNC=32` |
| Matrix 参考接口 | `difftest_amu_ctrl`、`difftest_amu_exec`、`difftest_amu_lazy`、`difftest_msync_event`、`difftest_matrix_store_commit` |

共享库还需要提供 GEM5 通用 difftest 接口。可以先检查 ABI 大小和 Matrix
符号；这只证明基本接口存在，实际兼容性仍需要联跑验证：

```bash
python3 - "$MATRIX_REF_SO" <<'PY'
import ctypes
import sys

ref = ctypes.CDLL(sys.argv[1])
size = ctypes.c_uint.in_dll(ref, "DIFFTEST_REG_SIZE").value
assert size == 1544, f"Matrix REF ABI mismatch: {size} != 1544"
for symbol in (
    "difftest_amu_ctrl", "difftest_amu_exec", "difftest_amu_lazy",
    "difftest_msync_event", "difftest_matrix_store_commit",
):
    getattr(ref, symbol)
print("Matrix REF ABI and symbols: OK")
PY
```

### 从外部 NEMU 源码构建共享库

在专用 NEMU 工作树中执行。下面的 defconfig 和 Kconfig 名称对应具有 XSAI
Matrix 支持的 OpenXiangShan/NEMU；其他版本需按它自己的配置入口调整。
仅配置名称相同不足以证明编码、ABI 和事件接口兼容。

```bash
export NEMU_HOME=/absolute/path/to/NEMU
cd "$NEMU_HOME"
export __NOT_DEFINED=
make riscv64-gem5-ref_defconfig
make menuconfig
```

在 `menuconfig` 中启用／确认下列选项，然后构建：

| 配置 | 值 |
|---|---|
| `CONFIG_RV_AME` | `y` |
| `CONFIG_RV_AME_TLEN` | `65536`，单位是 bit |
| `CONFIG_RV_AME_TRLEN` | `512`，单位是 bit |
| `CONFIG_RV_AME_MLEN` | `32` |
| `CONFIG_RV_AME_MSYNC_32` | `y`，而非默认的 16 个 token |
| `CONFIG_SHARE`／`CONFIG_SHARE_REF` | `y`／`y` |
| `CONFIG_DIFFTEST_AMU_CTRL`／`CONFIG_DIFFTEST_STORE_COMMIT` | `y`／`y` |
| `CONFIG_DIFFTEST_CHECK_FCSR` | `y` |
| `CONFIG_USE_MMAP` | `y` |
| `CONFIG_ENABLE_MEM_DEDUP`／`CONFIG_MULTICORE_DIFF` | 本文单核示例均为 `n` |

```bash
make -j32
MATRIX_REF_SO="$NEMU_HOME/build/riscv64-nemu-interpreter-so"
test -r "$MATRIX_REF_SO"
sha256sum "$MATRIX_REF_SO"
```

`__NOT_DEFINED` 保持为空用于关闭该 NEMU 版本 `scripts/git.mk` 中的自动提交
规则。保留源码版本、实际 `.config` 和产物 SHA256，便于重现。

### NEMU 独立运行

若要单独执行程序，使用另一个 NEMU 工作树／构建目录。其配置需要关闭
`CONFIG_SHARE`，启用 Matrix，并按程序要求选择设备、内存和同步寄存器数量。
对应 NEMU 树中可从 `riscv64-matrix-xs_defconfig` 开始，再通过 `menuconfig`
确认配置。不要用这个独立运行产物替换上面的 REF `.so`。

```bash
export NEMU_HOME=/absolute/path/to/standalone-NEMU
cd "$NEMU_HOME"
export __NOT_DEFINED=
make riscv64-matrix-xs_defconfig
make menuconfig
make -j32
MATRIX_IMAGE=/absolute/path/to/nemu-compatible-workload.bin
./build/riscv64-nemu-interpreter --batch --max-instr=30000000 "$MATRIX_IMAGE"
```

独立运行镜像还须与 NEMU 的启动地址、设备和退出方式兼容；GEM5 raw 镜像不
自动满足这些条件。NEMU 独立执行结果用于功能检查，不能替代 GEM5 周期统计。

## 4. 构建 GEM5

从 GEM5 仓库根目录运行：

```bash
scons build/RISCV/gem5.opt --gold-linker -j64
```

RISC-V 构建默认包含 Matrix 支持，无需 `--enable-matrix` 编译选项。运行时
是否启用 Matrix 由预设配置决定；普通标量／向量预设不会因此自动启用后端。
本系列沿用仓库的 DRAMsim3、Python 和编译器依赖准备方式。

## 5. GEM5 与 NEMU 联跑

下面在 GEM5 仓库根目录执行，替换输入和 REF 路径，每次运行使用新的输出目录：

```bash
MATRIX_IMAGE=/absolute/path/to/matrix-workload.bin
MATRIX_REF_SO=/absolute/path/to/riscv64-nemu-interpreter-so
MATRIX_OUT=build/matrix-run
test -r "$MATRIX_IMAGE"
test -r "$MATRIX_REF_SO"

PYTHONHASHSEED=0 ./build/RISCV/gem5.opt --outdir="$MATRIX_OUT" \
  configs/example/kmhv2_matrix.py \
  --raw-cpt --generic-rv-cpt="$MATRIX_IMAGE" \
  --enable-difftest --difftest-ref-so="$MATRIX_REF_SO" \
  --enable-riscv-vector --warmup-insts-no-switch=0 \
  --maxinsts=30000000 --mem-size=512MB --mem-type=SimpleMemory \
  --abs-max-tick=30000000000
```

`--difftest-ref-so` 显式路径优先于 `GCBV_REF_SO`。GEM5 直接加载该库，不会
调用参考模型下载／构建工具，也无需先运行独立 NEMU。

`--raw-cpt` 用于本文的 flat `.bin`。普通 GCPT checkpoint slice（例如 `.zstd`
切片）不要加此参数；正常单核切片通常带 restorer，仅在明确覆盖旧版 restorer
时使用 `--gcpt-restorer`。本文 raw 示例不需要 `AM_HOME` 或外部 restorer。

如果只运行 GEM5、不做 NEMU 比较，把联跑命令中的
`--enable-difftest --difftest-ref-so="$MATRIX_REF_SO"` 替换为
`--disable-difftest`。Matrix 时序模型仍运行，但架构比较被关闭，程序自己的
结果检查仍须保留。

## 6. 如何看结果

- 首先查看程序输出的结果检查；模拟器正常退出不保证程序计算结果正确。
- `stats.txt` 中的 `simTicks`、`finalTick`、`system.cpu.numCycles` 和
  `system.cpu.ipc` 用于观察模拟性能；多段统计应对齐统计区间。
- Matrix／AMU／Cache 的等待、队列占用和重试统计用于解释性能变化。
- 正常启用 Matrix difftest 的退出日志有 `MatrixDiff` 汇总。检查
  `submitted/completed/checked`、`memorySent/memoryCompleted` 的一致性，以及
  `pendingChecks=0`、`pendingOwners=0`、`pendingMemory=0`。
- 寄存器 ABI、Matrix 几何或必要参考接口不匹配会在初始化时报错；运算、store
  和同步不匹配会报告指令身份及相关数据。先确认工作负载与 REF 版本匹配。
- host 运行时间、host 仿真速度与 guest 周期是不同指标。比较性能时固定镜像、
  REF、配置、随机种子和运行区间，比较完整非 host 统计。

目前用于代码精简验收的固定 GEMM 性能镜像为 **2969 cycles/run**。这只是该
镜像／配置组合的对照值。另一个既有 GEMM 功能镜像仍报告
`0 passed / 1 failed / 115 skipped`，不能把性能一致当作其数值检查已通过。
切换工作负载、数据布局或统计区间后，应重新建立基准。

## 7. 这 8 个提交大致修改什么

XSAI 编码对齐和后续精简合并进相应模块，不额外占一个提交；difftest 独立。

| 顺序 | 提交主题 | 主要内容 |
|---|---|---|
| 1 | `arch-riscv: Define Matrix ISA state and execution contracts` | Matrix 配置、寄存器状态、XSAI 编码、执行接口和共享请求描述 |
| 2 | `cpu: Add Matrix asynchronous execution backend` | CUTE 后端、寄存器文件、Scoreboard、LocalMMU、访存计划和完成队列 |
| 3 | `mem-cache: Add coherent Matrix transactions and L2 retention` | 相干 Cache／XBar 接入、按行事务、RMW 权限和 L2 retention；保留资源背压 |
| 4 | `cpu-o3: Add Matrix operands, backend context and lifecycle` | 动态指令状态、CPU 后端上下文、时序内存端口和生命周期约束 |
| 5 | `cpu-o3: Gate Matrix commands at writeback and commit` | AMU／ROB、writeback／commit 准入、同步和提交顺序 |
| 6 | `cpu-o3: Add precise Matrix memory translation and replay` | Matrix 访存队列、地址翻译、冻结映射、replay、squash 与故障处理 |
| 7 | `configs: Add standalone KMHV2 Matrix preset` | KMHV2 Matrix 入口、合并后的 FU／scheduler／内存配置和运行说明 |
| 8 | `cpu-o3: Add asynchronous Matrix difftest` | NEMU 接口、不可变结果快照、独立 MMA 计算检查、store 和同步检查 |

代码阅读入口：

- [ISA／Matrix 元数据](../arch/riscv/matrix.hh)、[解码](../arch/riscv/isa/matrix/decode.isa)。
- [O3 状态与 AMU](../cpu/o3/matrix_pipeline.hh)、[CPU／内存端口／difftest](../cpu/o3/matrix_cpu.cc)、[MLS](../cpu/o3/mls_unit.cc)。
- [后端](CUTETOP.cc)、[请求描述和合法性检查](MatrixTypes.hh)、[访存布局](MemoryLoader.hh)。
- [按行事务](../mem/matrix_line_transactions.hh)、[相干 XBar](../mem/coherent_xbar.cc)、[L2 RMW](../mem/cache/matrix_rmw.cc)。
- [运行预设](../../configs/example/kmhv2_matrix.py)、[合并后的 Matrix 配置](../../configs/common/MatrixConfig.py)。
- [异步 difftest 设计细节](../../docs/matrix-gemm-difftest.md)。
