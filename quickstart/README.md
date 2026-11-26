# XSAI 构建与运行

在 x86-64 Linux 上解压源码包，进入 GEM5 根目录。需要 C++ 编译器、GNU gold、Python 3 开发环境、SCons、CMake 和项目依赖（见根目录 README）。包内已提供 DRAMsim3 源码、3 GHz 配置用的 DDR 参数、tile GEMM 裸机镜像和配套的 x86-64 Linux Matrix NEMU 参考库。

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
