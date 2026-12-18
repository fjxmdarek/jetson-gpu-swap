/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Freeze / release / evict / thaw the GPU mappings of one VM.
 *
 *   running --freeze--> frozen --release/evict--> frozen + revoked mappings
 *      ^                                                   |
 *      +-------------------------thaw----------------------+
 *
 * Releasing a mapping unmaps its sgt but keeps the dma-buf attachment, so
 * nvmap can send move_notify through it and thaw can re-map it.
 */

#ifndef NVGPU_OS_LINUX_VM_SWAP_H
#define NVGPU_OS_LINUX_VM_SWAP_H

#include <linux/types.h>
#include <nvgpu/types.h>

struct gk20a;
struct vm_gk20a;
struct dma_buf_attach_ops;

/* Importer ops for nvgpu's dynamic dma-buf attachments. */
extern const struct dma_buf_attach_ops nvgpu_vm_swap_attach_ops;

/*
 * A TSG recorded at freeze time. tgid is used on thaw to make sure the
 * TSG was not freed and handed to another process in the meantime.
 */
struct nvgpu_vm_swap_tsg {
	u32 tsgid;
	pid_t tgid;
};

/* Default minimum mapping size to release; tunable via debugfs. */
#define NVGPU_VM_SWAP_DEFAULT_MIN_SIZE	(16ULL << 20)

int nvgpu_vm_swap_freeze(struct vm_gk20a *vm);
int nvgpu_vm_swap_release(struct vm_gk20a *vm, u64 min_size);
int nvgpu_vm_swap_thaw(struct vm_gk20a *vm);
int nvgpu_vm_swap_evict(struct vm_gk20a *vm, u64 min_size);

/*
 * Find the VM of process @tgid and take a reference (nvgpu_vm_get).
 * The caller must nvgpu_vm_put() it. Returns NULL if not found.
 */
struct vm_gk20a *nvgpu_vm_swap_find_vm_by_tgid(struct gk20a *g, pid_t tgid);

#endif /* NVGPU_OS_LINUX_VM_SWAP_H */
