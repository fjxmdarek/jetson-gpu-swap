// SPDX-License-Identifier: GPL-2.0-only
/*
 * nvmap handle swap-out / swap-in.
 *
 * A page-allocated (IOVMM) handle can be moved into a shmem file so the
 * kernel can write it to swap, and later be brought back on demand.
 *
 * Swap-out is split in two phases, driven by nvgpu:
 *
 *   nvgpu: freeze VM                    GPU no longer touches the pages
 *   nvgpu -> nvmap_swap_dynamic_prepare()
 *              lock resv(s) -> check -> dma_buf_move_notify() -> unlock
 *   nvgpu: release mappings             clear PTEs, flush TLB, unmap sgt
 *   nvgpu -> nvmap_swap_dynamic_finish()
 *              lock resv(s) + h->lock -> re-check -> drop sgt stash
 *              -> copy to shmem -> free pages -> mark swapped out
 *              -> unlock -> start writeback
 *
 * Swap-in happens lazily in nvmap_swap_from_shmem(), called from the
 * map_dma_buf path (e.g. when nvgpu thaws the VM).
 *
 * Lock order: dma_buf resv (both rw and ro, taken with a ww ctx) -> h->lock.
 */
#define pr_fmt(fmt)	"%s: " fmt, __func__

#include <linux/list.h>
#include <linux/dma-resv.h>
#include <linux/dma-buf.h>
#include <linux/mutex.h>
#include <linux/lockdep.h>
#include <linux/export.h>
#include <linux/nvmap.h>
#include <linux/file.h>
#include <linux/shmem_fs.h>
#include <linux/pagemap.h>
#include <linux/writeback.h>
#include <linux/swap.h>
#include <linux/sched.h>
#include <linux/nvmap.h>

#include "nvmap_dev.h"
#include "nvmap_alloc.h"
#include "nvmap_swap.h"
#include "nvmap_handle.h"
#include "nvmap_dmabuf.h"
#include "nvmap_alloc.h"
#include "nvmap_alloc_int.h"

/*
 * Decide whether @h can be swapped out right now.
 *
 * Caller holds h->lock: CPU map counters are only incremented under it, and
 * swapped_out is set under it, so no new CPU mapping can sneak in between
 * the check and the swap-out. static_count is protected by the resv locks,
 * which prepare/finish also hold.
 *
 * Returns 0 if swappable, otherwise a negative errno describing why not.
 */
int nvmap_swap_check_handle(struct nvmap_handle *h)
{
	int umap_count, kmap_count, static_count;
	struct nvmap_pgalloc pgalloc;
	pgalloc = h->pgalloc;

	lockdep_assert_held(&h->lock);

	umap_count = atomic_read(&h->umap_count);
	kmap_count = atomic_read(&h->kmap_count);
	static_count = atomic_read(&h->static_count);

	if (h->swapped_out) {
		pr_debug("h=0x%p size=%zu: already swapped out\n", h, h->size);
		return -EALREADY;
	}
	if (!h->alloc || !h->heap_pgalloc) {
		pr_debug("h=0x%p size=%zu: not page-allocated (alloc=%d heap_pgalloc=%d)\n",
			 h, h->size, h->alloc, h->heap_pgalloc);
		return -EINVAL;
	}
	if (h->from_va || h->is_subhandle || h->has_hugetlbfs_pages) {
		pr_debug("h=0x%p size=%zu: pages not owned (from_va=%d subhandle=%d hugetlbfs=%d)\n",
			 h, h->size, h->from_va, h->is_subhandle,
			 h->has_hugetlbfs_pages);
		return -EINVAL;
	}
	if (umap_count > 0 || kmap_count > 0 || h->vaddr) {
		pr_debug("h=0x%p size=%zu: CPU mapped (umaps=%d kmaps=%d vaddr=%p)\n",
			 h, h->size, umap_count, kmap_count, h->vaddr);
		return -EBUSY;
	}
	/* Static importers, or pages lent to a sub-handle via pg_ref. */
	if (static_count != 0 || !list_empty(&h->pg_ref)) {
		pr_debug("h=0x%p size=%zu: pinned (static_count=%d pg_ref_linked=%d)\n",
			 h, h->size, static_count, !list_empty(&h->pg_ref));
		return -EBUSY;
	}
	/* Swap-in allocates page by page, so physical contiguity would be lost. */
	if (pgalloc.contig) {
		pr_debug("h=0x%p size=%zu: contiguous pages not supported\n",
			 h, h->size);
		return -EOPNOTSUPP;
	}
	return 0;
}

/*
 * A handle can have two dma_bufs (h->dmabuf and h->dmabuf_ro) sharing the
 * same pages but with separate resv objects, so both must be locked. resv
 * locks are ww_mutexes; this follows drm_gem_lock_reservations().
 */
