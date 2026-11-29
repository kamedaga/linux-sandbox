/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KOBOX_BOOT_FS_BACKLIGHT_H
#define KOBOX_BOOT_FS_BACKLIGHT_H
#ifndef __KERNEL__
#include <stdbool.h>
#endif
struct kobox_fs_backlight_ops {
	void *context;
	int (*level)(void *context, unsigned int attr, bool write, unsigned int level);
};
int kobox_linux_fs_backlight_attach(const char *name, const struct kobox_fs_backlight_ops *ops);
void kobox_linux_fs_backlight_detach(void);
#ifdef __KERNEL__
int kobox_fs_backlight_init(void);
void kobox_fs_backlight_exit(void);
#endif
#endif
