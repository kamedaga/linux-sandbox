// SPDX-License-Identifier: GPL-2.0-only
/* Diagnostic build only. Track the hosted DRM caller across voluntary waits. */
#include <linux/ktime.h>
#include <linux/sched.h>
#include <linux/completion.h>
#include <linux/module.h>
#include "diagnostic.h"
#include "drm_file.h"

int kobox_profile_original_cursor(struct kobox_linux_drm_file *,
                                 const struct kobox_linux_drm_cursor *);
void __real_schedule(void);
long __real_schedule_timeout(long timeout);
void __wrap_schedule(void);
long __wrap_schedule_timeout(long timeout);

static struct task_struct *cursor_caller;
static u64 sleeps, timeouts;
static unsigned long timeout_site;

void __wrap_schedule(void)
{
	if (READ_ONCE(cursor_caller) && READ_ONCE(cursor_caller) == current) {
		u64 start = ktime_get_ns();
		__real_schedule();
		sleeps += ktime_get_ns() - start;
	} else {
		__real_schedule();
	}
}

int __real_wait_for_completion_interruptible(struct completion *c);
int __wrap_wait_for_completion_interruptible(struct completion *c);
int __wrap_wait_for_completion_interruptible(struct completion *c)
{
	static unsigned int printed;
	if (READ_ONCE(cursor_caller) && READ_ONCE(cursor_caller) == current) {
		u64 start = ktime_get_ns();
		int result = __real_wait_for_completion_interruptible(c);
		u64 elapsed = ktime_get_ns() - start;
		if (elapsed > 2000000 && printed < 16) {
			unsigned long ip = (unsigned long)__builtin_return_address(0);
			struct module *mod;
			char name[MODULE_NAME_LEN] = "core";
			unsigned long offset = ip;
			preempt_disable();
			mod = __module_text_address(ip);
			if (mod) {
				strscpy(name, mod->name, sizeof(name));
				offset -= (unsigned long)mod->mem[MOD_TEXT].base;
			}
			preempt_enable();
			printed++;
			kobox_linux_boot_diagnostic("kobox-drm: cursor-completion %s+%lx us=%llu\n",
				name, offset, elapsed / 1000);
		}
		return result;
	}
	return __real_wait_for_completion_interruptible(c);
}
long __wrap_schedule_timeout(long timeout)
{
	if (READ_ONCE(cursor_caller) && READ_ONCE(cursor_caller) == current) {
		u64 start = ktime_get_ns();
		long left = __real_schedule_timeout(timeout);
		u64 elapsed = ktime_get_ns() - start;
		timeouts += elapsed;

		timeout_site = (unsigned long)__builtin_return_address(0);
		return left;
	}
	return __real_schedule_timeout(timeout);
}

int kobox_linux_drm_cursor(struct kobox_linux_drm_file *file,
			   const struct kobox_linux_drm_cursor *cursor)
{
	static u64 elapsed, maximum, switches, count;
	unsigned long before = current->nvcsw;
	u64 start = ktime_get_ns();
	int result;
	/* DRM dispatch is serialized by the hosted service owner. */
	WRITE_ONCE(cursor_caller, cursor && cursor->flags == 2 ? current : NULL);
	result = kobox_profile_original_cursor(file, cursor);
	WRITE_ONCE(cursor_caller, NULL);
	u64 delta = ktime_get_ns() - start;
	elapsed += delta;
	if (delta > maximum)
		maximum = delta;
	switches += current->nvcsw - before;
	if (++count == 128) {
		kobox_linux_boot_diagnostic("kobox-drm: cursor128 us=%llu max=%llu schedule=%llu timeout=%llu switches=%llu site=%lx\n",
			elapsed / 1000, maximum / 1000, sleeps / 1000,
			timeouts / 1000, switches, timeout_site);
		elapsed = maximum = sleeps = timeouts = switches = count = 0;
	}
	return result;
}
