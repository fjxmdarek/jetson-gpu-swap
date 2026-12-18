/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nvmap handle swap-out / swap-in: interface internal to the nvmap module.
 * The entry points used by nvgpu are declared in include/linux/nvmap.h.
 */
#ifndef __NVMAP_SWAP_H
#define __NVMAP_SWAP_H

struct nvmap_handle;
int nvmap_swap_check_handle(struct nvmap_handle *h);
int nvmap_swap_from_shmem(struct nvmap_handle *h);

#endif /* __NVMAP_SWAP_H */