static int nvmap_swap_lock_reservations(struct dma_resv **objs, int count, struct ww_acquire_ctx *ctx)
{
	int contended = -1;
	int i, j, ret;

	ww_acquire_init(ctx, &reservation_ww_class);

retry:
	if (contended != -1) {
		ret = dma_resv_lock_slow_interruptible(objs[contended], ctx);
		if (ret) {
			ww_acquire_fini(ctx);
			return ret;
		}
	}
	for (i = 0 ; i < count ; i++) {
		if (i == contended)
			continue;

		ret = dma_resv_lock_interruptible(objs[i], ctx);
		if (ret) {
			for (j = 0 ; j < i ; j++)
				dma_resv_unlock(objs[j]);

			if (contended != -1 && contended >= i)
				dma_resv_unlock(objs[contended]);
			if (ret == -EDEADLK) {
				contended = i;
				goto retry;
			}
			ww_acquire_fini(ctx);
			return ret;
		}
	}
	ww_acquire_done(ctx);
	return 0;
}

static void nvmap_swap_release_reservations(struct dma_resv **objs, int count, struct ww_acquire_ctx *ctx)
{
	int i;
	for (i = 0; i < count; i++)
		dma_resv_unlock(objs[i]);

	ww_acquire_fini(ctx);
}

/* State for one "lock all resv of a handle" round; lives on the caller's stack. */
struct nvmap_swap_resv {
	struct nvmap_handle *h;
	struct dma_buf *dmabuf;		/* caller's dma_buf, caller owns the ref */
	struct dma_buf *other;		/* the sibling dma_buf, ref held by us; may be NULL */
	struct dma_resv *objs[2];
	int count;
	struct ww_acquire_ctx ctx;
};

/*
 * Lock every resv of the handle behind @dmabuf (one or two).
 * On success holds: a handle ref, a ref on the sibling dma_buf (if any) and
 * all resv locks. On failure holds nothing; do not call nvmap_swap_unlock().
 */
static int nvmap_swap_lock(struct nvmap_swap_resv *r, struct dma_buf *dmabuf)
{
	struct nvmap_handle_info *info;
	int err;

	if (!dmabuf_is_nvmap(dmabuf))
		return -EINVAL;

	info = dmabuf->priv;
	r->dmabuf = dmabuf;
	r->h = nvmap_handle_get(info->handle);
	if (!r->h)
		return -EINVAL;

	/*
	 * The sibling may be released concurrently (nvmap_dmabuf_release clears
	 * the pointer under h->lock), so grab a ref under h->lock. Drop h->lock
	 * before taking resv to keep the resv -> h->lock order.
	 */
	mutex_lock(&r->h->lock);
	r->other = info->is_ro ? r->h->dmabuf : r->h->dmabuf_ro;
	if (r->other) {
#if defined(NV_GET_FILE_RCU_HAS_DOUBLE_PTR_FILE_ARG) /* Linux 6.7 */
		if (!get_file_rcu(&r->other->file))
#else
		if (!get_file_rcu(r->other->file))
#endif
			r->other = NULL;	/* being released, treat as absent */
	}
	mutex_unlock(&r->h->lock);

	r->count = 0;
	r->objs[r->count++] = dmabuf->resv;
	if (r->other)
		r->objs[r->count++] = r->other->resv;

	err = nvmap_swap_lock_reservations(r->objs, r->count, &r->ctx);
	if (err) {
		if (r->other)
			dma_buf_put(r->other);
		nvmap_handle_put(r->h);
		return err;
	}
	return 0;
}

static void nvmap_swap_unlock(struct nvmap_swap_resv *r)
{
	nvmap_swap_release_reservations(r->objs, r->count, &r->ctx);
	if (r->other)
		dma_buf_put(r->other);
	nvmap_handle_put(r->h);
}

/*
 * Phase 1 of swap-out: if the handle is swappable, ask every dynamic
 * importer to let go of it via move_notify. The importer (nvgpu) only marks
 * its mapping in the callback and tears it down afterwards, outside resv.
 */
int nvmap_swap_dynamic_prepare(struct dma_buf *dmabuf)
{
	struct nvmap_swap_resv r;
	int err;

	err = nvmap_swap_lock(&r, dmabuf);
	if (err)
		return err;

	mutex_lock(&r.h->lock);
	err = nvmap_swap_check_handle(r.h);
	mutex_unlock(&r.h->lock);
	if (err)
		goto unlock;

	dma_buf_move_notify(r.dmabuf);
	if (r.other)
		dma_buf_move_notify(r.other);

	pr_debug("h=0x%p size=%zu: move_notify sent to %d dma_buf(s)\n",
		 r.h, r.h->size, r.count);

unlock:
	nvmap_swap_unlock(&r);
	return err;
}
EXPORT_SYMBOL(nvmap_swap_dynamic_prepare);

