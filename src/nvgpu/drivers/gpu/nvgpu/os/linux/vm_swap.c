// SPDX-License-Identifier: GPL-2.0-only
/*
 * Freeze / release / evict / thaw the GPU mappings of one VM.
 *
 * Flow:
 *   freeze  disable + preempt every TSG of the VM, check they are idle.
 *   evict   for each large mapping: nvmap prepare (move_notify), then
 *           release the notified mappings (clear PTEs, flush TLB, unmap the
 *           sgt but keep the attachment), then nvmap finish (copy the pages
 *           to shmem and free them).
 *   release like evict but only clears PTEs and unmaps, pages stay put
 *           (debug aid to tell nvgpu problems from nvmap problems).
 *   thaw    re-map each revoked attachment (nvmap swaps in on demand),
 *           rebuild the PTEs at the original GPU VA, re-enable the TSGs.
 *
 * Lock order (see swap_lock in include/nvgpu/vm.h):
 *   vm->swap_lock -> vm->update_gmmu_lock -> dmabuf->resv
 *   vm->swap_lock -> tsg->ch_list_lock (inside nvgpu_tsg_disable/enable)
 *   update_gmmu_lock and ch_list_lock are never held together.
 *   move_notify runs under resv, so it must not take swap_lock or
 *   update_gmmu_lock.
 *
 * Callers (other than move_notify) must hold gk20a_busy(g).
 */

#include <linux/dma-buf.h>
#include <linux/dma-direction.h>
#include <linux/scatterlist.h>
#include <linux/nvmap.h>

#include <nvgpu/gk20a.h>
#include <nvgpu/vm.h>
#include <nvgpu/gmmu.h>
#include <nvgpu/kmem.h>
#include <nvgpu/lock.h>
#include <nvgpu/rwsem.h>
#include <nvgpu/list.h>
#include <nvgpu/nvgpu_mem.h>
#include <nvgpu/rbtree.h>
#include <nvgpu/channel.h>
#include <nvgpu/tsg.h>
#include <nvgpu/runlist.h>
#include <nvgpu/fifo.h>
#include <nvgpu/nvgpu_sgt.h>
#include <nvgpu/linux/vm.h>
#include <nvgpu/vm_area.h>
#include <nvgpu/linux/nvgpu_mem.h>

#include "os_linux.h"
#include "dmabuf_priv.h"
#include "vm_swap.h"

/*
 * Called by nvmap via dma_buf_move_notify() with the dma_buf resv held.
 * It cannot refuse and cannot take nvgpu locks, so it only marks the
 * mapping; the actual teardown happens later in vm_swap_release_locked().
 * The VM must already be frozen, otherwise the GPU could still be using it.
 */
static void nvgpu_vm_swap_move_notify(struct dma_buf_attachment *attach)
{
	struct nvgpu_mapped_buf *mb = attach->importer_priv;
	struct vm_gk20a *vm;
	struct gk20a *g;

	if (mb == NULL)
		return;
	vm = mb->vm;
	g = gk20a_from_vm(vm);

	if (WARN_ON_ONCE(!READ_ONCE(vm->swap_frozen))) {
		nvgpu_err(g, "vm %p is not frozen", vm);
	}
	nvgpu_atomic_set(&mb->swap_notified, 1);
}

/* Also used to recognise our dynamic attachments (importer_ops). */
const struct dma_buf_attach_ops nvgpu_vm_swap_attach_ops = {
	.allow_peer2peer = false,
	.move_notify = nvgpu_vm_swap_move_notify,
};

/*
 * Find the VM of the first channel owned by @tgid and take a reference.
 * Known limitation: a process with several VMs only gets its first one.
 */
struct vm_gk20a *nvgpu_vm_swap_find_vm_by_tgid(struct gk20a *g, pid_t tgid)
{
	for (u32 chid = 0; chid < g->fifo.num_channels; chid++) {
		struct nvgpu_channel *ch = nvgpu_channel_from_id(g, chid);
		struct vm_gk20a *vm;

		if (ch == NULL)
			continue;

		if (ch->tgid == tgid && ch->vm != NULL) {
			vm = ch->vm;
			nvgpu_vm_get(vm);
			nvgpu_channel_put(ch);
			return vm;
		}
		nvgpu_channel_put(ch);
	}
	return NULL;
}

