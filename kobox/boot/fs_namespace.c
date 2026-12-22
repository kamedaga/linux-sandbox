// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cred.h>
#include <linux/fs_struct.h>
#include <linux/namei.h>
#include <linux/nsproxy.h>
#include <linux/slab.h>
#include <linux/mount.h>
#include <uapi/linux/mount.h>
#include "../../fs/internal.h"
#include "../../fs/mount.h"
#include "fs_namespace.h"

void fs_view_put(struct fs_view *view)
{
	if (view && refcount_dec_and_test(&view->users)) {
		mntput(view->root);
		put_nsproxy(view->ns);
		kfree(view);
	}
}

static void select_root(const struct path *path)
{
	set_fs_root(current->fs, path);
	set_fs_pwd(current->fs, path);
}

/* マウント先の別名や、設定した順番で参照先が変わる相対指定を許さない。 */
static bool valid_path(const char *path)
{
	const char *part;

	if (!memchr(path, 0, FS_NAME) || path[0] != '/')
		return false;
	if (!path[1])
		return true;
	for (part = path + 1; ; ) {
		size_t len = strcspn(part, "/");

		if (!len || (len == 1 && *part == '.') || (len == 2 && !memcmp(part, "..", 2)))
			return false;
		if (!part[len])
			return true;
		part += len + 1;
	}
}

static int mkdir_one(const char *name)
{
	struct path parent;
	struct dentry *entry, *created;
	int rc;

	entry = start_creating_path(AT_FDCWD, name, &parent, 0);
	if (IS_ERR(entry))
		return PTR_ERR(entry);
	created = vfs_mkdir(mnt_idmap(parent.mnt), d_inode(parent.dentry), entry, 0755);
	rc = PTR_ERR_OR_ZERO(created);
	end_creating_path(&parent, created);
	return rc;
}

static int mount_tmp(const struct path *at, unsigned int mib, unsigned int mode)
{
	char *data = (char *)get_zeroed_page(GFP_KERNEL);
	int rc;

	if (!data)
		return -ENOMEM;
	scnprintf(data, PAGE_SIZE, "mode=%o,size=%uM", mode, mib ?: 16);
	rc = path_mount(NULL, at, "tmpfs", MS_NOSUID | MS_NODEV, data);
	free_page((unsigned long)data);
	return rc;
}

/* 複製した非公開ツリーに対してのみ実行する。サブマウントにも同じ制限を付ける。 */
static int protect_tree(const struct path *path)
{
	struct mount *mnt = real_mount(path->mnt);
	struct mount *child;
	int rc;

	rc = path_mount(NULL, path, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL);
	if (rc)
		return rc;
	list_for_each_entry(child, &mnt->mnt_mounts, mnt_child) {
		struct path sub = { .mnt = &child->mnt, .dentry = child->mnt.mnt_root };

		rc = protect_tree(&sub);
		if (rc)
			return rc;
	}
	return 0;
}

/* 作業ディレクトリは公開ルートの外。オプション文字列には利用者のパスを埋め込まない。 */
static int mount_overlay(const struct path *at, const struct path *source,
			 const struct path *stage, const struct fs_mount_rule *rule,
			 unsigned int number)
{
	struct path work, lower;
	char name[32];
	char *options;
	int rc;

	select_root(stage);
	snprintf(name, sizeof(name), "/layer%u", number);
	rc = mkdir_one(name);
	if (rc)
		return rc;
	rc = kern_path(name, LOOKUP_DIRECTORY, &work);
	if (rc)
		return rc;
	rc = mount_tmp(&work, rule->mib, 0700);
	if (rc || !follow_down_one(&work)) {
		rc = rc ?: -EIO;
		goto out;
	}
	select_root(&work);
	rc = mkdir_one("/upper");
	if (!rc) rc = mkdir_one("/work");
	if (!rc) rc = mkdir_one("/lower");
	if (!rc) rc = kern_path("/lower", LOOKUP_DIRECTORY, &lower);
	if (rc)
		goto out;
	select_root(source);
	rc = path_mount(".", &lower, NULL, MS_BIND, NULL);
	path_put(&lower);
	if (rc)
		goto out;
	select_root(&work);
	options = (char *)get_zeroed_page(GFP_KERNEL);
	if (!options) {
		rc = -ENOMEM;
		goto out;
	}
	strcpy(options, "lowerdir=/lower,upperdir=/upper,workdir=/work");
	rc = path_mount("overlay", at, "overlay", MS_NOSUID | MS_NODEV, options);
	free_page((unsigned long)options);
out:
	path_put(&work);
	return rc;
}

/* 委譲元のルート内で、利用者の資格情報を使って一度だけ解決する。
 * 以降は固定したディレクトリを使い、管理者権限で入力パスを引き直さない。 */
