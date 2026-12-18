# Design notes / 设计笔记

## The problem / 要解决的问题

On Jetson the GPU has no memory of its own. Every CUDA allocation is ordinary
system RAM handed out by the `nvmap` driver and mapped into the GPU by
`nvgpu`. On an 8 GB Orin Nano, one 7B model (about 4.4 GB of GPU buffers) plus
the OS leaves no room for a second model of the same size.

A desktop GPU driver can move idle buffers out of VRAM. The Jetson stack has
nothing comparable. Once a process holds GPU memory, those pages stay pinned
in RAM for the lifetime of the process, even while it sits idle. The only way
to get the memory back is to kill the process and reload it later.

The goal of this project: **take an idle GPU process's memory away without
killing it, let another process use that memory, and later give it back so
the first process continues exactly where it stopped.** Neither CUDA nor the
application needs to change.

Jetson 的 GPU 没有独立显存：CUDA 分配的都是由 `nvmap` 分出、再由 `nvgpu`
映射给 GPU 的普通系统内存。8 GB 的 Orin Nano 上，一个 7B 模型（约 4.4 GB
GPU buffer）加上系统，就放不下第二个同样大小的模型。

桌面 GPU 的驱动可以把闲置 buffer 从显存里挪出去，Jetson 的软件栈没有类似的
机制。进程一旦拿到 GPU 内存，这些页在进程退出前会一直钉在内存里，哪怕进程
处于空闲状态。想拿回内存，只能杀掉进程，以后再重新加载。

本项目的目标：**在不杀进程的前提下，把空闲 GPU 进程的内存拿走给别的进程用，
之后再还回去，让原进程从停下的地方继续运行。** CUDA 和应用程序都不需要改。

## Approach in one paragraph / 方案概要

nvgpu freezes the idle process's GPU VM (disables and preempts its TSGs).
nvmap, now a *dynamic* dma-buf exporter, sends `move_notify` to the
importers. nvgpu clears the PTEs and unmaps the buffers while keeping the
attachments. nvmap copies the pages into a shmem file, frees them, and pushes
the shmem pages to swap. On thaw, nvgpu re-maps each attachment. That makes
nvmap swap the data back in, and nvgpu rebuilds the PTEs at the same GPU
virtual addresses and re-enables the TSGs.

nvgpu 冻结空闲进程的 GPU VM（disable 并 preempt 它的 TSG）。nvmap 改成
dma-buf 的*动态*导出方，向导入方发 `move_notify`。nvgpu 清掉 PTE、unmap
buffer，但保留 attachment。nvmap 把页拷进 shmem 文件后释放原页，并把 shmem
页推到 swap。解冻时 nvgpu 重新 map 每个 attachment，这一步会触发 nvmap 把
数据换回来；nvgpu 再在原来的 GPU 虚拟地址上重建 PTE，最后放行 TSG。

## References / 参考

Linux kernel (6.8, as shipped in L4T R39.2.1):

- `Documentation/driver-api/dma-buf.rst`: dynamic importers/exporters,
  `move_notify`, and the reservation-lock rules.
- `drivers/dma-buf/dma-buf.c`: `dma_buf_dynamic_attach`,
  `dma_buf_move_notify`, `dma_buf_map_attachment`, and the `.pin`/`.unpin`
  semantics.
- `drivers/gpu/drm/ttm/ttm_tt.c`: `ttm_tt_swapout`. Copying buffer pages into
  shmem is modelled on it.
- `drivers/gpu/drm/i915/gem/i915_gem_shmem.c`: `__shmem_writeback`. Pushing
  shmem pages to swap right away is modelled on it.
- `drivers/gpu/drm/drm_gem.c`: `drm_gem_lock_reservations`. Locking several
  resv objects with a ww_acquire_ctx follows it.
- `mm/page_alloc.c` / `mm/show_mem.c`: `si_mem_available`. MemAvailable does
  not count clean swap-cache pages.

NVIDIA L4T R39.2.1 public sources (`public_sources.tbz2`):

- `nvidia-oot/drivers/video/tegra/nvmap/`: handle allocation
  (`nvmap_alloc.c`), the dma-buf exporter (`nvmap_dmabuf.c`), and the
  free-memory pre-check (`nvmap_heap.c: system_heap_free_mem`).
- `nvgpu/drivers/gpu/nvgpu/`: VM mapping (`common/mm/vm.c`,
  `os/linux/vm.c`), and TSG disable and preempt (`common/fifo/tsg.c`).