/*
 * Collect the distinct TSGs whose channels use @vm. Allocated with
 * nvgpu_kzalloc because nvgpu_vm_remove() frees a leftover array.
 * Known limitation: channels created after the freeze are not frozen.
 */
static int vm_swap_collect_tsgs(struct vm_gk20a *vm,
		struct nvgpu_vm_swap_tsg **out, u32 *num_out)
{
	struct gk20a *g = gk20a_from_vm(vm);
	struct nvgpu_vm_swap_tsg *tsgs;
	u32 num = 0;

	tsgs = nvgpu_kzalloc(g, sizeof(*tsgs) * g->fifo.num_channels);
	if (tsgs == NULL)
		return -ENOMEM;

	for (u32 chid = 0; chid < g->fifo.num_channels; chid++) {
		struct nvgpu_channel *ch = nvgpu_channel_from_id(g, chid);
		struct nvgpu_tsg *tsg;

		if (ch == NULL)
			continue;
		if (ch->vm != vm) {
			nvgpu_channel_put(ch);
			continue;
		}
		tsg = nvgpu_tsg_from_ch(ch);
		if (tsg == NULL) {
			nvgpu_channel_put(ch);
			continue;
		}

		bool found = false;
		for (u32 i = 0; i < num; i++) {
			if (tsgs[i].tsgid == tsg->tsgid) {
				found = true;
				break;
			}
		}
		if (!found) {
			tsgs[num].tsgid = tsg->tsgid;
			tsgs[num].tgid  = tsg->tgid;
			num++;
		}

		nvgpu_channel_put(ch);
	}
	if (num == 0) {
		nvgpu_kfree(g, tsgs);
		return -ENOENT;
	}

	*out = tsgs;
	*num_out = num;
	return 0;
}

/*
 * After disable + preempt a channel may still have queued GPFIFO work
 * (busy/next/pending_acquire); such a TSG is not idle.
 */
static bool vm_swap_tsg_is_idle(struct gk20a *g,
		struct nvgpu_tsg *tsg)
{
	struct nvgpu_channel *ch = NULL;
	struct nvgpu_channel_hw_state state;
	bool idle = true;

	nvgpu_rwsem_down_read(&tsg->ch_list_lock);
	nvgpu_list_for_each_entry(ch, &tsg->ch_list, nvgpu_channel, ch_entry) {
		g->ops.channel.read_state(g, ch->runlist->id, ch->chid, &state);

		if (state.busy || state.next || state.pending_acquire) {
			idle = false;
		}
	}
	nvgpu_rwsem_up_read(&tsg->ch_list_lock);

	return idle;
}

/*
 * Re-enable the TSGs recorded at freeze time and drop the record.
 * Caller holds swap_lock, not update_gmmu_lock.
 *
 * A TSG that was freed (and maybe reused by another process) while frozen
 * is skipped: its disable count is reset on the next nvgpu_tsg_open(), and
 * enabling it here would decrement someone else's count.
 */
static void vm_swap_enable_tsgs(struct vm_gk20a *vm)
{
	struct nvgpu_tsg *tsg;
	struct gk20a *g = gk20a_from_vm(vm);

	for (u32 i = 0; i < vm->swap_num_tsgs; i++) {
		tsg = nvgpu_tsg_check_and_get_from_id(g, vm->swap_tsgs[i].tsgid);
		if (tsg == NULL)
			continue;

		if (tsg->in_use && tsg->tgid == vm->swap_tsgs[i].tgid)
			nvgpu_tsg_enable(tsg);
	}

	nvgpu_kfree(g, vm->swap_tsgs);
	vm->swap_tsgs = NULL;
	vm->swap_num_tsgs = 0;
}

/*
 * Stop the GPU from touching @vm: disable and preempt every TSG, then make
 * sure all of them are idle. On any failure everything is re-enabled.
 * swap_frozen is written with WRITE_ONCE because move_notify reads it
 * without swap_lock.
 */
