// SPDX-License-Identifier: GPL-2.0-only
/*
 * debugfs interface to freeze / release / evict / thaw a process's GPU VM.
 *
 * Directory: /sys/kernel/debug/17000000.gpu/swap/
 *   freeze    write a pid: freeze its VM
 *   release   write a pid: release its large mappings, pages stay in place
 *   evict     write a pid: nvmap prepare -> release -> swap pages out to
 *             shmem (the VM must be frozen first)
 *   thaw      write a pid: rebuild the mappings (nvmap swaps in on demand)
 *             and unfreeze
 *   min_size  minimum mapping size in bytes to release, default 16 MiB
 *   status    per-VM state
 *
 * Example: echo 5755 | sudo tee /sys/kernel/debug/17000000.gpu/swap/freeze
 */

#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/kernel.h>
#include <linux/fs.h>

#include <nvgpu/gk20a.h>
#include <nvgpu/vm.h>
#include <nvgpu/channel.h>
#include <nvgpu/lock.h>
#include <nvgpu/nvgpu_init.h>

#include "os_linux.h"
#include "vm_swap.h"
#include "debug_swap.h"

static u64 swap_min_size = NVGPU_VM_SWAP_DEFAULT_MIN_SIZE;

/*
 * Common write handler: parse a pid, look up its VM, keep the GPU powered
 * (freeze/thaw/evict touch registers and flush the TLB) and run @op.
 */
static ssize_t swap_write_common(struct file *file, const char __user *ubuf,
		size_t count, int (*op)(struct vm_gk20a *vm))
{
	struct gk20a *g = file->private_data;
	struct vm_gk20a *vm;
	int pid;
	int ret;

	ret = kstrtoint_from_user(ubuf, count, 10, &pid);
	if (ret < 0)
		return ret;

	vm = nvgpu_vm_swap_find_vm_by_tgid(g, pid);
	if (vm == NULL)
		return -ESRCH;

	ret = gk20a_busy(g);
	if (ret != 0) {
		nvgpu_vm_put(vm);
		return ret;
	}

	ret = op(vm);

	gk20a_idle(g);
	nvgpu_vm_put(vm);

	nvgpu_info(g, "swap: pid %d ret %d", pid, ret);

	return ret < 0 ? ret : (ssize_t)count;
}

static int swap_release_op(struct vm_gk20a *vm)
{
	return nvgpu_vm_swap_release(vm, swap_min_size);
}

static int swap_evict_op(struct vm_gk20a *vm)
{
	return nvgpu_vm_swap_evict(vm, swap_min_size);
}

static ssize_t swap_freeze_write(struct file *file, const char __user *ubuf,
		size_t count, loff_t *ppos)
{
	return swap_write_common(file, ubuf, count, nvgpu_vm_swap_freeze);
}

static ssize_t swap_release_write(struct file *file, const char __user *ubuf,
		size_t count, loff_t *ppos)
{
	return swap_write_common(file, ubuf, count, swap_release_op);
}

static ssize_t swap_evict_write(struct file *file, const char __user *ubuf,
		size_t count, loff_t *ppos)
{
	return swap_write_common(file, ubuf, count, swap_evict_op);
}

static ssize_t swap_thaw_write(struct file *file, const char __user *ubuf,
		size_t count, loff_t *ppos)
{
	return swap_write_common(file, ubuf, count, nvgpu_vm_swap_thaw);
}

static const struct file_operations swap_freeze_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = swap_freeze_write,
	.llseek = noop_llseek,
};

static const struct file_operations swap_release_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = swap_release_write,
	.llseek = noop_llseek,
};

static const struct file_operations swap_evict_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = swap_evict_write,
	.llseek = noop_llseek,
};

static const struct file_operations swap_thaw_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = swap_thaw_write,
	.llseek = noop_llseek,
};

/*
 * One line per VM that has channels (a VM shared by several channels is
 * printed once). Channel references keep the VMs alive while we look.
 */
#define SWAP_STATUS_MAX_VMS	32U

static int swap_status_show(struct seq_file *s, void *unused)
{
	struct gk20a *g = s->private;
	struct vm_gk20a *seen[SWAP_STATUS_MAX_VMS];
	u32 num_seen = 0;
	u32 chid, i;

	for (chid = 0; chid < g->fifo.num_channels; chid++) {
		struct nvgpu_channel *ch = nvgpu_channel_from_id(g, chid);
		struct vm_gk20a *vm;
		bool frozen;
		u32 num_tsgs, num_bufs;
		u64 revoked;

		if (ch == NULL)
			continue;

		vm = ch->vm;
		if (vm == NULL) {
			nvgpu_channel_put(ch);
			continue;
		}

		for (i = 0; i < num_seen; i++) {
			if (seen[i] == vm)
				break;
		}
		if (i < num_seen) {
			nvgpu_channel_put(ch);
			continue;
		}
		if (num_seen == SWAP_STATUS_MAX_VMS) {
			seq_puts(s, "(more VMs omitted)\n");
			nvgpu_channel_put(ch);
			break;
		}
		seen[num_seen++] = vm;

		nvgpu_mutex_acquire(&vm->swap_lock);
		frozen = vm->swap_frozen;
		num_tsgs = vm->swap_num_tsgs;
		revoked = vm->swap_revoked_bytes;
		num_bufs = vm->num_user_mapped_buffers;
		nvgpu_mutex_release(&vm->swap_lock);

		seq_printf(s, "tgid %d vm %s frozen %d tsgs %u revoked %llu MiB mapped_bufs %u\n",
			   ch->tgid, vm->name, frozen, num_tsgs,
			   revoked >> 20, num_bufs);

		nvgpu_channel_put(ch);
	}

	if (num_seen == 0)
		seq_puts(s, "no VMs with channels\n");

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(swap_status);

void nvgpu_swap_debugfs_init(struct gk20a *g)
{
	struct nvgpu_os_linux *l = nvgpu_os_linux_from_gk20a(g);
	struct dentry *swap_root;

	swap_root = debugfs_create_dir("swap", l->debugfs);
	if (IS_ERR_OR_NULL(swap_root))
		return;

	debugfs_create_file("freeze", 0200, swap_root, g, &swap_freeze_fops);
	debugfs_create_file("release", 0200, swap_root, g, &swap_release_fops);
	debugfs_create_file("evict", 0200, swap_root, g, &swap_evict_fops);
	debugfs_create_file("thaw", 0200, swap_root, g, &swap_thaw_fops);
	debugfs_create_file("status", 0400, swap_root, g, &swap_status_fops);
	debugfs_create_u64("min_size", 0600, swap_root, &swap_min_size);
}
