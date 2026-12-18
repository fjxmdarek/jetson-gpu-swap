/* SPDX-License-Identifier: GPL-2.0-only
 * SPDX-FileCopyrightText: Copyright (c) 2009-2025 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 *
 * structure declarations for nvmem and nvmap user-space ioctls
 */

#ifndef _LINUX_NVMAP_H
#define _LINUX_NVMAP_H

#include <linux/rbtree.h>
#include <linux/file.h>
#include <linux/dma-buf.h>
#include <linux/device.h>
#include <uapi/linux/nvmap.h>

int nvmap_register_vidmem_carveout(struct device *dma_dev,
		phys_addr_t base, size_t size);

/*
 * Two-phase swap-out of the nvmap handle behind @dma_buf, used by nvgpu:
 *   prepare: check the handle can be swapped and send move_notify to all
 *            dynamic importers;
 *   finish:  after the importers released their mappings, copy the pages
 *            to shmem and free them.
 * Both return 0 or a negative errno (-EBUSY, -EINVAL, ...).
 */
int nvmap_swap_dynamic_prepare(struct dma_buf *dma_buf);
int nvmap_swap_dynamic_finish(struct dma_buf *dma_buf);

#endif /* _LINUX_NVMAP_H */
