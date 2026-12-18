# Jetson GPU memory swap

[中文说明](README.zh-CN.md)

Kernel patches for NVIDIA Jetson (L4T R39.2.1, Linux 6.8) that take the GPU
memory of an idle process, move it out to swap, and give it back later. The
process is not killed, and neither the process nor CUDA needs any changes.

On Jetson the GPU shares system RAM, so every CUDA allocation is pinned RAM
for as long as the process lives. With these patches, an idle 7B LLM server
(4.4 GB of GPU buffers) on an 8 GB Orin Nano can be evicted so a second model
of the same size can load and run. The first model can then be thawed and
produces the same output as before.

> **Status: working prototype.** The full evict → run another model → thaw
> cycle passes on real hardware with bit-identical model output. Eviction and
> thaw are triggered by hand through debugfs; see [Limitations](#limitations).

## How it works

```
freeze   nvgpu disables + preempts every TSG of the VM and checks they are idle
evict    1. nvmap prepare: check each large buffer, send dma_buf_move_notify
         2. nvgpu release: clear PTEs (keep the VA), flush TLB, unmap sgt,
                           keep the dma-buf attachment
         3. nvmap finish:  copy pages to a shmem file, free them,
                           start writeback to swap
thaw     nvgpu re-maps each attachment -> nvmap swaps pages back in
         -> PTEs rebuilt at the same GPU VA -> TSGs re-enabled
```

The changes by component:

| Component | Change |
|---|---|
| kernel | `CONFIG_DMABUF_MOVE_NOTIFY=y` |
| nvmap | becomes a dynamic dma-buf exporter (`.pin/.unpin`, no core sgt cache); new `nvmap_swap.c`: swap-ability check, two-phase swap-out to shmem, swap-in on `map_dma_buf`; freeing a swapped-out handle; counts the swap cache in the free-memory pre-check |
| nvgpu | read-write VM mappings use dynamic attachments with a `move_notify` callback; new `vm_swap.c`: freeze / release / evict / thaw; debugfs control in `debug_swap.c` |

Lock order: `vm->swap_lock → vm->update_gmmu_lock → dma_buf resv → nvmap h->lock`.
The `move_notify` callback runs under resv and only sets a flag.

Background and references: [docs/design.md](docs/design.md).

## Repository layout

```
patches/   unified diffs against the stock L4T R39.2.1 sources
  0001-nvmap-swap-out-and-swap-in-handles.patch     (nvidia-oot)
  0002-nvgpu-freeze-evict-thaw-vm.patch             (nvgpu)
  0003-kernel-defconfig-enable-DMABUF_MOVE_NOTIFY.patch
src/       the changed and new files after patching, for browsing
scripts/   apply, build and on-board test scripts
docs/      design notes and references
```

## Build

1. Download the L4T R39.2.1 *Driver Package (BSP) Sources*
   (`public_sources.tbz2`) and extract the kernel, nvidia-oot and nvgpu
   sources as described in NVIDIA's *Kernel Customization* guide.
2. Apply the patches:
   ```bash
   scripts/apply_patches.sh <Linux_for_Tegra/source>
   ```
3. Configure the kernel from `defconfig` and build everything with its own
   version suffix, so the stock kernel and modules stay untouched:
   ```bash
   SRC=<Linux_for_Tegra/source> OUT=<staging dir> LOCALVERSION=-1021-swap scripts/rebuild.sh
   ```
   A distinct `LOCALVERSION` is needed because nvmap.ko built against this
   kernel will not load on a kernel without `DMABUF_MOVE_NOTIFY`
   (`failed to validate module [nvmap] BTF: -22`).
4. Copy `Image` to `/boot`, the modules to `/lib/modules/<release>/`, run
   `depmod`, and add an extlinux entry for the new kernel. Keep the stock
   entry as a fallback.

After a change that only touches nvmap, `scripts/build_nvmap_only.sh` rebuilds
nvmap.ko incrementally.

## Usage

The debugfs interface lives under `/sys/kernel/debug/17000000.gpu/swap/`:

```bash
D=/sys/kernel/debug/17000000.gpu/swap
echo $PID | sudo tee $D/freeze   # stop the process's GPU work
echo $PID | sudo tee $D/evict    # move its large buffers to swap
# ... memory is now available for other processes ...
echo $PID | sudo tee $D/thaw     # bring the buffers back and resume
cat $D/status                    # per-VM state
```

`release` (clear the mappings without moving pages) and `min_size` (default
16 MiB) are also available.

End-to-end test with llama.cpp:

```bash
scp scripts/test_two_models.sh user@jetson:
ssh -t user@jetson 'MODEL=/path/to/model.gguf ./test_two_models.sh'
```

## Results

Hardware: Jetson Orin Nano (8 GB, 7.3 GB usable), NVMe swap. Workload:
llama.cpp `llama-server`, DeepSeek-R1-Distill-Qwen-7B Q4_K_M, `-ngl 99 -c 2048`.
Each check compares 64 tokens at temperature 0 against a baseline.

| Test | Scenario | Result |
|---|---|---|
| A | freeze → release → thaw | output identical; 6 mappings / 4765 MiB; thaw 0.25 s |
| B | freeze → evict → thaw | output identical; 4 buffers / 4442 MiB swapped out; evict 9.8 s, thaw 19.8 s |
| C | memory after evict | no leak, nvmap page pool empty; ~2.2 GB free immediately, ~2.4 GB in swap cache |
| D | `kill -9` while swapped out | SwapFree / SwapCached / MemAvailable fully restored, no oops |
| E3 | evict model 1, start model 2, thaw model 1 | model 2 loads with no manual step and its output is identical; model 1 thaw 21.1 s, output identical |

Memory during E3:

| Point | MemAvailable | SwapCached | nvmap `free_size` |
|---|---|---|---|
| model 1 running | 1.84 GB | 0 | 1.88 GB |
| model 1 evicted | 4.33 GB | 2.37 GB | 6.84 GB |
| model 2 loaded | 0.27 GB | 1.24 GB | 1.54 GB |

The kernel reclaimed about 1.1 GB of swap cache on demand while model 2
allocated its memory. No GPU MMU faults or kernel warnings occurred in any
test.

## Limitations

- **Thaw is slower than a cold reload.** Swap-in reads page by page at
  about 200 MB/s, so a 4.4 GB thaw takes about 20 s. For a server that
  restarts quickly from page cache, restarting is currently faster. The
  approach pays off when process state is expensive to rebuild.
- **Manual control.** Nothing decides automatically when to evict or thaw;
  that has to go through debugfs.
- **Partial coverage of nvmap paths.** Swap-in happens only on
  `map_dma_buf`. CPU `mmap`, kernel `vmap`, cache maintenance ioctls,
  sub-handle page borrowing and the `iovmm/procrank` debugfs file are not
  handled for a swapped-out handle (marked `TODO(swap)` in the code).
  Buffers with CPU mappings are never swapped out, which keeps this safe in
  practice, but it is not enforced on every path.
- **Not everything moves.** Buffers with CPU mappings, static importers,
  read-only mappings, compressed mappings and physically contiguous handles
  stay resident. Two small buffers (292 MiB, 30 MiB) of the test model are
  refused with `-EBUSY` for a reason not yet identified.
- **Optimistic free-memory estimate.** The nvmap pre-check counts the whole
  swap cache as available, which can overestimate. The allocation can then
  still fail with `-ENOMEM`.
- **Process RSS is not reduced** after eviction (nvmap accounts RSS per
  handle reference).
- **One VM per process** is assumed, and channels created while frozen are
  not frozen.

## Roadmap

1. Faster thaw (batched / readahead swap-in).
2. Multi-round stress tests (alternating two models) and leak checks.
3. Identify the two `-EBUSY` buffers.
4. Automatic eviction policy and on-demand thaw on GPU submit.
5. Cover the remaining nvmap paths listed above.

## License

The patches modify GPL-2.0 kernel code (Linux, nvidia-oot nvmap, nvgpu) and
are released under **GPL-2.0-only**; see [LICENSE](LICENSE). Every file in
`src/` keeps its original SPDX header, and the new files are GPL-2.0-only.
This repository contains no NVIDIA binaries, BSP images or model files.