static int install(struct path *at, const struct path *source, const struct path *stage,
		   const struct fs_mount_rule *rule, unsigned int number, const struct cred *cred)
{
	const struct cred *saved;
	struct path dir;
	struct mount *child;
	int rc;

	if (rule->kind == FS_TMPFS) {
		rc = mount_tmp(at, rule->mib, number ? 01777 : 0755);
	} else {
		if (!valid_path(rule->source))
			return -EINVAL;
		select_root(source);
		saved = override_creds(cred);
		rc = kern_path(rule->source, LOOKUP_DIRECTORY | LOOKUP_FOLLOW | LOOKUP_NO_MAGICLINKS, &dir);
		if (!rc) {
			rc = inode_permission(mnt_idmap(dir.mnt), d_inode(dir.dentry), MAY_EXEC);
			if (rc)
				path_put(&dir);
		}
		revert_creds(saved);
		if (rc)
			return rc;
		select_root(&dir);
		switch (rule->kind) {
		case FS_BIND:
			rc = path_mount(".", at, NULL, MS_BIND | MS_REC, NULL);
			break;
		case FS_OVERLAY:
			/* lowerdirが下位のマウントで隠れた内容を露出しないようにする。 */
			list_for_each_entry(child, &real_mount(dir.mnt)->mnt_mounts, mnt_child) {
				if (is_subdir(child->mnt_mountpoint, dir.dentry)) {
					rc = -EXDEV;
					break;
				}
			}
			if (!rc)
				rc = mount_overlay(at, &dir, stage, rule, number);
			break;
		default:
			rc = -EINVAL;
		}
		path_put(&dir);
	}
	if (rc)
		return rc;
	if (!follow_down_one(at))
		return -EIO;
	return rule->readonly ? protect_tree(at) : 0;
}

static int populate(struct fs_view *view, const struct fs_layout *layout, const struct cred *cred)
{
	struct path source = current->fs->root, stage, root;
	unsigned int i;
	int rc;

	if (layout->count > FS_MOUNTS)
		return -EINVAL;
	path_get(&source);
	/* 親のマウントを伝播させない。作業用tmpfsは親ツリーの外に配置する。 */
	stage.mnt = &view->ns->mnt_ns->root->mnt;
	stage.dentry = stage.mnt->mnt_root;
	path_get(&stage);
	rc = path_mount(NULL, &stage, NULL, MS_PRIVATE | MS_REC, NULL);
	/* ネスト時は親の作業用マウントも複製される。最上段に新しい
	 * tmpfsを重ね、親が作った /root を再利用しない。 */
	while (!rc && follow_down_one(&stage))
		;
	if (!rc)
		rc = mount_tmp(&stage, 1, 0700);
	if (rc || !follow_down_one(&stage)) {
		rc = rc ?: -EIO;
		goto out;
	}
	select_root(&stage);
	rc = mkdir_one("/root");
	if (!rc) rc = kern_path("/root", LOOKUP_DIRECTORY, &root);
	if (rc)
		goto out;
	rc = install(&root, &source, &stage, &layout->root, 0, cred);
	for (i = 0; !rc && i < layout->count; ++i) {
		const struct fs_mount_rule *rule = &layout->mounts[i];
		struct path at;

		if (!valid_path(rule->target) || !rule->target[1]) {
			rc = -EINVAL;
			break;
		}
		select_root(&root);
		rc = kern_path(rule->target, LOOKUP_DIRECTORY | LOOKUP_NO_SYMLINKS, &at);
		/* 空のルート直下だけ、親のディスクに触れずに公開先を作れる。 */
		if (rc == -ENOENT && layout->root.kind == FS_TMPFS && !strchr(rule->target + 1, '/')) {
			rc = mkdir_one(rule->target);
			if (!rc) rc = kern_path(rule->target, LOOKUP_DIRECTORY, &at);
		}
		if (rc)
			break;
		rc = install(&at, &source, &stage, rule, i + 1, cred);
		path_put(&at);
	}
	if (!rc)
		view->root = mntget(root.mnt);
	path_put(&root);
out:
	path_put(&stage);
	path_put(&source);
	return rc;
}

struct fs_view *fs_view_create(struct fs_view *parent, struct vfsmount *root,
			       const struct fs_layout *layout, const struct cred *cred)
{
	struct nsproxy *saved = current->nsproxy;
	struct fs_struct *old = current->fs, *fs;
	struct fs_view *view;
	struct path base;
	int rc;

	view = kzalloc(sizeof(*view), GFP_KERNEL);
	if (!view)
		return ERR_PTR(-ENOMEM);
	refcount_set(&view->users, 1);
	fs = copy_fs_struct(old ?: init_task.fs);
	if (!fs) {
		kfree(view);
		return ERR_PTR(-ENOMEM);
	}
	base.mnt = parent ? parent->root : root;
	base.dentry = base.mnt->mnt_root;
	set_fs_root(fs, &base);
	set_fs_pwd(fs, &base);
	get_nsproxy(saved);
	if (parent) {
		get_nsproxy(parent->ns);
		switch_task_namespaces(current, parent->ns);
	}
	rc = unshare_nsproxy_namespaces(CLONE_NEWNS, &view->ns, NULL, fs);
	if (!rc) {
		get_nsproxy(view->ns);
		switch_task_namespaces(current, view->ns);
		task_lock(current);
		current->fs = fs;
		task_unlock(current);
		rc = populate(view, layout, cred);
		task_lock(current);
		current->fs = old;
		task_unlock(current);
		if (rc)
			put_nsproxy(view->ns);
	}
	switch_task_namespaces(current, saved);
	free_fs_struct(fs);
	if (rc) {
		kfree(view);
		return ERR_PTR(rc);
	}
	return view;
}