int nvgpu_vm_swap_freeze(struct vm_gk20a *vm)
{
	struct gk20a *g = gk20a_from_vm(vm);
	struct nvgpu_vm_swap_tsg *tsgs;
	struct nvgpu_tsg *tsg;
	u32 num_tsgs;
	int err;

	nvgpu_mutex_acquire(&vm->swap_lock);

	if (vm->swap_frozen) {
		err = -EALREADY;
		goto out;
	}

	err = vm_swap_collect_tsgs(vm, &tsgs, &num_tsgs);
	if (err)
		goto out;

	vm->swap_tsgs = tsgs;
	vm->swap_num_tsgs = 0;

	for (u32 i = 0; i < num_tsgs; i++) {
		tsg = nvgpu_tsg_check_and_get_from_id(g, tsgs[i].tsgid);
		if (tsg == NULL)
			continue;

		nvgpu_tsg_disable(tsg);
		vm->swap_num_tsgs = i + 1;
		err = nvgpu_tsg_preempt(g, tsg);
		if (err)
			goto rollback;
	}
	for (u32 i = 0; i < num_tsgs; i++) {
		tsg = nvgpu_tsg_check_and_get_from_id(g, tsgs[i].tsgid);

		if (tsg != NULL && !vm_swap_tsg_is_idle(g, tsg)) {
			err = -EBUSY;
			goto rollback;
		}
	}

	WRITE_ONCE(vm->swap_frozen, true);
	goto out;
rollback:
	vm_swap_enable_tsgs(vm);
out:
	nvgpu_mutex_release(&vm->swap_lock);
	return err;
}

/*
 * A mapping can be released if it is large enough, backed by sysmem, not
 * compressed (comptags are tied to physical pages) and uses our dynamic
 * attachment (static attachments never receive move_notify).
 */
static bool vm_swap_mapping_is_candidate(
		struct nvgpu_mapped_buf *mb, u64 min_size)
{
	bool candidate = false;

	candidate = ((!mb->revoked) &&
		     (mb->size >= min_size) &&
		     nvgpu_aperture_is_sysmem(mb->aperture) &&
		     (mb->os_priv.attachment != NULL) &&
		     (mb->os_priv.attachment->importer_ops ==
				&nvgpu_vm_swap_attach_ops));

#ifdef CONFIG_NVGPU_COMPRESSION
	candidate = candidate && (!mb->compr_kind_selected);
#endif

	return candidate;
}

/*
 * Clear the PTEs of @mb (keeping its VA reserved) and unmap its sgt, but
 * keep the attachment so nvmap can notify it and thaw can re-map it.
 * PTEs are cleared before the sgt is unmapped so the GPU page table never
 * points at unmapped memory. The TLB is only flushed when @batch finishes,
 * so pages must not be freed before vm_swap_release_locked() returns.
 * Caller holds update_gmmu_lock.
 */
static int vm_swap_release_one(struct vm_gk20a *vm,
		struct nvgpu_mapped_buf *mb,
		struct vm_gk20a_mapping_batch *batch)
{
	struct gk20a *g = gk20a_from_vm(vm);
	int err = 0;
	enum dma_data_direction dir = nvgpu_mapped_buf_dir(mb);

	err = g->ops.mm.gmmu.unmap(vm,
			     mb->addr,
			     mb->size,
			     mb->pgsz_idx,
			     false,
			     gk20a_mem_flag_none,
			     (mb->vm_area != NULL) ?
			     mb->vm_area->sparse : false,
			     batch);
	if(err != 0)
		return err;

	dma_buf_unmap_attachment_unlocked(mb->os_priv.attachment,
					  mb->os_priv.sgt, dir);
	mb->os_priv.sgt = NULL;
	mb->revoked = true;
	vm->swap_revoked_bytes += mb->size;
	return err;
}

/*
 * Release every candidate mapping (only notified ones if @only_notified).
 * The TLB is invalidated before returning, so nvmap may free the pages
 * afterwards. On error, mappings already released stay revoked for thaw.
 *
 * Caller must hold vm->swap_lock and the VM must be frozen.
 * Returns the number of released mappings, or a negative error code.
 */
