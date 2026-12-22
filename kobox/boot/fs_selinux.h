/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once

#include <linux/cred.h>

#include "fs_exec_attributes.h"
struct inode;
#ifdef CONFIG_SECURITY_SELINUX
struct file;
ssize_t kobox_selinux_io(struct file *file, void *buffer, size_t count,
			   loff_t *position, bool write, bool admin);
int kobox_selinux_start(void);
int kobox_selinux_subject(struct cred *cred, const char *context,
			  const char *create_context);
int kobox_exec_domain(struct inode *, const struct fs_exec_request *,
                      struct fs_exec_attributes *);
#else
static inline int kobox_exec_domain(struct inode *inode, const struct fs_exec_request *req,
                                    struct fs_exec_attributes *out)
{
    return req->target[0] ? -EOPNOTSUPP : 0;
}
static inline int kobox_selinux_start(void)
{
	return 0;
}

static inline int kobox_selinux_subject(struct cred *cred, const char *context,
				       const char *create_context)
{
	return context || create_context ? -EOPNOTSUPP : 0;
}
#endif
