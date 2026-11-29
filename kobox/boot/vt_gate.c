// SPDX-License-Identifier: GPL-2.0-only
/* Exercise the upstream VT state machine, without inventing a tty alias. */
#include <linux/console.h>
#include <linux/errno.h>
#include <linux/printk.h>

#ifdef CONFIG_VT
#include <linux/kdev_t.h>
#include <linux/tty.h>
#include <linux/vt_kern.h>
#include <linux/pid.h>
#include "vt_service.h"

int kobox_linux_vt_verify(void)
{
	struct vc_data *allocated = NULL;
	unsigned int initial, target;
	int result;

	console_lock();
	initial = fg_console;
	target = 1;
	if (initial != 0 || !vc_cons_allocated(initial) || vc_cons_allocated(target) ||
	    vc_cons[initial].d->vc_mode != KD_TEXT ||
	    vc_cons[initial].d->vt_mode.mode != VT_AUTO) {
		result = -EBUSY;
		goto unlock;
	}
	result = vc_allocate(target);
	if (result)
		goto unlock;
	allocated = vc_cons[target].d;
	/* A graphics-mode AUTO console must retain ownership of the display. */
	vc_cons[initial].d->vc_mode = KD_GRAPHICS;
	change_console(allocated);
	if (fg_console != initial) {
		result = -EINVAL;
		goto restore;
	}
	vc_cons[initial].d->vc_mode = KD_TEXT;
	change_console(allocated);
	if (fg_console != target) {
		result = -EINVAL;
		goto restore;
	}
	change_console(vc_cons[initial].d);
	result = fg_console == initial ? 0 : -EINVAL;
restore:
	vc_cons[initial].d->vc_mode = KD_TEXT;
	change_console(vc_cons[initial].d);
	if (fg_console == initial)
		allocated = vc_deallocate(target);
	else
		allocated = NULL;
unlock:
	console_unlock();
	if (allocated)
		tty_port_put(&allocated->port);
	if (result)
		return result;
	/* Open the actual Linux console driver: major 4, not a renamed hvc. */
	struct kobox_vt_request request = {.operation=KOBOX_VT_OPEN,.terminal=initial+1};
	result=kobox_linux_vt_request(&request);
	if (result) return result;
	request.operation=KOBOX_VT_IOCTL;
	request.command=VT_GETSTATE;
	result=kobox_linux_vt_request(&request);
	struct vt_stat state;
	memcpy(&state,request.data,sizeof(state));
	if (!result && state.v_active!=initial+1) result=-EINVAL;
	if (!result) {
		request.command=TCGETS;
		result=kobox_linux_vt_request(&request);
	}
	if (!result) {
		request.command=TIOCGDEV;
		result=kobox_linux_vt_request(&request);
		u32 device;
		memcpy(&device,request.data,sizeof(device));
		if (!result && device!=new_encode_dev(MKDEV(TTY_MAJOR,initial+1))) result=-EINVAL;
	}
    if (!result) {
        request.process=42;
        request.command=KDSETMODE;
        request.argument=KD_GRAPHICS;
        result=kobox_linux_vt_request(&request);
    }
    if (!result) {
        struct vt_mode process={.mode=VT_PROCESS,.relsig=SIGUSR1,.acqsig=SIGUSR2};
        request.command=VT_SETMODE;
        memcpy(request.data,&process,sizeof(process));
        result=kobox_linux_vt_request(&request);
        console_lock();
        if (!result && (vc_cons[initial].d->vt_mode.mode!=VT_PROCESS ||
            pid_nr(vc_cons[initial].d->vt_pid)<=1)) result=-EINVAL;
        console_unlock();
    }
    if (!result) {
        request.process=43; request.command=KDSETMODE; request.argument=KD_TEXT;
        if (kobox_linux_vt_request(&request)!=-EPERM) result=-EINVAL;
        request.process=42;
    }
	request.operation=KOBOX_VT_CLOSE;
	int closed=kobox_linux_vt_request(&request);
	if (!result) result=closed;
    request.operation=KOBOX_VT_RELEASE;
    int released=kobox_linux_vt_request(&request);
    if (!result) result=released;
    console_lock();
    if (!result && (vc_cons[initial].d->vc_mode!=KD_TEXT ||
        vc_cons[initial].d->vt_mode.mode!=VT_AUTO)) result=-EINVAL;
    console_unlock();
    pr_info("kobox-vt: allocation, switch, ioctl, real controller task, isolation and last-file cleanup status=%d\n",
		result);
	return result;
}
#else
int kobox_linux_vt_verify(void)
{
	return -EOPNOTSUPP;
}
#endif