static int vm_swap_release_locked(struct vm_gk20a *vm, u64 min_size,
		bool only_notified)
{
	struct vm_gk20a_mapping_batch batch;
	struct nvgpu_mapped_buf *mb;
	struct nvgpu_rbtree_node *node;
	int err = 0;
	int nums_released = 0;

	if (WARN_ON(!vm->swap_frozen))
		return -EINVAL;

	nvgpu_mutex_acquire(&vm->update_gmmu_lock);

	nvgpu_vm_mapping_batch_start(&batch);
	nvgpu_rbtree_enum_start(0, &node, vm->mapped_buffers);
	while (node != NULL) {
		mb = mapped_buffer_from_rbtree_node(node);

		if (vm_swap_mapping_is_candidate(mb, min_size) &&
		    (!only_notified ||
		     nvgpu_atomic_read(&mb->swap_notified) == 1)) {
			err = vm_swap_release_one(vm, mb, &batch);
			if (err != 0)
				break;
			nums_released++;
		}
		nvgpu_rbtree_enum_next(&node, node);
	}
	nvgpu_vm_mapping_batch_finish_locked(vm, &batch);
	nvgpu_mutex_release(&vm->update_gmmu_lock);
	return err != 0 ? err : nums_released;
}

int nvgpu_vm_swap_release(struct vm_gk20a *vm, u64 min_size)
{
	int ret;

	nvgpu_mutex_acquire(&vm->swap_lock);

	if (!vm->swap_frozen) {
		nvgpu_mutex_release(&vm->swap_lock);
		return -EINVAL;
	}

	ret = vm_swap_release_locked(vm, min_size, false);

	nvgpu_mutex_release(&vm->swap_lock);
	return ret;
}

/*
 * Re-map the kept attachment and rebuild the PTEs at the original VA.
 * The direction must match the original mapping, since nvmap looks up its
 * sgt stash by (device, direction). Mapping the attachment makes nvmap swap
 * the pages back in if needed. Compressed mappings were never released, so
 * ctag_offset is 0. batch is NULL: flush the TLB for each mapping.
 * Caller holds update_gmmu_lock.
 */
static int vm_swap_rebuild_one(struct vm_gk20a *vm,
		struct nvgpu_mapped_buf *mb)
{
	enum dma_data_direction dir;
	struct sg_table *sgt;
	struct nvgpu_sgt *nvgpu_sgt;
	struct gk20a *g;
	u64 addr;

	g = gk20a_from_vm(vm);
	dir = (mb->rw_flag == gk20a_mem_flag_read_only) ? DMA_TO_DEVICE : DMA_BIDIRECTIONAL;
	sgt = dma_buf_map_attachment_unlocked(mb->os_priv.attachment, dir);
	if(IS_ERR(sgt))
		return PTR_ERR(sgt);

	nvgpu_sgt = nvgpu_linux_sgt_create(g, sgt);
	if(nvgpu_sgt == NULL) {
		dma_buf_unmap_attachment_unlocked(mb->os_priv.attachment, sgt, dir);
		return -ENOMEM;
	}
	addr = g->ops.mm.gmmu.map(vm, mb->addr, nvgpu_sgt, mb->phys_offset, mb->size,
			mb->pgsz_idx, mb->pte_kind, 0, mb->flags, mb->rw_flag,
				false, false, false, NULL, mb->aperture);
	nvgpu_sgt_free(g, nvgpu_sgt);
	if(addr != mb->addr) {
		dma_buf_unmap_attachment_unlocked(mb->os_priv.attachment, sgt, dir);
		return -ENOMEM;
	}

	mb->os_priv.sgt = sgt;
	mb->revoked = false;
	nvgpu_atomic_set(&mb->swap_notified, 0);
	vm->swap_revoked_bytes -= mb->size;
	return 0;
}

/*
 * Rebuild every revoked mapping, then re-enable the TSGs. If any rebuild
 * fails the VM stays frozen: the TSGs must never run while a PTE is empty.
 */
int nvgpu_vm_swap_thaw(struct vm_gk20a *vm)
{
	struct nvgpu_rbtree_node *node;
	struct nvgpu_mapped_buf *mb;
	int err = 0;

	nvgpu_mutex_acquire(&vm->swap_lock);

	if (!vm->swap_frozen) {
		nvgpu_mutex_release(&vm->swap_lock);
		return -EINVAL;
	}

	nvgpu_mutex_acquire(&vm->update_gmmu_lock);

	nvgpu_rbtree_enum_start(0, &node, vm->mapped_buffers);
	while (node != NULL) {
		mb = mapped_buffer_from_rbtree_node(node);
		if (mb->revoked) {
			err = vm_swap_rebuild_one(vm, mb);
			if (err != 0){
				nvgpu_mutex_release(&vm->update_gmmu_lock);
				nvgpu_mutex_release(&vm->swap_lock);
				return err;
			}
		}
		nvgpu_rbtree_enum_next(&node, node);
	}
	nvgpu_mutex_release(&vm->update_gmmu_lock);
	vm_swap_enable_tsgs(vm);
	WRITE_ONCE(vm->swap_frozen, false);
	nvgpu_mutex_release(&vm->swap_lock);
	return 0;
}

