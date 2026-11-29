// SPDX-License-Identifier: GPL-2.0-only
/* Keep the WC lease on a retired display command buffer across page flips. */
#include <linux/mutex.h>
#include "display/intel_de.h"
#include "display/intel_display_driver.h"
#include "display/intel_display_types.h"
#include "display/intel_dsb.h"
#include "display/intel_dsb_buffer.h"
#include "display/intel_dsb_regs.h"

extern typeof(intel_dsb_prepare) __real_intel_dsb_prepare;
extern typeof(intel_dsb_wait) __real_intel_dsb_wait;
extern typeof(intel_dsb_buffer_create) __real_intel_dsb_buffer_create;
extern typeof(intel_dsb_buffer_cleanup) __real_intel_dsb_buffer_cleanup;
extern typeof(intel_display_driver_remove) __real_intel_display_driver_remove;
extern typeof(intel_display_driver_suspend) __real_intel_display_driver_suspend;

struct cached_dsb {
	struct intel_crtc *crtc;
	struct intel_dsb_buffer idle;
	struct intel_dsb_buffer *borrower;
	struct intel_dsb *engine_job;
	bool retired;
};

/* Each sandbox owns one PCI device. Two slots permit overlapping commits.
 * Extra live buffers follow the original allocation and release path. */
static DEFINE_MUTEX(pool_lock);
static struct cached_dsb pool[2];

bool __wrap_intel_dsb_buffer_create(struct intel_crtc *crtc,
				    struct intel_dsb_buffer *buf, size_t bytes)
{
	struct cached_dsb *slot;
	unsigned int i;

	if (bytes != 8192)
		return __real_intel_dsb_buffer_create(crtc, buf, bytes);

	mutex_lock(&pool_lock);
	for (i = 0; i < ARRAY_SIZE(pool); i++) {
		slot = &pool[i];
		if (slot->crtc == crtc && slot->idle.vma) {
			*buf = slot->idle;
			slot->idle = (struct intel_dsb_buffer){};
			slot->borrower = buf;
			mutex_unlock(&pool_lock);
			memset(buf->cmd_buf, 0, bytes);
			return true;
		}
	}
	mutex_unlock(&pool_lock);
	if (!__real_intel_dsb_buffer_create(crtc, buf, bytes))
		return false;

	mutex_lock(&pool_lock);
	for (i = 0; i < ARRAY_SIZE(pool); i++)
		if (!pool[i].crtc) {
			pool[i].crtc = crtc;
			pool[i].borrower = buf;
			break;
		}
	mutex_unlock(&pool_lock);
	return true;
}

struct intel_dsb *__wrap_intel_dsb_prepare(struct intel_atomic_state *state,
		struct intel_crtc *crtc, enum intel_dsb_id id, unsigned int cmds)
{
	struct intel_dsb *job = __real_intel_dsb_prepare(state, crtc, id, cmds);
	unsigned int i;

	if (!job || id != INTEL_DSB_0 || cmds != 1024)
		return job;

	mutex_lock(&pool_lock);
	for (i = 0; i < ARRAY_SIZE(pool); i++) {
		struct cached_dsb *slot = &pool[i];
		if (slot->crtc == crtc && slot->borrower &&
		    intel_dsb_buffer_ggtt_offset(slot->borrower) == intel_dsb_head(job)) {
			slot->engine_job = job;
			break;
		}
	}
	mutex_unlock(&pool_lock);
	return job;
}

void __wrap_intel_dsb_wait(struct intel_dsb *job)
{
	unsigned int i;

	mutex_lock(&pool_lock);
	for (i = 0; i < ARRAY_SIZE(pool); i++) {
		struct cached_dsb *slot = &pool[i];
		if (job == slot->engine_job) {
			struct intel_crtc *crtc = slot->crtc;
			/* The original wait also handles a busy/timeout by halting
			 * the engine. Only retain buffers already known idle. */
			slot->retired = !(intel_de_read_fw(to_intel_display(crtc->base.dev),
				DSB_CTRL(crtc->pipe, INTEL_DSB_0)) & DSB_STATUS_BUSY);
			break;
		}
	}
	mutex_unlock(&pool_lock);
	__real_intel_dsb_wait(job);
}

void __wrap_intel_dsb_buffer_cleanup(struct intel_dsb_buffer *buf)
{
	unsigned int i;

	mutex_lock(&pool_lock);
	for (i = 0; i < ARRAY_SIZE(pool); i++) {
		struct cached_dsb *slot = &pool[i];
		if (slot->borrower != buf)
			continue;
		if (slot->retired) {
			slot->idle = *buf;
			*buf = (struct intel_dsb_buffer){};
			slot->engine_job = NULL;
			slot->borrower = NULL;
			slot->retired = false;
			mutex_unlock(&pool_lock);
			return;
		}
		*slot = (struct cached_dsb){};
		break;
	}
	mutex_unlock(&pool_lock);
	__real_intel_dsb_buffer_cleanup(buf);
}

static void drain_display(struct intel_display *display)
{
	struct intel_dsb_buffer idle[ARRAY_SIZE(pool)] = {};
	unsigned int i;

	mutex_lock(&pool_lock);
	for (i = 0; i < ARRAY_SIZE(pool); i++) {
		struct cached_dsb *slot = &pool[i];
		if (!slot->crtc || to_intel_display(slot->crtc->base.dev) != display)
			continue;
		idle[i] = slot->idle;
		/* A borrower still owns its VMA and will release it normally. */
		*slot = (struct cached_dsb){};
	}
	mutex_unlock(&pool_lock);
	for (i = 0; i < ARRAY_SIZE(idle); i++)
		if (idle[i].vma)
			__real_intel_dsb_buffer_cleanup(&idle[i]);
}

void __wrap_intel_display_driver_remove(struct intel_display *display)
{
	__real_intel_display_driver_remove(display);
	drain_display(display);
}

int __wrap_intel_display_driver_suspend(struct intel_display *display)
{
	int result = __real_intel_display_driver_suspend(display);
	drain_display(display);
	return result;
}