/*
 * Copy all pages of @h into a new shmem file (same approach as
 * ttm_tt_swapout()). Does not modify @h, so on failure dropping the file is
 * a complete rollback. Peak memory is 2x the handle size during the copy.
 */
static struct file *nvmap_swap_to_shmem(struct nvmap_handle *h)
{
	struct address_space *swap_space;
	struct file *swap_storage;
	struct page *from_page;
	struct page *to_shmem;
	pgoff_t nr_page = h->size >> PAGE_SHIFT;
	gfp_t gfp_mask = __GFP_RETRY_MAYFAIL;
	pgoff_t i;

	swap_storage = shmem_file_setup("nvmap swap", h->size, 0);
	if (IS_ERR(swap_storage)) {
		pr_err("Failed allocating swap storage\n");
		return swap_storage;
	}
	swap_space = swap_storage->f_mapping;
	gfp_mask |= mapping_gfp_mask(swap_space);
	for (i = 0; i < nr_page; ++i) {
		/* nvmap keeps a dirty flag in the low bits of the page pointer. */
		from_page = nvmap_to_page(h->pgalloc.pages[i]);
		if (WARN_ON_ONCE(from_page == NULL)) {
			fput(swap_storage);
			return ERR_PTR(-EINVAL);
		}

		to_shmem = shmem_read_mapping_page_gfp(swap_space, i, gfp_mask);
		if (IS_ERR(to_shmem)) {
			fput(swap_storage);
			return ERR_CAST(to_shmem);
		}
		/* The GPU wrote the data; drop stale CPU cache lines before reading. */
		inner_cache_maint(NVMAP_CACHE_OP_INV, page_address(from_page), PAGE_SIZE);
		copy_highpage(to_shmem, from_page);
		set_page_dirty(to_shmem);
		mark_page_accessed(to_shmem);
		put_page(to_shmem);
	}
	return swap_storage;
}

/*
 * Only handles that passed nvmap_swap_check_handle() get here, so the pages
 * are always nvmap-owned (!from_va, !is_subhandle, !hugetlbfs) and are freed
 * straight back to the buddy allocator, bypassing the nvmap page pool
 * (pool pages would not show up in MemAvailable).
 * Does not touch h->pgalloc.pages; the caller clears it.
 */
static void nvmap_swap_alloc_free(struct nvmap_handle *h)
{
	struct page **pages = h->pgalloc.pages;
	pgoff_t nr_page = h->size >> PAGE_SHIFT;
	pgoff_t i;

	for (i = 0; i < nr_page; i++)
		pages[i] = nvmap_to_page(pages[i]);

	/* Freed pages may be handed to anyone; don't leak the old contents. */
	for (i = 0; i < nr_page; i++)
		clear_highpage(pages[i]);
	nvmap_clean_cache(pages, nr_page);

	for (i = 0; i < nr_page; i++)
		__free_page(pages[i]);

	nvmap_altfree(pages, nr_page * sizeof(*pages));
}

/*
 * Best-effort: push the shmem pages to swap now instead of waiting for
 * memory pressure (same idea as i915's __shmem_writeback()). for_reclaim
 * is required for shmem_writepage() to hand pages to swap.
 *
 * Written pages stay in the swap cache as clean pages until reclaimed;
 * MemAvailable does not count them, but reclaiming them needs no I/O.
 * system_heap_free_mem() adds the swap cache back for that reason.
 */
static void nvmap_swap_writeback(struct file *file)
{
	struct address_space *mapping = file->f_mapping;
	struct writeback_control wbc = {
		.sync_mode = WB_SYNC_NONE,
		.nr_to_write = SWAP_CLUSTER_MAX,
		.range_start = 0,
		.range_end = LLONG_MAX,
		.for_reclaim = 1,
	};
	pgoff_t nr_page = i_size_read(file_inode(file)) >> PAGE_SHIFT;
	pgoff_t i, submitted = 0;

	for (i = 0; i < nr_page; i++) {
		struct page *page;
		int ret;

		page = find_lock_page(mapping, i);
		if (!page)
			continue;	/* already reclaimed into swap */

		if (!page_mapped(page) && clear_page_dirty_for_io(page)) {
			SetPageReclaim(page);
			ret = mapping->a_ops->writepage(page, &wbc);
			if (!PageWriteback(page))
				ClearPageReclaim(page);
			/* 0: page was unlocked by writepage; otherwise still locked */
			if (!ret) {
				submitted++;
				goto put;
			}
		}
		unlock_page(page);
put:
		put_page(page);
		cond_resched();
	}

	pr_debug("submitted %lu/%lu pages for swap writeback\n",
		 (unsigned long)submitted, (unsigned long)nr_page);
}

