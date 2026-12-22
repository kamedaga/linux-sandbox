/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once
#include <linux/refcount.h>
#include "fs_layout.h"

struct fs_view {
	struct nsproxy *ns;
	struct vfsmount *root;
	refcount_t users;
};

struct fs_view *fs_view_create(struct fs_view *parent, struct vfsmount *root,
			       const struct fs_layout *layout, const struct cred *cred);
void fs_view_put(struct fs_view *view);
