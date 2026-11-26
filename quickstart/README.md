# XSAI 构建与运行

在 x86-64 Linux 上解压源码包，进入 GEM5 根目录。需要 C++ 编译器、GNU gold、Python 3 开发环境、SCons、CMake 和项目依赖（见根目录 README）。源码包附带 DRAMsim3、裸机镜像和 REF。Git 工作区使用同一版本的 DRAMsim3，将镜像放在本目录或传入镜像路径，并用 `GCBV_REF_SO` 指定 Matrix REF。共享服务器上的版本和构建方法见[Matrix 快速开始](../docs/xsai/README.md)。

```bash
./quickstart/xsai.sh build
./quickstart/xsai.sh run
./quickstart/xsai.sh difftest
```

构建默认使用 8 个并发任务。内存充足时可以用 `JOBS=32 ./quickstart/xsai.sh build`。脚本先用 CMake 构建 DRAMsim3，再执行以下 GEM5 构建命令。

```bash
scons build/RISCV_MATRIX/gem5.opt --default=RISCV --enable-matrix --gold-linker -j8
```

DRAMsim3 来自 `umd-memsys/DRAMsim3` 的 `29817593b338`。包内镜像和参考库的许可见同目录的 LICENSE.xsai-blas（Mulan PSL v2）。

普通运行和 difftest 都用 `configs/example/kmhv2_matrix.py` 的 XSAI 预设，seed=1、3 GHz、512 MiB 内存、8 个 L2 slice。默认镜像是 128×64×128 的 INT8 tile GEMM 数值测试。看到 `1 passed, 0 failed` 且通过 `m5_exit` 退出，表示应用完成。difftest 显式传入 `--enable-difftest --difftest-ref-so=...`。该示例还应输出 `MatrixDiff`，其中 `submitted=completed=checked=6`，三个 pending 计数均为 0。两种运行的输出分别写入 `m5out/xsai-run/` 和 `m5out/xsai-difftest/`。

可以把其他 XSAI raw 镜像作为第二个参数，例如 `./quickstart/xsai.sh difftest /path/to/op-perf.bin`。性能镜像会输出 guest 计时区的 `cycles/run` 和 `instret/run`。镜像须与参考库的 ISA 和 ABI 兼容。

要复现 FlashAttention 的向量时序对照，在同一镜像上分别使用 `xsai` 和 `xsai-vector-banks`。后者为实验预设，使用 XSAI 的向量发射队列、共享 VL 读口和按宏指令工作的向量译码器。以下命令保留 SStride 开启。

```bash
./quickstart/xsai.sh difftest quickstart/flash_attention-1-perf.bin \
    --matrix-rtl-preset=xsai-vector-banks \
    '--param=system.cpu[0].dcache.prefetcher.enable_xsstream=False' \
    '--param=system.l2_wrappers[0].prefetcher.enable_cdp=False'
```

本快照包含单核写缓冲区的两项诊断改动，分别是写队列占用的采样时机和选中缓存行当拍的合并。本集成分支用上述 FlashAttention 配置和 PR 的 Matrix REF `af9d4ce51fc2` 实测每次调用为 146,210 拍、104,217 条指令，Matrix 检查完成 216 项。相同镜像、REF、DDR 和 seed 1 下，原 timing 源码快照重建后为 148,949 拍、104,217 条指令。
