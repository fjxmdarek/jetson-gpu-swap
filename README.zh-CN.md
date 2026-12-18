# Jetson GPU 内存换出

[English](README.md)

这是一组针对 NVIDIA Jetson（L4T R39.2.1，Linux 6.8）的内核补丁。它可以把空闲
进程占用的 GPU 内存移到 swap，需要时再换回来。整个过程不杀进程，进程本身和
CUDA 都不需要改。

Jetson 的 GPU 和 CPU 共用系统内存，进程只要还活着，它的每一块 CUDA 分配就一直
钉在内存里。有了这组补丁，8 GB 的 Orin Nano 上可以先把空闲的 7B 大模型服务
（4.4 GB GPU buffer）换出去，再加载并运行第二个同样大小的模型。之后第一个模型
解冻，输出和换出前逐字一致。

> **状态：可运行的原型。** “换出 → 运行另一个模型 → 换回”的完整流程已在真机上
> 跑通，输出逐字一致。换出和换回目前还要通过 debugfs 手动触发，详见
> [已知限制](#已知限制)。

## 工作原理

```
freeze   nvgpu 对这个 VM 的所有 TSG 做 disable + preempt，并确认它们已空闲
evict    1. nvmap prepare：逐个检查大 buffer 能否换出，发 dma_buf_move_notify
         2. nvgpu 放手：清 PTE（保留 GPU 虚拟地址）、刷 TLB、unmap sgt，
                        保留 dma-buf attachment
         3. nvmap finish：把页拷进 shmem 文件，释放原页，开始写回 swap
thaw     nvgpu 重新 map 每个 attachment → nvmap 把页换回
         → 在原 GPU 虚拟地址重建 PTE → 放行 TSG
```

各部分的改动：

| 组件 | 改动 |
|---|---|
| 内核 | 打开 `CONFIG_DMABUF_MOVE_NOTIFY` |
| nvmap | 改为 dma-buf 动态导出方（实现 `.pin/.unpin`，关闭框架的 sgt 缓存）；新增 `nvmap_swap.c`：可换出判定、两阶段换出到 shmem、在 `map_dma_buf` 时换入；支持释放已换出的 handle；可用内存预检查计入 swap cache |
| nvgpu | 读写映射改用带 `move_notify` 回调的动态 attachment；新增 `vm_swap.c`：冻结、放手、换出、解冻；`debug_swap.c` 提供 debugfs 控制接口 |

锁顺序：`vm->swap_lock → vm->update_gmmu_lock → dma_buf resv → nvmap h->lock`。
`move_notify` 回调在 resv 锁下运行，只设置一个标志，不做别的事。

背景和参考资料见 [docs/design.md](docs/design.md)。

## 目录结构

```
patches/   相对原厂 L4T R39.2.1 源码的补丁
  0001-nvmap-swap-out-and-swap-in-handles.patch     （nvidia-oot）
  0002-nvgpu-freeze-evict-thaw-vm.patch             （nvgpu）
  0003-kernel-defconfig-enable-DMABUF_MOVE_NOTIFY.patch
src/       打完补丁后改动过的文件和新文件，方便直接阅读
scripts/   打补丁、编译和板上测试脚本
docs/      设计笔记和参考资料
```

## 编译

1. 下载 L4T R39.2.1 的 *Driver Package (BSP) Sources*（`public_sources.tbz2`），
   按 NVIDIA 的 *Kernel Customization* 文档解压出 kernel、nvidia-oot 和 nvgpu 源码。
2. 打补丁：
   ```bash
   scripts/apply_patches.sh <Linux_for_Tegra/source>
   ```
3. 用 `defconfig` 配置内核，然后用单独的版本后缀编译全部内容，这样不会覆盖
   原厂的内核和模块：
   ```bash
   SRC=<Linux_for_Tegra/source> OUT=<输出目录> LOCALVERSION=-1021-swap scripts/rebuild.sh
   ```
   必须用新的版本后缀：用这个内核编出来的 nvmap.ko 在没开 `DMABUF_MOVE_NOTIFY`
   的内核上加载会失败（`failed to validate module [nvmap] BTF: -22`）。
4. 把 `Image` 拷到 `/boot`，把模块拷到 `/lib/modules/<release>/`，执行 `depmod`，
   并在 extlinux 里为新内核加一个启动项。原厂启动项要留着备用。

如果只改了 nvmap，可以用 `scripts/build_nvmap_only.sh` 增量编译 nvmap.ko。

## 使用

debugfs 接口在 `/sys/kernel/debug/17000000.gpu/swap/` 下：

```bash
D=/sys/kernel/debug/17000000.gpu/swap
echo $PID | sudo tee $D/freeze   # 停住这个进程的 GPU 任务
echo $PID | sudo tee $D/evict    # 把它的大 buffer 换到 swap
# ……这时腾出的内存可以给别的进程用……
echo $PID | sudo tee $D/thaw     # 把 buffer 换回来，进程继续运行
cat $D/status                    # 查看每个 VM 的状态
```

另外还有 `release`（只清除映射，不搬页）和 `min_size`（最小处理大小，默认
16 MiB）两个文件。

用 llama.cpp 做端到端测试：

```bash
scp scripts/test_two_models.sh user@jetson:
ssh -t user@jetson 'MODEL=/path/to/model.gguf ./test_two_models.sh'
```

## 测试结果

硬件：Jetson Orin Nano（8 GB，可用 7.3 GB），swap 在 NVMe 上。
负载：llama.cpp 的 `llama-server`，模型 DeepSeek-R1-Distill-Qwen-7B Q4_K_M，
参数 `-ngl 99 -c 2048`。每次都在温度 0 下生成 64 个 token，与基线逐字比对。

| 测试 | 场景 | 结果 |
|---|---|---|
| A | freeze → release → thaw | 输出一致；6 个映射，共 4765 MiB；thaw 用时 0.25 s |
| B | freeze → evict → thaw | 输出一致；换出 4 个 buffer，共 4442 MiB；evict 9.8 s，thaw 19.8 s |
| C | 换出后的内存去向 | 无泄漏，nvmap 页池为空；约 2.2 GB 立即空闲，约 2.4 GB 留在 swap cache |
| D | 换出状态下 `kill -9` | SwapFree、SwapCached、MemAvailable 全部恢复，没有 oops |
| E3 | 换出模型 1 → 启动模型 2 → 解冻模型 1 | 模型 2 无需任何手动操作即可加载，输出一致；模型 1 thaw 用时 21.1 s，输出一致 |

E3 过程中的内存变化：

| 时刻 | MemAvailable | SwapCached | nvmap `free_size` |
|---|---|---|---|
| 模型 1 运行中 | 1.84 GB | 0 | 1.88 GB |
| 模型 1 换出后 | 4.33 GB | 2.37 GB | 6.84 GB |
| 模型 2 加载后 | 0.27 GB | 1.24 GB | 1.54 GB |

模型 2 分配内存的过程中，内核按需回收了约 1.1 GB 的 swap cache。所有测试中都
没有出现 GPU MMU fault，也没有内核警告。

## 已知限制

- **thaw 比冷启动慢。** 换入是逐页读回的，速度约 200 MB/s，4.4 GB 需要约 20 秒。
  对于能从 page cache 快速重启的服务，目前直接重启反而更快。这个方案更适合
  进程状态重建代价高的场景。
- **需要手动控制。** 目前没有自动策略来决定什么时候换出、什么时候换回，都要
  通过 debugfs 操作。
- **nvmap 的路径没有全部覆盖。** 只有 `map_dma_buf` 会触发换入。对已换出的
  handle，CPU `mmap`、内核 `vmap`、cache 维护 ioctl、子 handle 借页以及
  `iovmm/procrank` 这个 debugfs 文件都还没有处理（代码里标了 `TODO(swap)`）。
  因为有 CPU 映射的 buffer 不会被换出，实际使用中是安全的，但并不是每条
  路径都有强制检查。
- **不是所有 buffer 都能换出。** 有 CPU 映射的、被静态导入方使用的、只读映射的、
  启用了压缩的，以及物理连续的 handle 都会留在内存里。测试模型中有两个小
  buffer（292 MiB 和 30 MiB）会被 `-EBUSY` 拒绝，原因还没查清。
- **可用内存估计偏乐观。** nvmap 的预检查把 swap cache 全部算作可用，可能
  高估，这时分配阶段仍可能返回 `-ENOMEM`。
- **换出后进程的 RSS 不会减少**（nvmap 按 handle 引用记账 RSS）。
- **默认每个进程只有一个 VM**；冻结期间新建的通道不会被冻结。

## 后续计划

1. 加快 thaw（批量换入、预读）。
2. 多轮压力测试（两个模型来回轮换）和泄漏检查。
3. 查清那两个返回 `-EBUSY` 的 buffer。
4. 自动换出策略，以及在 GPU 提交任务时自动换回。
5. 补齐上面列出的 nvmap 路径。

## 许可证

这组补丁修改的是 GPL-2.0 许可的内核代码（Linux、nvidia-oot 的 nvmap、nvgpu），
以 **GPL-2.0-only** 发布，见 [LICENSE](LICENSE)。`src/` 中的文件都保留了原有的
SPDX 头，新增文件都是 GPL-2.0-only。本仓库不包含任何 NVIDIA 二进制文件、BSP
镜像或模型文件。
