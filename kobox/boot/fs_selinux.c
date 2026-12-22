// SPDX-License-Identifier: GPL-2.0-only
#ifndef KBUILD_MODNAME
#define KBUILD_MODNAME "kobox_selinux"
#endif
#include "fs_selinux.h"

#ifdef CONFIG_SECURITY_SELINUX
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mount.h>
#include <linux/sched/signal.h>
#include <linux/kernel_read_file.h>
#include <linux/namei.h>
#include <linux/xattr.h>
#include <linux/security.h>
#include <linux/vmalloc.h>
#include "../../security/selinux/include/objsec.h"

#define POLICY_DIR "/etc/selinux/kobox/"
#define SERVICE_CONTEXT "system_u:system_r:service_t"
#define WORKLOAD_CONTEXT "system_u:system_r:workload_t"

/* ルートを固定してから、利用端を一つも発行していない間に一度だけ読む。
 * モードの欠落や破損を permissive として扱わない。 */
static int read_enforcement(bool *enabled)
{
	char mode[2];
	void *buf = mode;
	ssize_t size;

	size = kernel_read_file_from_path(POLICY_DIR "enforce", 0, &buf,
					  sizeof(mode), NULL, READING_POLICY);
	if (size < 0)
		return size;
	if (size != 2 || mode[1] != '\n' || (mode[0] != '1' && mode[0] != '0'))
		return -EINVAL;
	*enabled = mode[0] == '1';
	return 0;
}

/* selinuxfs は read_iter/write_iter を実装しない。既存の kobox の
 * uaccess がローカルバッファを扱えるのは Linux のワーカーと起動時だけ。 */
static bool native_buffers_allowed(void)
{
	return !current->mm &&
		((current->flags & PF_KTHREAD) || task_pid_nr(current) == 1);
}

static int install_policy(void)
{
	struct path root;
	struct file *load;
	void *bytes = NULL;
	loff_t pos = 0;
	ssize_t size, written;

	if (!native_buffers_allowed() || !selinux_null.mnt)
		return -ENODEV;

	size = kernel_read_file_from_path(POLICY_DIR "policy", 0, &bytes,
					  INT_MAX, NULL, READING_POLICY);
	if (size < 0)
		return size;

	/* 初回も Linux の load に通す。ポリシーと同時に class/ と
	 * booleans/ の内容が公開され、AVC の世代もここで切り替わる。 */
	root.mnt = selinux_null.mnt;
	root.dentry = root.mnt->mnt_root;
	load = file_open_root(&root, "load", O_WRONLY, 0);
	if (IS_ERR(load)) {
		vfree(bytes);
		return PTR_ERR(load);
	}

	written = vfs_write(load, (const char __user *)bytes, size, &pos);
	fput(load);
	vfree(bytes);
	if (written < 0)
		return written;
	return written == size ? 0 : -EIO;
}

/* ポリシーとモードの更新は検査から書き込みまで直列化する。
 * Linux のハンドラ自身が取得する policy_mutex とは別のロック。 */
static DEFINE_MUTEX(management_lock);

static bool transaction_node(const struct dentry *entry)
{
	const char *name = entry->d_name.name;

	if (!IS_ROOT(entry->d_parent))
		return false;

	return !strcmp(name, "context") || !strcmp(name, "access") ||
	       !strcmp(name, "create") || !strcmp(name, "relabel") ||
	       !strcmp(name, "user") || !strcmp(name, "member") ||
	       !strcmp(name, "validatetrans");
}

static int management_permission(struct file *file, bool admin)
{
	const struct dentry *entry = file->f_path.dentry;
	struct av_decision decision;
	struct extended_perms extended = {};
	u32 requested;

	if (!admin || !IS_ROOT(entry->d_parent))
		return -EPERM;

	if (!strcmp(entry->d_name.name, "load"))
		requested = SECURITY__LOAD_POLICY;
	else if (!strcmp(entry->d_name.name, "enforce"))
		requested = SECURITY__SETENFORCE;
	else
		return -EPERM;

	/* 管理権の委譲には permissive でも明示的な許可が必要。
	 * 操作時の主体で現在のポリシーを引き、以前の許可を使わない。 */
	security_compute_av(current_sid(), SECINITSID_SECURITY,
			    SECCLASS_SECURITY, &decision, &extended);
	if (!(decision.allowed & requested))
		return -EACCES;
	return 0;
}

ssize_t kobox_selinux_io(struct file *file, void *buffer, size_t count,
			   loff_t *position, bool write, bool admin)
{
	ssize_t result;

	if (!native_buffers_allowed())
		return -EOPNOTSUPP;
	if (!write)
		return vfs_read(file, (char __user *)buffer, count, position);
	if (transaction_node(file->f_path.dentry))
		return vfs_write(file, (const char __user *)buffer, count, position);

	mutex_lock(&management_lock);
	result = management_permission(file, admin);
	if (!result)
		result = vfs_write(file, (const char __user *)buffer, count, position);
	mutex_unlock(&management_lock);
	return result;
}

/* 起動設定を一般ファイルの型で公開すると、次回のポリシーを
 * 書き換えられる。名前を付け替えられる親ディレクトリも確認する。 */