/*
 * Swap out the large buffers of a frozen VM. swap_lock is held throughout
 * so nobody can thaw the VM between the phases.
 *
 *   1. notify:  nvmap prepare for each candidate; buffers nvmap refuses
 *               (CPU mapped, pinned, ...) are skipped and not released.
 *   2. release: release the notified mappings; the TLB is flushed once,
 *               which must happen before any page is freed.
 *   3. evict:   nvmap finish for each revoked + notified mapping. -EALREADY
 *               means another mapping of the same dma_buf already swapped
 *               it; other errors leave the pages in place for thaw.
 *
 * update_gmmu_lock is dropped between phases (phase 2 takes it itself), so
 * each phase walks the tree from scratch. Calling nvmap with
 * update_gmmu_lock held follows update_gmmu_lock -> resv -> h->lock.
 *
 * Returns the number of swapped-out buffers (bytes would overflow int),
 * or a negative error code.
 */
int nvgpu_vm_swap_evict(struct vm_gk20a *vm, u64 min_size)
{
	struct nvgpu_mapped_buf *mb;
	struct nvgpu_rbtree_node *node;
	struct gk20a *g;
	int err = 0;
	int nr_evicted = 0;
	u64 bytes_evicted = 0;

	g = gk20a_from_vm(vm);
	nvgpu_mutex_acquire(&vm->swap_lock);

	if (!vm->swap_frozen) {
		nvgpu_mutex_release(&vm->swap_lock);
		return -EINVAL;
	}

	/* Phase 1: ask nvmap to notify importers; failures just skip the buffer. */
	nvgpu_mutex_acquire(&vm->update_gmmu_lock);
	nvgpu_rbtree_enum_start(0, &node, vm->mapped_buffers);
	while (node != NULL) {
		mb = mapped_buffer_from_rbtree_node(node);

		if (vm_swap_mapping_is_candidate(mb, min_size)) {
			struct dma_buf *dmabuf = mb->os_priv.dmabuf;

			err = nvmap_swap_dynamic_prepare(dmabuf);
			if (err != 0)
				nvgpu_info(g, "swap: skip gva=0x%llx size=%llu dmabuf=%p: prepare failed %d",
					   mb->addr, mb->size, dmabuf, err);
		}
		nvgpu_rbtree_enum_next(&node, node);
	}
	nvgpu_mutex_release(&vm->update_gmmu_lock);

	/* Phase 2: release notified mappings; TLB is invalidated before it returns. */
	err = vm_swap_release_locked(vm, min_size, true);
	if (err < 0) {
		nvgpu_err(g, "swap: release failed %d, leaving revoked mappings for thaw", err);
		goto out_unlock;
	}

	/* Phase 3: let nvmap copy pages to shmem and free them. */
	nvgpu_mutex_acquire(&vm->update_gmmu_lock);
	nvgpu_rbtree_enum_start(0, &node, vm->mapped_buffers);
	while (node != NULL) {
		mb = mapped_buffer_from_rbtree_node(node);

		if (mb->revoked && nvgpu_atomic_read(&mb->swap_notified) == 1) {
			struct dma_buf *dmabuf = mb->os_priv.dmabuf;
			int ret;

			ret = nvmap_swap_dynamic_finish(dmabuf);
			if (ret == 0) {
				nr_evicted++;
				bytes_evicted += (u64)dmabuf->size;
			} else if (ret != -EALREADY) {
				nvgpu_info(g, "swap: finish failed gva=0x%llx size=%llu dmabuf=%p: %d",
					   mb->addr, mb->size, dmabuf, ret);
			}
		}
		nvgpu_rbtree_enum_next(&node, node);
	}
	nvgpu_mutex_release(&vm->update_gmmu_lock);

	nvgpu_info(g, "swap: evicted %d buffer(s), %llu MiB",
		   nr_evicted, bytes_evicted >> 20);
	err = nr_evicted;
out_unlock:
	nvgpu_mutex_release(&vm->swap_lock);
	return err;
}
