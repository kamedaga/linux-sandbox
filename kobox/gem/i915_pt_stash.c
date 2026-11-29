// SPDX-License-Identifier: GPL-2.0-only
#include <linux/interrupt.h>
#include <linux/list.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include "gem/i915_gem_object.h"
#include "gt/intel_gtt.h"
#include "gem/i915_gem_ioctls.h"

extern typeof(i915_gem_execbuffer2_ioctl) __real_i915_gem_execbuffer2_ioctl;
extern typeof(i915_vm_map_pt_stash) __real_i915_vm_map_pt_stash;
extern typeof(i915_vm_free_pt_stash) __real_i915_vm_free_pt_stash;
extern typeof(i915_gem_execbuffer2_ioctl) __wrap_i915_gem_execbuffer2_ioctl;
extern typeof(i915_vm_map_pt_stash) __wrap_i915_vm_map_pt_stash;
extern typeof(i915_vm_free_pt_stash) __wrap_i915_vm_free_pt_stash;

/* An unused system-memory paging structure retains a native DMA mapping.
 * Keep a bounded reserve only while its issuing task is validating the same
 * execbuffer. Tables consumed by a bind have left the stash and cannot enter
 * the reserve. Asynchronous work on other tasks uses the regular release. */
/* Bound both DMA-visible memory and directory metadata per active submit. */
#define SPARES_PER_LEVEL 8
struct submit_stash {
	struct list_head link;
	struct task_struct *task;
	struct i915_address_space *vm;
	struct i915_vm_pt_stash spare;
	unsigned int count[2];
	struct i915_vm_pt_stash *mapped;
};

static LIST_HEAD(submissions);
static DEFINE_SPINLOCK(submissions_lock);

static struct submit_stash *current_submit(void)
{
	struct submit_stash *submit;

	if (in_interrupt())
		return NULL;
	spin_lock(&submissions_lock);
	list_for_each_entry(submit, &submissions, link) {
		if (submit->task == current) {
			spin_unlock(&submissions_lock);
			return submit;
		}
	}
	spin_unlock(&submissions_lock);
	return NULL;
}

static void move_head(struct i915_page_table **from, struct i915_page_table **to)
{
	struct i915_page_table *pt = *from;

	*from = pt->stash;
	pt->stash = *to;
	*to = pt;
}

int __wrap_i915_vm_map_pt_stash(struct i915_address_space *vm,
				struct i915_vm_pt_stash *stash)
{
	struct submit_stash *submit = current_submit();
	struct i915_vm_pt_stash unused = {}, prepared = {};
	int level, err;

	if (!submit || vm->alloc_pt_dma != alloc_pt_dma || stash->pt_sz ||
	    (submit->vm && submit->vm != vm))
		return __real_i915_vm_map_pt_stash(vm, stash);

	if (!submit->vm)
		submit->vm = i915_vm_get(vm);
	submit->mapped = NULL;
	for (level = 0; level < ARRAY_SIZE(stash->pt); level++) {
		while (stash->pt[level] && submit->spare.pt[level]) {
			move_head(&stash->pt[level], &unused.pt[level]);
			move_head(&submit->spare.pt[level], &prepared.pt[level]);
			submit->count[level]--;
		}
	}
	__real_i915_vm_free_pt_stash(vm, &unused);
	err = __real_i915_vm_map_pt_stash(vm, stash);
	/* On failure the caller still owns and releases both chains. */
	for (level = 0; level < ARRAY_SIZE(stash->pt); level++)
		while (prepared.pt[level])
			move_head(&prepared.pt[level], &stash->pt[level]);

	if (!err)
		submit->mapped = stash;
	return err;
}

void __wrap_i915_vm_free_pt_stash(struct i915_address_space *vm,
				 struct i915_vm_pt_stash *stash)
{
	struct submit_stash *submit = current_submit();
	int level;

	if (submit && submit->vm == vm && submit->mapped == stash && !stash->pt_sz) {
		submit->mapped = NULL;
		for (level = 0; level < ARRAY_SIZE(stash->pt); level++) {
			while (stash->pt[level] && submit->count[level] < SPARES_PER_LEVEL) {
				struct drm_i915_gem_object *obj = stash->pt[level]->base;

				/* A failed allocation can recycle a work address.
				 * Verify the page itself is a mapped, pinned spare. */
				if (obj->shares_resv_from != vm || obj->base.size != PAGE_SIZE ||
				    !obj->mm.mapping || !i915_gem_object_has_pinned_pages(obj))
					break;
				move_head(&stash->pt[level], &submit->spare.pt[level]);
				submit->count[level]++;
			}
		}
	}
	__real_i915_vm_free_pt_stash(vm, stash);
}

int __wrap_i915_gem_execbuffer2_ioctl(struct drm_device *dev, void *args,
				     struct drm_file *file)
{
	struct submit_stash submit = { .task = current };
	int err;

	spin_lock(&submissions_lock);
	list_add(&submit.link, &submissions);
	spin_unlock(&submissions_lock);
	err = __real_i915_gem_execbuffer2_ioctl(dev, args, file);
	spin_lock(&submissions_lock);
	list_del(&submit.link);
	spin_unlock(&submissions_lock);
	if (submit.vm) {
		__real_i915_vm_free_pt_stash(submit.vm, &submit.spare);
		i915_vm_put(submit.vm);
	}
	return err;
}