static int check_policy_labels(void)
{
	static const struct {
		const char *path;
		const char *context;
	} labels[] = {
		{ "/etc", "system_u:object_r:etc_t" },
		{ "/etc/selinux", "system_u:object_r:policy_t" },
		{ POLICY_DIR, "system_u:object_r:policy_t" },
		{ POLICY_DIR "policy", "system_u:object_r:policy_t" },
		{ POLICY_DIR "enforce", "system_u:object_r:policy_t" },
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(labels); i++) {
		char context[64] = {};
		struct path path;
		ssize_t size;
		int error;

		error = kern_path(labels[i].path, LOOKUP_NO_SYMLINKS, &path);
		if (error)
			return error;
		size = vfs_getxattr(mnt_idmap(path.mnt), path.dentry,
				    XATTR_NAME_SELINUX, context, sizeof(context) - 1);
		path_put(&path);
		if (size < 0)
			return size;
		if (strcmp(context, labels[i].context)) {
			pr_err("SELinux: unexpected label on %s\n", labels[i].path);
			return -EACCES;
		}
	}
	return 0;
}

int kobox_selinux_start(void)
{
	bool enabled;
	int error;
	u32 sid;

	security_cred_getsecid(current_cred(), &sid);
	if (sid != SECINITSID_KERNEL || selinux_initialized())
		return -EINVAL;

	error = read_enforcement(&enabled);
	if (error)
		goto fail;

	enforcing_set(enabled);
	selinux_status_update_setenforce(enabled);
	error = install_policy();
	if (error)
		goto fail;

	error = security_context_str_to_sid(SERVICE_CONTEXT, &sid, GFP_KERNEL);
	if (!error)
		error = security_context_str_to_sid(WORKLOAD_CONTEXT, &sid, GFP_KERNEL);
	if (error)
		goto fail;

	error = check_policy_labels();
	if (error)
		goto fail;

	pr_info("SELinux: storage policy loaded, enforcing=%d\n", enforcing_enabled());
	return 0;
fail:
	pr_err("SELinux: storage policy initialization failed (%d)\n", error);
	return error;
}

int kobox_selinux_subject(struct cred *cred, const char *context,
			  const char *create_context)
{
	struct cred_security_struct *subject;
	u32 create_sid;
	int error;

	if (!selinux_initialized())
		return -EACCES;

	error = set_security_override_from_ctx(cred, context ?: SERVICE_CONTEXT);
	if (error)
		return error;

	/* 起動主体をクライアントに発行しない。監査モードでも同じ。 */
	subject = selinux_cred(cred);
	if (subject->sid == SECINITSID_KERNEL)
		return -EPERM;
	if (!create_context)
		return 0;

	/* 主体の変更時に create_sid が消去されるので、先に主体を確定する。
	 * inode に対する create と filesystem:associate は VFS が検査する。 */
	error = avc_has_perm(subject->sid, subject->sid, SECCLASS_PROCESS,
			     PROCESS__SETFSCREATE, NULL);
	if (error)
		return error;

	error = security_context_str_to_sid(create_context, &create_sid, GFP_KERNEL);
	if (!error)
		subject->create_sid = create_sid;
	return error;
}

/* no_new_privs と nosuid は明示的な許可か、権限が包含される遷移だけを通す。 */
static int restricted_transition(u32 from, u32 to, bool nnp, bool nosuid)
{
	u32 permissions = 0;

	if (from == to || (!nnp && !nosuid))
		return 0;

	if (nnp)
		permissions |= PROCESS2__NNP_TRANSITION;
	if (nosuid)
		permissions |= PROCESS2__NOSUID_TRANSITION;
	if (selinux_policycap_nnp_nosuid_transition() &&
	    !avc_has_perm(from, to, SECCLASS_PROCESS2, permissions, NULL))
		return 0;
	if (!security_bounded_transition(from, to))
		return 0;
	return nnp ? -EPERM : -EACCES;
}

static int check_entrypoint(u32 from, u32 to, u32 file)
{
	int error;

	if (from == to)
		return avc_has_perm(from, file, SECCLASS_FILE, FILE__EXECUTE_NO_TRANS, NULL);

	error = avc_has_perm(from, to, SECCLASS_PROCESS, PROCESS__TRANSITION, NULL);
	if (error)
		return error;
	return avc_has_perm(to, file, SECCLASS_FILE, FILE__ENTRYPOINT, NULL);
}

/* 呼出元の主体は登録済みの cred から、実行対象は固定した inode から得る。
 * 動的リンカを開く操作で次回の exec 指定を再適用しない。 */
static int resolve_domain(u32 from, u32 file, const struct fs_exec_request *request,
			  struct fs_exec_attributes *out)
{
	char *context;
	u32 length, to;
	int error;

	if (request->interpreter)
		return 0;
	if (!memchr(request->target, 0, sizeof(request->target)))
		return -EINVAL;

	if (request->target[0]) {
		error = avc_has_perm(from, from, SECCLASS_PROCESS, PROCESS__SETEXEC, NULL);
		if (error)
			return error;
		error = security_context_str_to_sid(request->target, &to, GFP_KERNEL);
	} else {
		error = security_transition_sid(from, file, SECCLASS_PROCESS, NULL, &to);
	}
	if (error)
		return error;

	error = restricted_transition(from, to, request->no_new_privs, out->nosuid);
	if (error) {
		if (request->target[0])
			return error;
		to = from;
	}

	if (to == SECINITSID_KERNEL)
		return -EPERM;
	error = check_entrypoint(from, to, file);
	if (error)
		return error;

	error = security_sid_to_context(to, &context, &length);
	if (error)
		return error;
	if (strscpy(out->context, context, sizeof(out->context)) < 0)
		error = -EOVERFLOW;
	kfree(context);
	return error;
}

int kobox_exec_domain(struct inode *inode, const struct fs_exec_request *request,
		      struct fs_exec_attributes *out)
{
	int error;

	mutex_lock(&management_lock);
	error = resolve_domain(selinux_cred(current_cred())->sid, selinux_inode(inode)->sid,
			       request, out);
	mutex_unlock(&management_lock);
	return error;
}
#endif