/*
 * Phase 2 of swap-out, called after the importers have released their
 * mappings. Everything is re-checked under the locks because the state seen
 * by prepare may be stale.
 *
 * h->pin counts live device mappings (both dma_bufs); it must be 0 or the
 * GPU could still access the pages. The sgt stash is emptied so no IOMMU
 * mapping to the old pages survives.
 *
 * RSS is intentionally left unchanged: nvmap accounts it per handle_ref,
 * and there is no back-pointer from a handle to all of its refs.
 *
 * On error the handle is left intact (pages in place); the importer should
 * treat the buffer as not swapped and simply remap it on thaw.
 */
int nvmap_swap_dynamic_finish(struct dma_buf *dma_buf)
{
	struct nvmap_swap_resv r;
	struct file *file;
	struct file *wb_file = NULL;
	int err;

	err = nvmap_swap_lock(&r, dma_buf);
	if (err)
		return err;

	mutex_lock(&r.h->lock);
	err = nvmap_swap_check_handle(r.h);
	if (err)
		goto unlock;

	if (atomic_read(&r.h->pin) != 0) {
		err = -EBUSY;
		goto unlock;
	}

	err = nvmap_dmabuf_empty_sgt_stash(dma_buf);
	if (err)
		goto unlock;
	if (r.other) {
		err = nvmap_dmabuf_empty_sgt_stash(r.other);
		if (err)
			goto unlock;
	}

	file = nvmap_swap_to_shmem(r.h);
	if (IS_ERR(file)) {
		err = PTR_ERR(file);
		goto unlock;
	}

	nvmap_swap_alloc_free(r.h);

	/* Still under h->lock, so other paths see these three fields consistently. */
	r.h->pgalloc.pages = NULL;
	r.h->shmem = file;
	r.h->swapped_out = true;

	pr_debug("h=0x%p size=%zu: swapped out to shmem\n", r.h, r.h->size);

	/* Keep the file alive for writeback after unlock (swap-in may fput it). */
	wb_file = get_file(file);

unlock:
	mutex_unlock(&r.h->lock);
	nvmap_swap_unlock(&r);

	/* Write back outside the locks so nobody is blocked on disk I/O. */
	if (wb_file) {
		nvmap_swap_writeback(wb_file);
		fput(wb_file);
	}
	return err;
}
EXPORT_SYMBOL(nvmap_swap_dynamic_finish);

/*
 * Bring a swapped-out handle back into freshly allocated pages.
 *
 * Caller holds h->lock. Idempotent: returns 0 if @h is not swapped out.
 * On failure the handle stays fully swapped out so the caller can retry.
 *
 * Uses __GFP_RETRY_MAYFAIL instead of GFP_NVMAP (__GFP_NORETRY): thaw usually
 * runs under memory pressure and should reclaim, but fail rather than OOM.
 */
int nvmap_swap_from_shmem(struct nvmap_handle *h)
{
	struct page **pages;
	struct address_space *swap_space;
	struct file *swap_storage;
	struct page *from_shmem;
	struct page *to_page;
	pgoff_t nr_page = h->size >> PAGE_SHIFT;
	size_t len = nr_page * sizeof(*pages);
	gfp_t gfp_mask = __GFP_RETRY_MAYFAIL;
	pgoff_t i, j;
	int err = 0;

	lockdep_assert_held(&h->lock);
	if (!h->swapped_out)
		return 0;

	if (WARN_ON_ONCE(!h->shmem))
		return -EINVAL;

	swap_storage = h->shmem;
	swap_space = swap_storage->f_mapping;
	gfp_mask |= mapping_gfp_mask(swap_space);
	pages = nvmap_altalloc(len);
	if (!pages)
		return -ENOMEM;

	for (i = 0; i < nr_page; i++) {
		to_page = alloc_page(GFP_HIGHUSER | __GFP_RETRY_MAYFAIL);
		if (!to_page) {
			err = -ENOMEM;
			goto rollback;
		}
		pages[i] = to_page;
		/* Reads the page back from swap if it was written out. */
		from_shmem = shmem_read_mapping_page_gfp(swap_space, i, gfp_mask);
		if (IS_ERR(from_shmem)) {
			i++;
			err = PTR_ERR(from_shmem);
			goto rollback;
		}
		copy_highpage(to_page, from_shmem);
		put_page(from_shmem);
		cond_resched();
	}
	/* The GPU reads DRAM directly; flush the copies out of the CPU cache. */
	nvmap_clean_cache(pages, nr_page);

	h->pgalloc.pages = pages;
	atomic_set(&h->pgalloc.ndirty, 0);
	h->swapped_out = false;
	fput(h->shmem);
	h->shmem = NULL;
	return 0;

rollback:
	for (j = i; j > 0; j--)
		__free_page(pages[j-1]);
	nvmap_altfree(pages, len);
	return err;
}
