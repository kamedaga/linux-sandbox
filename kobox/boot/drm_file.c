// SPDX-License-Identifier: GPL-2.0-only

#include "drm_file.h"
#include "../gem/i915_mapping.h"
#include <linux/module.h>
#include <drm/i915_drm.h>
#include "diagnostic.h"
#include "dma_host.h"
#include "drm_memory_policy.h"
#include "../memory/reporting.h"
#include "drm_time.h"
#include "../task/time_port.h"
#include "../arch/x86_64/host_call.h"

#include <linux/file.h>
#include <linux/fdtable.h>
#include <linux/fs.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/mutex.h>
#include <linux/mm.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/jiffies.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/sync_file.h>
#include <uapi/linux/dma-buf.h>
#include <linux/task_work.h>
#include <linux/timekeeping.h>
#include <linux/vmalloc.h>
#include <linux/unaligned.h>
#include <drm/drm_file.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_gem.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_mode.h>
#include <drm/amdgpu_drm.h>
#include <drm/virtgpu_drm.h>
#include <kobox2/gpu_layout.h>
#include <kobox2/gpu_drm_amdgpu_layout.h>
#include <kobox2/amdgpu_info_bridge.h>
#include <kobox2/amdgpu_info_shape.h>
#include <kobox2/amdgpu_cs_shape.h>
#include <kobox2/i915_bo_shape.h>
#include <kobox2/i915_context_shape.h>
#include <kobox2/i915_exec_shape.h>
#include <asm/ptrace.h>

long __x64_sys_ioctl(const struct pt_regs *regs);

struct kobox_linux_drm_file {
	struct vfsmount *mount;
	struct file *guard;
	struct task_struct *owner;
	struct files_struct *files;
	int fd;
	u64 linux_clock_base, host_clock_base;
#if defined(KOBOX_DRM_EXEC_PROFILE)
	/* Each file has one checked owner; separate counters avoid a lock on the
	 * measured path and distinguish clients without inspecting commands. */
	struct {
		u64 calls, copy_cycles, ioctl_cycles, fence_cycles, errors;
	} exec_profile[2];
#endif
};

static int sample_file_clock(struct kobox_linux_drm_file *file)
{
	const struct kobox_linux_task_host_operations *host = kobox_task_host();
	u64 best = U64_MAX;

	if (!host)
		return -ENODEV;
	for (unsigned int i = 0; i < 3; i++) {
		u64 before, after, linux_now;
		int result = kobox_host_call(host->monotonic_ns(&before));

		if (result)
			return result;
		linux_now = ktime_get_ns();
		result = kobox_host_call(host->monotonic_ns(&after));
		if (result)
			return result;
		if (after < before)
			return -EUCLEAN;
		if (after - before < best) {
			best = after - before;
			file->linux_clock_base = linux_now;
			file->host_clock_base = before + best / 2;
		}
		if (!best)
			break;
	}
	return 0;
}

static int file_timestamp(struct kobox_linux_drm_file *file, u64 linux_ns,
			  u64 *host_ns)
{
	unsigned long long value;

	if (!kobox_drm_time_translate(linux_ns, file->linux_clock_base,
				     file->host_clock_base, &value))
		return -EOVERFLOW;
	*host_ns = value;
	return 0;
}

static u64 file_deadline(struct kobox_linux_drm_file *file, u64 host_ns)
{
	return kobox_drm_deadline_translate(host_ns, file->host_clock_base,
					   file->linux_clock_base);
}

#if defined(KOBOX_DRM_EXEC_PROFILE)
static u64 exec_profile_stamp(void)
{
	u32 low, high;
	asm volatile("lfence; rdtsc" : "=a"(low), "=d"(high) :: "memory");
	return (u64)high << 32 | low;
}

static void exec_profile_record(struct kobox_linux_drm_file *file, u32 flags,
			       u64 start, u64 copied, u64 submitted, int result)
{
	unsigned int bucket = !!(flags & VIRTGPU_EXECBUF_FENCE_FD_OUT);
	u64 finished = exec_profile_stamp();
	u64 calls = ++file->exec_profile[bucket].calls;

	file->exec_profile[bucket].copy_cycles += copied - start;
	file->exec_profile[bucket].ioctl_cycles += submitted - copied;
	file->exec_profile[bucket].fence_cycles += finished - submitted;
	file->exec_profile[bucket].errors += result != 0;
	/* A few aggregate checkpoints suffice to separate copying/submission
	 * from the compatibility fence wait without per-command console traffic. */
	if (calls > 16384 || (calls != 1 && (calls < 256 || (calls & (calls - 1)))))
		return;
	kobox_linux_boot_diagnostic("KOBOX_DRM_SUBMIT file=%d fence_out=%u calls=%llu "
		"copy_cycles=%llu ioctl_cycles=%llu fence_export_cycles=%llu errors=%llu\n",
		file->fd, bucket, calls, file->exec_profile[bucket].copy_cycles,
		file->exec_profile[bucket].ioctl_cycles,
		file->exec_profile[bucket].fence_cycles,
		file->exec_profile[bucket].errors);
}
#endif

struct kobox_linux_drm_mapping {
	const struct kobox_linux_drm_mapping_operations *operations;
	struct module *module;
	void *private_mapping;
	struct task_struct *owner;
	struct files_struct *files;
};

static DEFINE_MUTEX(mapping_provider_lock);
static const struct kobox_linux_drm_mapping_operations *mapping_provider;
static struct module *mapping_provider_module;

int kobox_linux_drm_mapping_register(
	const struct kobox_linux_drm_mapping_operations *operations,
	struct module *owner)
{
	int error = 0;

	if (!operations || operations->size != sizeof(*operations) ||
	    !operations->get_size ||
	    !operations->map || !operations->release || !owner)
		return -EINVAL;
	mutex_lock(&mapping_provider_lock);
	if (mapping_provider)
		error = -EBUSY;
	else {
		mapping_provider = operations;
		mapping_provider_module = owner;
	}
	mutex_unlock(&mapping_provider_lock);
	return error;
}

void kobox_linux_drm_mapping_unregister(
	const struct kobox_linux_drm_mapping_operations *operations)
{
	mutex_lock(&mapping_provider_lock);
	if (mapping_provider == operations) {
		mapping_provider = NULL;
		mapping_provider_module = NULL;
	}
	mutex_unlock(&mapping_provider_lock);
}

static bool valid_context(void)
{
	return !in_interrupt() && !irqs_disabled() && !current->mm &&
	       ((current->flags & PF_KTHREAD) || current->pid == 1) &&
	       current->files;
}

const struct kobox_i915_mapping_api *kobox_linux_drm_i915_mapping_get(void)
{
	const struct kobox_i915_mapping_api *api;

	if (!valid_context())
		return NULL;
	api = __symbol_get("kobox_i915_mapping_api");
	if (api && (api->size != sizeof(*api) || !api->acquire ||
		    !api->release || !api->quiesce)) {
		__symbol_put("kobox_i915_mapping_api");
		api = NULL;
	}
	return api;
}

void kobox_linux_drm_i915_mapping_put(void)
{
	__symbol_put("kobox_i915_mapping_api");
}

int kobox_linux_drm_mapping_quiesce(void)
{
	const struct kobox_i915_mapping_api *api;
	int error;

	if (!valid_context())
		return -EPERM;
	api = kobox_linux_drm_i915_mapping_get();
	if (!api)
		return 0; /* Other GPU profiles have no i915 module. */
	error = api->quiesce();
	kobox_linux_drm_i915_mapping_put();
	return error;
}

static int check_owner(struct kobox_linux_drm_file *file)
{
	struct file *installed;
	bool matches;

	if (!file || !valid_context() || current != file->owner ||
	    current->files != file->files)
		return -EPERM;
	installed = fget(file->fd);
	matches = installed && installed == file->guard;
	if (installed)
		fput(installed);
	return matches ? 0 : -EBADF;
}

static int drm_event_observe(wait_queue_entry_t *entry, unsigned int mode,
			     int flags, void *key)
{
	struct kobox_linux_drm_event_observer *observer =
		container_of(entry, struct kobox_linux_drm_event_observer, wait);

	(void)mode;
	(void)flags;
	(void)key;
	if (READ_ONCE(observer->attached))
		observer->notify(observer->context);
	/* This is a non-exclusive observer, never the waitqueue's consumer. */
	return 0;
}

int kobox_linux_drm_event_attach(struct kobox_linux_drm_file *file,
				 struct kobox_linux_drm_event_observer *observer,
				 void (*notify)(void *context), void *context)
{
	struct drm_file *drm_file;
	int result = check_owner(file);

	if (result)
		return result;
	if (!observer || observer->attached || observer->file || !notify)
		return -EINVAL;
	drm_file = file->guard->private_data;
	if (!drm_file)
		return -ENODEV;
	observer->file = file;
	observer->context = context;
	observer->notify = notify;
	init_waitqueue_func_entry(&observer->wait, drm_event_observe);
	WRITE_ONCE(observer->attached, true);
	add_wait_queue(&drm_file->event_wait, &observer->wait);
	return 0;
}

int kobox_linux_drm_event_detach(
	struct kobox_linux_drm_event_observer *observer)
{
	struct drm_file *drm_file;
	int result;

	if (!observer || !observer->attached || !observer->file)
		return -EINVAL;
	result = check_owner(observer->file);
	if (result)
		return result;
	drm_file = observer->file->guard->private_data;
	if (!drm_file)
		return -ENODEV;
	WRITE_ONCE(observer->attached, false);
	/* remove_wait_queue synchronizes with an in-flight wake callback before
	 * the file or the fixed observer slot can be retired. */
	remove_wait_queue(&drm_file->event_wait, &observer->wait);
	memset(observer, 0, sizeof(*observer));
	return 0;
}

static int create_node(struct vfsmount *mount, dev_t device)
{
	struct inode *parent = d_inode(mount->mnt_root);
	struct qstr name = QSTR_INIT("render", 6);
	struct dentry *node;
	int result;

	result = mnt_want_write(mount);
	if (result)
		return result;
	inode_lock(parent);
	node = lookup_one(mnt_idmap(mount), &name, mount->mnt_root);
	if (IS_ERR(node)) {
		result = PTR_ERR(node);
	} else {
		result = vfs_mknod(mnt_idmap(mount), parent, node,
				   S_IFCHR | 0600, device);
		dput(node);
	}
	inode_unlock(parent);
	mnt_drop_write(mount);
	return result;
}

int kobox_linux_drm_distinct(struct kobox_linux_drm_file *left,
			    struct kobox_linux_drm_file *right)
{
	int result = check_owner(left);

	if (!result)
		result = check_owner(right);
	if (result)
		return result;
	if (left == right || left->fd == right->fd || left->guard == right->guard ||
	    left->guard->private_data == right->guard->private_data)
		return -EUCLEAN;
	return 0;
}

int kobox_linux_drm_open(dev_t device, u32 node_type,
			 struct kobox_linux_drm_file **out)
{
	struct kobox_linux_drm_file *file;
	struct file_system_type *type;
	struct file *opened;
	int result;

	if (!out || *out || MAJOR(device) != DRM_MAJOR ||
	    (node_type != KB2_GPU_NODE_PRIMARY &&
	     node_type != KB2_GPU_NODE_RENDER))
		return -EINVAL;
	if (!valid_context())
		return -EPERM;
	file = kzalloc(sizeof(*file), GFP_KERNEL);
	if (!file)
		return -ENOMEM;
	result = sample_file_clock(file);
	if (result)
		goto free_file;
	type = get_fs_type("tmpfs");
	if (!type) {
		result = -ENODEV;
		goto free_file;
	}
	file->mount = kern_mount(type);
	put_filesystem(type);
	if (IS_ERR(file->mount)) {
		result = PTR_ERR(file->mount);
		goto free_file;
	}
	result = create_node(file->mount, device);
	if (result)
		goto unmount;
	opened = file_open_root_mnt(file->mount, "render", O_RDWR | O_CLOEXEC, 0);
	if (IS_ERR(opened)) {
		result = PTR_ERR(opened);
		goto unmount;
	}
	/* The devt is trusted; still verify the actual DRM file before publishing. */
	if (!opened->private_data ||
	    (node_type == KB2_GPU_NODE_RENDER &&
	     !drm_is_render_client(opened->private_data)) ||
	    (node_type == KB2_GPU_NODE_PRIMARY &&
	     !drm_is_primary_client(opened->private_data))) {
		result = -EACCES;
		goto close_opened;
	}
	result = get_unused_fd_flags(O_CLOEXEC);
	if (result < 0)
		goto close_opened;
	file->fd = result;
	file->guard = get_file(opened);
	file->owner = current;
	get_task_struct(file->owner);
	file->files = current->files;
	fd_install(file->fd, opened);
	*out = file;
	return 0;

close_opened:
	__fput_sync(opened);
unmount:
	kern_unmount(file->mount);
free_file:
	kfree(file);
	return result;
}

/* Only typed DRM bridge callers select commands and construct arguments.
 * Native uaccess accepts these private buffers; it does not validate peers.
 */

static int private_ioctl(struct kobox_linux_drm_file *file, unsigned int cmd,
			 void *argument)
{
	struct pt_regs regs = {
		.di = file->fd,
		.si = cmd,
		.dx = (unsigned long)argument,
	};

	int result = __x64_sys_ioctl(&regs);

	/* Hosted PID 1 never returns through Linux's exit-to-user boundary.
	 * GEM_CLOSE can queue final dma-buf/shmem fputs on its task work list.
	 * Drain only this task, after the ioctl has released its driver locks. */
	task_work_run();
	return result;
}

int kobox_linux_drm_i915_getparam(struct kobox_linux_drm_file *file,
    s32 parameter, s32 *value)
{
    s32 result_value = 0;
    struct drm_i915_getparam argument = {.param = parameter, .value = &result_value};
    int result;

    if (parameter <= 0 || !value)
        return -EINVAL;
    result = check_owner(file);
    if (!result)
        result = private_ioctl(file, DRM_IOCTL_I915_GETPARAM, &argument);
    if (!result)
        *value = result_value;
    return result;
}

int kobox_linux_drm_i915_get_aperture(struct kobox_linux_drm_file *file,
    u64 *total, u64 *available)
{
    struct drm_i915_gem_get_aperture argument = {0};
    int result;

    if (!total || !available) return -EINVAL;
    result = check_owner(file);
    if (result) return result;
    result = private_ioctl(file, DRM_IOCTL_I915_GEM_GET_APERTURE, &argument);
    if (!result) {
        *total = argument.aper_size;
        *available = argument.aper_available_size;
    }
    return result;
}

int kobox_linux_drm_i915_context_getparam(struct kobox_linux_drm_file *file,
    u32 context_id, u64 parameter, u64 *value)
{
    struct drm_i915_gem_context_param argument = {
        .ctx_id = context_id, .param = parameter,
    };
    int result;

    /* These two parameters return scalars. Never forward a peer's value
     * as a driver-visible pointer for ENGINES, SSEU or future parameters. */
    if (!value) return -EINVAL;
    if (parameter != I915_CONTEXT_PARAM_GTT_SIZE && parameter != I915_CONTEXT_PARAM_VM)
        return -EOPNOTSUPP;
    result = check_owner(file);
    if (result) return result;
    result = private_ioctl(file, DRM_IOCTL_I915_GEM_CONTEXT_GETPARAM, &argument);
    if (!result) *value = argument.value;
    return result;
}

/* Canonical class:instance pairs only. No native/client pointer is accepted
 * as an extension link; reconstruct the current Linux UAPI privately. */
int kobox_linux_drm_i915_create_ext(struct kobox_linux_drm_file *file,
    u64 bytes,u32 flags,const void *regions,size_t count,u64 *allocated,u32 *handle)
{
    struct drm_i915_gem_create_ext argument={.size=bytes,.flags=flags};
    struct drm_i915_gem_create_ext_memory_regions extension={0};
    struct drm_i915_gem_memory_class_instance *snapshot=NULL;
    size_t i,j;
    int error;
    if(!bytes || (flags & ~I915_GEM_CREATE_EXT_FLAG_NEEDS_CPU_ACCESS) ||
        count>64 || (count && !regions) || !allocated || !handle) return -EINVAL;
    error=check_owner(file);
    if(error) return error;
    if(count) {
        snapshot=kmemdup(regions,count*sizeof(*snapshot),GFP_KERNEL);
        if(!snapshot) return -ENOMEM;
        for(i=0;i<count;++i) for(j=0;j<i;++j)
            if(snapshot[i].memory_class==snapshot[j].memory_class &&
                snapshot[i].memory_instance==snapshot[j].memory_instance) {
                error=-EINVAL;goto out;
            }
        extension.base.name=I915_GEM_CREATE_EXT_MEMORY_REGIONS;
        extension.num_regions=count;
        extension.regions=(unsigned long)snapshot;
        argument.extensions=(unsigned long)&extension;
    }
    error=private_ioctl(file,DRM_IOCTL_I915_GEM_CREATE_EXT,&argument);
    if(!error) {
        if(!argument.handle) {error=-EPROTO;goto out;}
        *allocated=argument.size;*handle=argument.handle;
    }
out:
    kfree(snapshot);
    return error;
}

#if KOBOX_BOOT_I915
static u64 i915_missing_backing_bytes(struct drm_file *, u32 handle, size_t capacity);

static void i915_prepare_exec_backing(struct drm_file *file,
    const struct drm_i915_gem_exec_object2 *objects, u32 count)
{
    u64 missing = 0;
    for (u32 i = 0; i < count; ++i) {
        u64 bytes = i915_missing_backing_bytes(file, objects[i].handle, SIZE_MAX);
        if (check_add_overflow(missing, bytes, &missing))
            return;
    }
    if (missing) {
        /* First GPU use can pin shmem that was never CPU mapped. i915's
         * retry-may-fail allocator can return before the guest OOM notifier.
         * Supply outside the driver locks; the ioctl retains its own checks. */
        u64 required = kobox_drm_memory_required(missing, drm_is_render_client(file));
        if (required)
            kobox_linux_resident_ensure_free(DIV_ROUND_UP_ULL(required, PAGE_SIZE));
    }
}
#endif

int kobox_linux_drm_i915_execbuffer(struct kobox_linux_drm_file *file,
    const void *input,size_t bytes,void *aux,size_t aux_bytes)
{
    struct drm_i915_gem_execbuffer2 argument={0};
    struct drm_i915_gem_exec_object2 *objects=NULL;
    struct drm_i915_gem_exec_fence *fences=NULL;
    unsigned char header[32],*snapshot=NULL;
    size_t expected;
    u32 count,fence_count,i;
    int result;

    if(!input || bytes!=sizeof(header)) return -EINVAL;
    memcpy(header,input,sizeof(header));
    if(!kb2_i915_exec_header(header,sizeof(header),&expected) || !aux || aux_bytes!=expected) return -EINVAL;
    result=check_owner(file);
    if(result) return result;
    count=get_unaligned_le32(header);fence_count=get_unaligned_le32(header+4);
    snapshot=kvmalloc(aux_bytes,GFP_KERNEL);
    if(!snapshot) return -ENOMEM;
    memcpy(snapshot,aux,aux_bytes);
    if(!kb2_i915_exec_payload(snapshot,aux_bytes,count,fence_count)) {result=-EINVAL;goto out;}
    objects=kvcalloc(count,sizeof(*objects),GFP_KERNEL);
    if(!objects) {result=-ENOMEM;goto out;}
    if(fence_count) {
        fences=kvcalloc(fence_count,sizeof(*fences),GFP_KERNEL);
        if(!fences) {result=-ENOMEM;goto out;}
    }
    static_assert(sizeof(struct drm_i915_gem_execbuffer2)==64);
    static_assert(sizeof(struct drm_i915_gem_exec_object2)==56);
    static_assert(sizeof(struct drm_i915_gem_exec_fence)==8);
    for(i=0;i<count;++i) {
        const unsigned char *wire=snapshot+(size_t)i*40;
        objects[i].handle=get_unaligned_le32(wire);
        objects[i].alignment=get_unaligned_le64(wire+8);
        objects[i].offset=get_unaligned_le64(wire+16);
        objects[i].flags=get_unaligned_le64(wire+24);
        objects[i].pad_to_size=get_unaligned_le64(wire+32);
    }
    for(i=0;i<fence_count;++i) {
        const unsigned char *wire=snapshot+(size_t)count*40+(size_t)i*8;
        fences[i].handle=get_unaligned_le32(wire);
        fences[i].flags=get_unaligned_le32(wire+4);
    }
    argument.buffers_ptr=(unsigned long)objects;
    argument.buffer_count=count;
    argument.batch_start_offset=get_unaligned_le32(header+8);
    argument.batch_len=get_unaligned_le32(header+12);
    argument.flags=get_unaligned_le64(header+16);
    argument.rsvd1=get_unaligned_le32(header+24);
    argument.num_cliprects=fence_count;
    argument.cliprects_ptr=fence_count ? (unsigned long)fences : 0;
    /* The original driver consumes private UAPI records and installs real
     * dma_fences into the supplied syncobjs. Returning zero is not a fence. */
#if KOBOX_BOOT_I915
    i915_prepare_exec_backing(file->guard->private_data, objects, count);
#endif
    result=private_ioctl(file,DRM_IOCTL_I915_GEM_EXECBUFFER2,&argument);
    if(result==-ERESTARTSYS) result=-EINTR;
    for(i=0;i<count;++i)
        put_unaligned_le64(objects[i].offset,(unsigned char *)aux+(size_t)i*40+16);
out:
    kvfree(fences);
    kvfree(objects);
    kvfree(snapshot);
    return result;
}

int kobox_linux_drm_i915_context(struct kobox_linux_drm_file *file,
    u32 command, const void *input, size_t bytes, const void *aux,
    size_t aux_bytes, u32 *context_id)
{
    struct context_engines {
        u64 extensions;
        struct i915_engine_class_instance engines[KB2_GPU_DRM_I915_MAX_CONTEXT_ENGINES_PER_PARAM];
    };
    struct context_frame {
        struct drm_i915_gem_context_create_ext_setparam extensions[KB2_GPU_DRM_I915_MAX_CONTEXT_PARAMS];
        struct context_engines engines[KB2_GPU_DRM_I915_MAX_CONTEXT_PARAMS];
    } *frame = NULL;
    struct drm_i915_gem_context_create_ext create = {0};
    struct drm_i915_gem_context_destroy destroy = {0};
    unsigned char header[16];
    unsigned char *snapshot = NULL;
    size_t expected;
    u32 count, engine_count, i;
    int result;

    if (!input || bytes > sizeof(header)) return -EINVAL;
    memcpy(header,input,bytes);
    if (!kb2_i915_context_header(command,header,bytes,&expected) ||
        aux_bytes != expected || (aux_bytes && !aux) ||
        (command == KB2_GPU_DRM_I915_COMMAND_CONTEXT_CREATE && !context_id)) return -EINVAL;
    result = check_owner(file);
    if (result) return result;
    if (command == KB2_GPU_DRM_I915_COMMAND_CONTEXT_DESTROY) {
        destroy.ctx_id = get_unaligned_le32(header);
        return private_ioctl(file,DRM_IOCTL_I915_GEM_CONTEXT_DESTROY,&destroy);
    }
    count = get_unaligned_le32(header+4);
    engine_count = get_unaligned_le32(header+8);
    if (aux_bytes) {
        snapshot = kvmalloc(aux_bytes,GFP_KERNEL);
        if (!snapshot) return -ENOMEM;
        memcpy(snapshot,aux,aux_bytes);
    }
    if (!kb2_i915_context_params(snapshot,aux_bytes,count,engine_count)) {
        result = -EINVAL;
        goto out;
    }
    if (count) {
        frame = kvzalloc(sizeof(*frame),GFP_KERNEL);
        if (!frame) { result = -ENOMEM; goto out; }
    }
    static_assert(sizeof(struct drm_i915_gem_context_create_ext)==16);
    static_assert(sizeof(struct drm_i915_gem_context_create_ext_setparam)==56);
    static_assert(sizeof(struct i915_engine_class_instance)==4);
    static_assert(offsetof(struct i915_context_param_engines,engines)==8);
    for (i=0;i<count;++i) {
        const unsigned char *wire = snapshot+(size_t)i*32;
        struct drm_i915_gem_context_create_ext_setparam *ext = &frame->extensions[i];
        const u32 first = get_unaligned_le32(wire+20);
        const u32 engines = get_unaligned_le32(wire+24);
        ext->base.name = I915_CONTEXT_CREATE_EXT_SETPARAM;
        ext->base.next_extension = i+1<count ? (unsigned long)&frame->extensions[i+1] : 0;
        ext->param.param = get_unaligned_le64(wire);
        ext->param.value = get_unaligned_le64(wire+8);
        ext->param.size = get_unaligned_le32(wire+16);
        if (ext->param.param == I915_CONTEXT_PARAM_ENGINES && ext->param.size) {
            memcpy(frame->engines[i].engines,
                snapshot+(size_t)count*32+(size_t)first*4,(size_t)engines*4);
            ext->param.value = (unsigned long)&frame->engines[i];
        }
    }
    if (command == KB2_GPU_DRM_I915_COMMAND_CONTEXT_SETPARAM) {
        frame->extensions[0].param.ctx_id = get_unaligned_le32(header);
        result = private_ioctl(file,DRM_IOCTL_I915_GEM_CONTEXT_SETPARAM,&frame->extensions[0].param);
    } else {
        create.flags = get_unaligned_le32(header);
        create.extensions = count ? (unsigned long)&frame->extensions[0] : 0;
        result = private_ioctl(file,DRM_IOCTL_I915_GEM_CONTEXT_CREATE_EXT,&create);
        if (!result) *context_id = create.ctx_id;
    }
out:
    kvfree(frame);
    kvfree(snapshot);
    return result;
}

int kobox_linux_drm_i915_bo(struct kobox_linux_drm_file *file,
    u32 command, const void *input, size_t bytes, void *output, size_t capacity)
{
    union {
        struct drm_i915_gem_create create;
        struct drm_i915_gem_busy busy;
        struct drm_i915_gem_madvise madvise;
        struct drm_i915_gem_wait wait;
        struct drm_i915_gem_set_domain domain;
        struct drm_i915_gem_caching caching;
    } argument = {0};
    struct kb2_i915_bo_shape shape;
    void *native;
    unsigned int ioctl;
    int result;

    if (!kb2_i915_bo_shape_command(command, &shape) || !input ||
        bytes != shape.bytes || bytes > sizeof(argument) ||
        capacity < shape.result_bytes || (shape.result_bytes && !output))
        return -EINVAL;
    /* Snapshot before checking scalar fields: the checked bytes must be the
     * same private record the driver receives, even for overlapping output. */
    memcpy(&argument, input, bytes);
    if (!kb2_i915_bo_input_valid(command, &argument, bytes))
        return -EINVAL;
#define BO_ARGUMENT(name, member, request) \
    case KB2_GPU_DRM_I915_COMMAND_##name: { \
        static_assert(sizeof(argument.member) == KB2_GPU_DRM_I915_RECORD_##name##_SIZE, \
            "i915 BO wire/UAPI size mismatch"); \
        native = &argument.member; ioctl = request; break; }
    switch (command) {
    BO_ARGUMENT(GEM_CREATE, create, DRM_IOCTL_I915_GEM_CREATE);
    BO_ARGUMENT(GEM_BUSY, busy, DRM_IOCTL_I915_GEM_BUSY);
    BO_ARGUMENT(GEM_MADVISE, madvise, DRM_IOCTL_I915_GEM_MADVISE);
    BO_ARGUMENT(GEM_WAIT, wait, DRM_IOCTL_I915_GEM_WAIT);
    BO_ARGUMENT(GEM_SET_DOMAIN, domain, DRM_IOCTL_I915_GEM_SET_DOMAIN);
    BO_ARGUMENT(GEM_SET_CACHING, caching, DRM_IOCTL_I915_GEM_SET_CACHING);
    default: return -EINVAL;
    }
#undef BO_ARGUMENT
    if (ioctl != shape.ioctl)
        return -EINVAL;
    result = check_owner(file);
    if (result)
        return result;
    result = private_ioctl(file, ioctl, native);
    /* Linux WAIT reports remaining time even on timeout/interruption. Only
     * the UAPI prefix belongs here; the caller encodes errno in its larger
     * typed completion. Admission failures above never publish a prefix. */
    if (command == KB2_GPU_DRM_I915_COMMAND_GEM_WAIT) {
        if (result == -ERESTARTSYS)
            result = -EINTR;
        memcpy(output, &argument.wait, sizeof(argument.wait));
    } else if (!result && shape.result_bytes) {
        memcpy(output, native, bytes);
    }
    return result;
}

int kobox_linux_drm_i915_query(struct kobox_linux_drm_file *file,
    u32 flags, u32 count, void *data, size_t bytes)
{
    struct drm_i915_query_item *items;
    struct drm_i915_query argument = {.num_items = 1};
    unsigned char *aux = data;
    size_t end;
    u32 i;
    int result;

    if (flags || count > 64 || bytes > SZ_16M || (!data && bytes))
        return -EINVAL;
    end = (size_t)count * 24;
    if (end > bytes)
        return -EINVAL;
    /* Validate the entire private snapshot before any output mutation or
     * ioctl. Offset equality enforces non-overlap and canonical item order;
     * subtraction bounds the addition even for adversarial 64-bit offsets.
     * NULL positive-length requests intentionally allocate no blob. */
    for (i = 0; i < count; ++i) {
        const unsigned char *wire = aux + (size_t)i * 24;
        s32 length = (s32)get_unaligned_le32(wire + 8);
        u64 offset = get_unaligned_le64(wire + 16);

        if (length <= 0) {
            if (offset)
                return -EINVAL;
        } else if (offset) {
            if (offset != ALIGN(end, 8) || offset > bytes ||
                (u32)length > bytes - offset)
                return -EINVAL;
            end = (size_t)offset + (u32)length;
        }
    }
    if (end != bytes)
        return -EINVAL;
    result = check_owner(file);
    if (result)
        return result;
    if (!count) {
        argument.num_items = 0;
        return private_ioctl(file, DRM_IOCTL_I915_QUERY, &argument);
    }
    items = kcalloc(count, sizeof(*items), GFP_KERNEL);
    if (!items)
        return -ENOMEM;
    for (i = 0; i < count; ++i) {
        const unsigned char *wire = aux + (size_t)i * 24;
        u64 offset = get_unaligned_le64(wire + 16);

        items[i] = (struct drm_i915_query_item) {
            .query_id = get_unaligned_le64(wire),
            .length = (s32)get_unaligned_le32(wire + 8),
            .flags = get_unaligned_le32(wire + 12),
            .data_ptr = offset ? (unsigned long)(aux + (size_t)offset) : 0,
        };
    }
    /* QUERY executes sequentially. Do not compact/reorder items: a zero ID
     * is a global EINVAL after preceding items have already completed. Safe
     * items go through the real ioctl one at a time so blocked/future query
     * types can never reinterpret peer bytes as nested native pointers. */
    for (i = 0; i < count; ++i) {
        switch (items[i].query_id) {
        case 0:
            result = -EINVAL;
            goto out;
        case DRM_I915_QUERY_PERF_CONFIG:
            items[i].length = -EOPNOTSUPP;
            break;
        case DRM_I915_QUERY_TOPOLOGY_INFO:
        case DRM_I915_QUERY_ENGINE_INFO:
        case DRM_I915_QUERY_MEMORY_REGIONS:
        case DRM_I915_QUERY_HWCONFIG_BLOB:
        case DRM_I915_QUERY_GEOMETRY_SUBSLICES:
        case DRM_I915_QUERY_GUC_SUBMISSION_VERSION:
            argument.items_ptr = (unsigned long)&items[i];
            result = private_ioctl(file, DRM_IOCTL_I915_QUERY, &argument);
            if (result)
                goto out;
            break;
        default:
            /* Linux currently reports unknown IDs as a per-item EINVAL.
             * Keep that result without enabling future pointer-bearing IDs. */
            items[i].length = -EINVAL;
            break;
        }
        put_unaligned_le32((u32)items[i].length, aux + (size_t)i * 24 + 8);
    }
    result = 0;
out:
    kfree(items);
    return result;
}

int kobox_linux_drm_version(struct kobox_linux_drm_file *file,
			    const size_t capacity[3],
			    struct kobox_linux_drm_version *out)
{
	struct kobox_linux_drm_version *result;
	struct drm_version argument = {0};
	int error;

	if (!capacity || !out || capacity[0] > sizeof(out->name) ||
	    capacity[1] > sizeof(out->date) ||
	    capacity[2] > sizeof(out->description))
		return -EINVAL;
	error = check_owner(file);
	if (error)
		return error;
	result = kzalloc(sizeof(*result), GFP_KERNEL);
	if (!result)
		return -ENOMEM;
	argument.name_len = capacity[0];
	argument.date_len = capacity[1];
	argument.desc_len = capacity[2];
	argument.name = capacity[0] ? result->name : NULL;
	argument.date = capacity[1] ? result->date : NULL;
	argument.desc = capacity[2] ? result->description : NULL;
	error = private_ioctl(file, DRM_IOCTL_VERSION, &argument);
	if (!error) {
		result->major = argument.version_major;
		result->minor = argument.version_minor;
		result->patchlevel = argument.version_patchlevel;
		result->name_length = argument.name_len;
		result->date_length = argument.date_len;
		result->description_length = argument.desc_len;
		*out = *result;
	}
	kfree(result);
	return error;
}

int kobox_linux_drm_get_cap(struct kobox_linux_drm_file *file, u64 capability,
			   u64 *value)
{
	struct drm_get_cap argument = {.capability = capability};
	int result;

	if (!value)
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	result = private_ioctl(file, DRM_IOCTL_GET_CAP, &argument);
	if (!result)
		*value = argument.value;
	return result;
}

int kobox_linux_drm_amdgpu_info(struct kobox_linux_drm_file *file,
			       u32 query, const u32 *selectors,
			       void *output, size_t size)
{
	struct drm_amdgpu_info argument = {0};
	struct drm_amdgpu_info_device device = {0};
	struct drm_amdgpu_info_hw_ip hw_ip = {0};
	struct drm_amdgpu_info_firmware firmware = {0};
	struct drm_amdgpu_memory_info memory = {0};
	struct drm_amdgpu_info_vram_gtt vram = {0};
	struct drm_amdgpu_info_video_caps video = {0};
	struct kb2_amdgpu_info_shape shape;
	u64 private_value = 0;
	u32 registers[128] = {0};
	u32 selector, instance;
	void *native = &private_value;
	size_t native_size = size;
	int result;

	if (!output || !selectors ||
	    !kb2_amdgpu_info_shape(query, selectors, &shape) ||
	    size != shape.bytes)
		return -EINVAL;
	static_assert(AMDGPU_HW_IP_NUM == 10);
	static_assert(sizeof(firmware) == KB2_GPU_DRM_AMDGPU_RECORD_INFO_FIRMWARE_SIZE);
	static_assert(sizeof(memory) == KB2_GPU_DRM_AMDGPU_RECORD_INFO_MEMORY_SIZE);
	static_assert(sizeof(vram) == KB2_GPU_DRM_AMDGPU_RECORD_INFO_VRAM_GTT_SIZE);
	static_assert(sizeof(video) == KB2_GPU_DRM_AMDGPU_RECORD_INFO_VIDEO_CAPS_SIZE);
	selector = selectors[0];
	instance = selectors[1];

	if (query == AMDGPU_INFO_DEV_INFO &&
	    size == KB2_GPU_DRM_AMDGPU_RECORD_INFO_DEVICE_SIZE) {
		if (selector || instance)
			return -EINVAL;
		native = &device;
		native_size = sizeof(device);
	} else if (query == AMDGPU_INFO_HW_IP_INFO &&
		   size == KB2_GPU_DRM_AMDGPU_RECORD_INFO_HW_IP_SIZE) {
		native = &hw_ip;
		native_size = sizeof(hw_ip);
	} else if (query == AMDGPU_INFO_FW_VERSION) {
		native = &firmware;
	} else if (query == AMDGPU_INFO_MEMORY) {
		native = &memory;
	} else if (query == AMDGPU_INFO_VRAM_GTT) {
		native = &vram;
	} else if (query == AMDGPU_INFO_VIDEO_CAPS) {
		native = &video;
	} else if (query == AMDGPU_INFO_MAX_IBS) {
		native = registers;
	} else if (query == AMDGPU_INFO_READ_MMR_REG) {
		if (!instance || instance > ARRAY_SIZE(registers) ||
		    size != instance * sizeof(u32) || selector > U32_MAX - (instance - 1))
			return -EINVAL;
		native = registers;
	} else if ((size != sizeof(u32) && size != sizeof(u64)) || instance) {
		return -EINVAL;
	}
	result = check_owner(file);
	if (result)
		return result;
	/* The upstream ioctl writes only to this Linux-owned buffer. A native
	 * client pointer is never installed in the driver-visible argument. */
	argument.return_pointer = (uintptr_t)native;
	argument.return_size = native_size;
	argument.query = query;
	if (query == AMDGPU_INFO_HW_IP_COUNT ||
	    query == AMDGPU_INFO_HW_IP_INFO) {
		argument.query_hw_ip.type = selector;
		argument.query_hw_ip.ip_instance = instance;
	} else if (query == AMDGPU_INFO_READ_MMR_REG) {
		argument.read_mmr_reg.dword_offset = selector;
		argument.read_mmr_reg.count = instance;
		argument.read_mmr_reg.instance = selectors[2];
		argument.read_mmr_reg.flags = selectors[3];
	} else if (query == AMDGPU_INFO_FW_VERSION) {
		argument.query_fw.fw_type = selector;
		argument.query_fw.ip_instance = instance;
		argument.query_fw.index = selectors[2];
	} else if (query == AMDGPU_INFO_VIDEO_CAPS) {
		argument.video_cap.type = selector;
	} else if (query == AMDGPU_INFO_SENSOR)
		argument.sensor_info.type = selector;
	else if (selector)
		return -EINVAL;
	result = private_ioctl(file, DRM_IOCTL_AMDGPU_INFO, &argument);
	if (result)
		return result;
	if (native == &device) {
		memset(output, 0, size);
#define PACK_DEVICE(member, wire) \
		memcpy((u8 *)output + \
			KB2_GPU_DRM_AMDGPU_RECORD_INFO_DEVICE_##wire##_OFFSET, \
			&device.member, sizeof(device.member));
		KB2_AMDGPU_DEVICE_FIELDS(PACK_DEVICE)
#undef PACK_DEVICE
	} else if (native == &hw_ip) {
		memset(output, 0, size);
#define PACK_HW_IP(member, wire) \
		memcpy((u8 *)output + \
			KB2_GPU_DRM_AMDGPU_RECORD_INFO_HW_IP_##wire##_OFFSET, \
			&hw_ip.member, sizeof(hw_ip.member));
		KB2_AMDGPU_HW_IP_FIELDS(PACK_HW_IP)
#undef PACK_HW_IP
	} else {
		memcpy(output, native, size);
	}
	return result;
}

int kobox_linux_drm_gem_size(struct kobox_linux_drm_file *file,
			     u32 handle, u64 *size)
{
	const struct kobox_linux_drm_mapping_operations *operations;
	struct module *module;
	int result;

	if (!handle || !size)
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	mutex_lock(&mapping_provider_lock);
	operations = mapping_provider;
	module = mapping_provider_module;
	if (!operations || !try_module_get(module)) {
		mutex_unlock(&mapping_provider_lock);
		return -ENODEV;
	}
	mutex_unlock(&mapping_provider_lock);
	result = operations->get_size(file->guard, handle, size);
	module_put(module);
	return result;
}

int kobox_linux_drm_amdgpu_mmap_validate(struct kobox_linux_drm_file *file,
					 u32 handle)
{
	union drm_amdgpu_gem_mmap argument = {0};
	int result;

	if (!handle)
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	/* Run the driver's own CPU-access checks before exporting system pages
	 * as a native VMO; Kobox's mapping ID is not Linux's VMA offset. */
	argument.in.handle = handle;
	result = private_ioctl(file, DRM_IOCTL_AMDGPU_GEM_MMAP, &argument);
	return result ?: (!argument.out.addr_ptr ? -EUCLEAN : 0);
}

int kobox_linux_drm_amdgpu_cs(struct kobox_linux_drm_file *file,
			     u32 context_id, u32 bo_list_handle,
			     const struct kb2_amdgpu_cs_part *parts, size_t count,
			     const void *data, size_t bytes, u64 *sequence)
{
	struct cs_frame {
		struct drm_amdgpu_cs_chunk chunks[KB2_AMDGPU_CS_PARTS];
		struct drm_amdgpu_cs_chunk_ib ibs[KB2_AMDGPU_CS_PARTS];
		struct drm_amdgpu_bo_list_in lists[KB2_AMDGPU_CS_PARTS];
		u64 pointers[KB2_AMDGPU_CS_PARTS];
	} *frame;
	union drm_amdgpu_cs argument = {0};
	u8 *payload;
	size_t offset = 0, i;
	unsigned int ibs = 0, bos = 0;
	int result;

	if (!context_id || !parts || !count || count > KB2_AMDGPU_CS_PARTS ||
	    !data || !bytes || bytes > KB2_AMDGPU_CS_BYTES || !sequence)
		return -EINVAL;
	result = check_owner(file);
	if (result) return result;
	/* The native pointer graph is private and survives the whole ioctl.
	 * Even same-layout records are snapshotted, never driver-visible VMOs. */
	frame = kvzalloc(sizeof(*frame), GFP_KERNEL);
	payload = kvmalloc(bytes, GFP_KERNEL);
	if (!frame || !payload) {
		result = -ENOMEM;
		goto out;
	}
	memcpy(payload, data, bytes);
	for (i = 0; i < count; i++) {
		const struct kb2_amdgpu_cs_part *p = &parts[i];
		struct drm_amdgpu_cs_chunk *chunk = &frame->chunks[i];
		u8 *src;
		if (!kb2_amdgpu_cs_part_valid(p) || p->offset != offset ||
		    p->bytes > bytes - offset) {
			result = -EINVAL;
			goto out;
		}
		src = payload + offset;
		offset += p->bytes;
		chunk->chunk_data = (uintptr_t)src;
		chunk->length_dw = p->bytes / sizeof(u32);
		switch (p->record) {
		case KB2_GPU_DRM_AMDGPU_RECORD_CS_CHUNK_IB: {
			struct drm_amdgpu_cs_chunk_ib *ib = &frame->ibs[i];
			u32 reserved;
			memcpy(&ib->flags, src, 4);
			memcpy(&ib->ip_type, src + 4, 4);
			memcpy(&ib->ip_instance, src + 8, 4);
			memcpy(&ib->ring, src + 12, 4);
			memcpy(&ib->va_start, src + 16, 8);
			memcpy(&ib->ib_bytes, src + 24, 4);
			memcpy(&reserved, src + 28, 4);
			if (reserved || !ib->va_start || !ib->ib_bytes ||
			    ib->ip_type >= AMDGPU_HW_IP_NUM) {
				result = -EINVAL;
				goto out;
			}
			chunk->chunk_id = AMDGPU_CHUNK_ID_IB;
			chunk->chunk_data = (uintptr_t)ib;
			chunk->length_dw = sizeof(*ib) / sizeof(u32);
			ibs++;
			break;
		}
		case KB2_GPU_DRM_AMDGPU_RECORD_CS_CHUNK_BO_HANDLE: {
			struct drm_amdgpu_bo_list_in *list = &frame->lists[i];
			if (++bos > 1 || bo_list_handle) {
				result = -EINVAL;
				goto out;
			}
			static_assert(sizeof(struct drm_amdgpu_bo_list_entry) ==
				KB2_GPU_DRM_AMDGPU_RECORD_CS_CHUNK_BO_HANDLE_SIZE);
			list->bo_number = p->count;
			list->bo_info_size = sizeof(struct drm_amdgpu_bo_list_entry);
			list->bo_info_ptr = (uintptr_t)src;
			chunk->chunk_id = AMDGPU_CHUNK_ID_BO_HANDLES;
			chunk->chunk_data = (uintptr_t)list;
			chunk->length_dw = sizeof(*list) / sizeof(u32);
			break;
		}
#define NATIVE_CHUNK(record, id, type) \
		case KB2_GPU_DRM_AMDGPU_RECORD_CS_CHUNK_##record: { \
			static_assert(sizeof(struct type) == \
				KB2_GPU_DRM_AMDGPU_RECORD_CS_CHUNK_##record##_SIZE); \
			chunk->chunk_id = AMDGPU_CHUNK_ID_##id; break; }
		NATIVE_CHUNK(USER_FENCE, FENCE, drm_amdgpu_cs_chunk_fence);
		NATIVE_CHUNK(DEPENDENCY, DEPENDENCIES, drm_amdgpu_cs_chunk_dep);
		NATIVE_CHUNK(SYNCOBJ_IN, SYNCOBJ_IN, drm_amdgpu_cs_chunk_sem);
		NATIVE_CHUNK(SYNCOBJ_OUT, SYNCOBJ_OUT, drm_amdgpu_cs_chunk_sem);
		NATIVE_CHUNK(SCHEDULED_DEPENDENCY, SCHEDULED_DEPENDENCIES, drm_amdgpu_cs_chunk_dep);
		NATIVE_CHUNK(TIMELINE_WAIT, SYNCOBJ_TIMELINE_WAIT, drm_amdgpu_cs_chunk_syncobj);
		NATIVE_CHUNK(TIMELINE_SIGNAL, SYNCOBJ_TIMELINE_SIGNAL, drm_amdgpu_cs_chunk_syncobj);
		NATIVE_CHUNK(GFX_SHADOW, CP_GFX_SHADOW, drm_amdgpu_cs_chunk_cp_gfx_shadow);
#undef NATIVE_CHUNK
		default:
			result = -EOPNOTSUPP;
			goto out;
		}
		frame->pointers[i] = (uintptr_t)chunk;
	}
	if (!ibs || offset != bytes) {
		result = -EINVAL;
		goto out;
	}
	argument.in.ctx_id = context_id;
	argument.in.bo_list_handle = bo_list_handle;
	argument.in.num_chunks = count;
	argument.in.chunks = (uintptr_t)frame->pointers;
	result = private_ioctl(file, DRM_IOCTL_AMDGPU_CS, &argument);
	if (!result) *sequence = argument.out.handle;
out:
	kvfree(payload);
	kvfree(frame);
	return result;
}

int kobox_linux_drm_amdgpu_simple(struct kobox_linux_drm_file *file,
				 u32 command_id, const void *request,
				 size_t request_size, u64 deadline_ns,
				 void *record, size_t record_capacity,
				 u32 *record_id, size_t *record_size)
{
	const u8 *input = request;
	u8 *output = record;
	int result;

	if (!request || !record || !record_id || !record_size ||
	    record_capacity < KB2_GPU_DRM_AMDGPU_RECORD_CONTEXT_RESULT_SIZE)
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	memset(output, 0, record_capacity);
	*record_id = 0;
	*record_size = 0;
	switch (command_id) {
	case KB2_GPU_DRM_AMDGPU_COMMAND_GEM_OP: {
		struct drm_amdgpu_gem_op argument = {0};
		struct drm_amdgpu_gem_create_in info = {0};

		if (request_size != KB2_GPU_DRM_AMDGPU_RECORD_GEM_OP_REQUEST_SIZE ||
		    record_capacity < sizeof(info) || deadline_ns)
			return -EINVAL;
		memcpy(&argument.handle, input, sizeof(u32));
		memcpy(&argument.op, input + 4, sizeof(u32));
		memcpy(&argument.value, input + 8, sizeof(u64));
		if (!argument.handle || memchr_inv(input + 20, 0, 4))
			return -EINVAL;
		if (argument.op == AMDGPU_GEM_OP_GET_GEM_CREATE_INFO) {
			u32 count;

			memcpy(&count, input + 16, sizeof(u32));
			if (argument.value || count != 1)
				return -EINVAL;
			/* The user's pointer never reaches Linux: only this task-owned
			 * output object is visible to the unmodified DRM ioctl. */
			argument.value = (uintptr_t)&info;
		} else if (argument.op == AMDGPU_GEM_OP_SET_PLACEMENT) {
			if (memchr_inv(input + 16, 0, 4) ||
			    (argument.value & ~(AMDGPU_GEM_DOMAIN_CPU |
				AMDGPU_GEM_DOMAIN_GTT | AMDGPU_GEM_DOMAIN_VRAM)))
				return -EINVAL;
		} else {
			return -EOPNOTSUPP;
		}
		result = private_ioctl(file, DRM_IOCTL_AMDGPU_GEM_OP, &argument);
		if (!result && argument.op == AMDGPU_GEM_OP_GET_GEM_CREATE_INFO) {
			static_assert(sizeof(info) ==
				KB2_GPU_DRM_AMDGPU_RECORD_GEM_CREATE_INFO_SIZE);
			memcpy(output, &info, sizeof(info));
			*record_id = KB2_GPU_DRM_AMDGPU_RECORD_GEM_CREATE_INFO;
			*record_size = sizeof(info);
		}
		return result;
	}
	case KB2_GPU_DRM_AMDGPU_COMMAND_GEM_CREATE: {
		union drm_amdgpu_gem_create argument = {0};

		if (request_size != sizeof(argument.in) || deadline_ns)
			return -EINVAL;
		memcpy(&argument.in, input, sizeof(argument.in));
		if (!argument.in.bo_size)
			return -EINVAL;
		result = private_ioctl(file, DRM_IOCTL_AMDGPU_GEM_CREATE,
			&argument);
		if (!result) {
			if (!argument.out.handle)
				return -EUCLEAN;
			memcpy(output, &argument.out.handle, sizeof(u32));
			*record_id = KB2_GPU_DRM_AMDGPU_RECORD_GEM_HANDLE_RESULT;
			*record_size = KB2_GPU_DRM_AMDGPU_RECORD_GEM_HANDLE_RESULT_SIZE;
		}
		return result;
	}
	case KB2_GPU_DRM_AMDGPU_COMMAND_CONTEXT: {
		union drm_amdgpu_ctx argument = {0};
		u32 operation;

		if (request_size != sizeof(argument.in) || deadline_ns)
			return -EINVAL;
		memcpy(&argument.in, input, sizeof(argument.in));
		operation = argument.in.op;
		if ((operation < AMDGPU_CTX_OP_ALLOC_CTX ||
		     operation > AMDGPU_CTX_OP_QUERY_STATE2) || argument.in.flags ||
		    (operation == AMDGPU_CTX_OP_ALLOC_CTX && argument.in.ctx_id) ||
		    (operation != AMDGPU_CTX_OP_ALLOC_CTX && !argument.in.ctx_id))
			return -EINVAL;
		result = private_ioctl(file, DRM_IOCTL_AMDGPU_CTX, &argument);
		if (!result) {
			u32 context = operation == AMDGPU_CTX_OP_ALLOC_CTX ?
				argument.out.alloc.ctx_id : 0;
			if (operation == AMDGPU_CTX_OP_ALLOC_CTX && !context)
				return -EUCLEAN;
			memcpy(output, &operation, sizeof(operation));
			memcpy(output + 4, &context, sizeof(context));
			if (operation == AMDGPU_CTX_OP_QUERY_STATE ||
			    operation == AMDGPU_CTX_OP_QUERY_STATE2) {
				memcpy(output + 8, &argument.out.state.flags, sizeof(u64));
				memcpy(output + 16, &argument.out.state.hangs, sizeof(u32));
				memcpy(output + 20, &argument.out.state.reset_status, sizeof(u32));
			}
			*record_id = KB2_GPU_DRM_AMDGPU_RECORD_CONTEXT_RESULT;
			*record_size = KB2_GPU_DRM_AMDGPU_RECORD_CONTEXT_RESULT_SIZE;
		}
		return result;
	}
	case KB2_GPU_DRM_AMDGPU_COMMAND_GEM_METADATA: {
		struct drm_amdgpu_gem_metadata argument = {0};
		u32 bytes;
		if (request_size != KB2_GPU_DRM_AMDGPU_RECORD_GEM_METADATA_REQUEST_SIZE ||
		    record_capacity < KB2_GPU_DRM_AMDGPU_RECORD_GEM_METADATA_RESULT_SIZE ||
		    deadline_ns) return -EINVAL;
		memcpy(&argument.handle, input, sizeof(u32));
		memcpy(&argument.op, input + 4, sizeof(u32));
		memcpy(&argument.data.flags, input + 8, sizeof(u64));
		memcpy(&argument.data.tiling_info, input + 16, sizeof(u64));
		memcpy(&bytes, input + 24, sizeof(u32));
		if (!argument.handle || argument.data.flags ||
		    (argument.op != AMDGPU_GEM_METADATA_OP_SET_METADATA &&
		     argument.op != AMDGPU_GEM_METADATA_OP_GET_METADATA) ||
		    bytes > sizeof(argument.data.data) || input[28] || input[29] ||
		    input[30] || input[31]) return -EINVAL;
		argument.data.data_size_bytes = bytes;
		if (argument.op == AMDGPU_GEM_METADATA_OP_SET_METADATA)
			memcpy(argument.data.data, input + 32, bytes);
		result = private_ioctl(file, DRM_IOCTL_AMDGPU_GEM_METADATA, &argument);
		if (!result) {
			bytes = argument.data.data_size_bytes;
			if (bytes > sizeof(argument.data.data)) return -EPROTO;
			memcpy(output, &argument.data.flags, sizeof(u64));
			memcpy(output + 8, &argument.data.tiling_info, sizeof(u64));
			memcpy(output + 16, &bytes, sizeof(u32));
			memcpy(output + 24, argument.data.data, bytes);
			*record_id = KB2_GPU_DRM_AMDGPU_RECORD_GEM_METADATA_RESULT;
			*record_size = KB2_GPU_DRM_AMDGPU_RECORD_GEM_METADATA_RESULT_SIZE;
		}
		return result;
	}
	case KB2_GPU_DRM_AMDGPU_COMMAND_GEM_WAIT_IDLE: {
		union drm_amdgpu_gem_wait_idle argument = {0};
		if (request_size != KB2_GPU_DRM_AMDGPU_RECORD_GEM_WAIT_IDLE_REQUEST_SIZE)
			return -EINVAL;
		memcpy(&argument.in.handle, input, sizeof(u32));
		memcpy(&argument.in.flags, input + 4, sizeof(u32));
		if (!argument.in.handle || argument.in.flags) return -EINVAL;
		argument.in.timeout = file_deadline(file, deadline_ns);
		result = private_ioctl(file, DRM_IOCTL_AMDGPU_GEM_WAIT_IDLE, &argument);
		if (!result) {
			memcpy(output, &argument.out.status, sizeof(u32));
			memcpy(output + 4, &argument.out.domain, sizeof(u32));
			*record_id = KB2_GPU_DRM_AMDGPU_RECORD_GEM_WAIT_IDLE_RESULT;
			*record_size = KB2_GPU_DRM_AMDGPU_RECORD_GEM_WAIT_IDLE_RESULT_SIZE;
		}
		return result;
	}
	case KB2_GPU_DRM_AMDGPU_COMMAND_GEM_VA: {
		struct drm_amdgpu_gem_va argument = {0};

		if (request_size != KB2_GPU_DRM_AMDGPU_RECORD_GEM_VA_REQUEST_SIZE ||
		    deadline_ns)
			return -EINVAL;
		memcpy(&argument.handle, input, sizeof(u32));
		memcpy(&argument.operation, input + 4, sizeof(u32));
		memcpy(&argument.flags, input + 8, sizeof(u32));
		memcpy(&argument.va_address, input + 16, sizeof(u64));
		memcpy(&argument.offset_in_bo, input + 24, sizeof(u64));
		memcpy(&argument.map_size, input + 32, sizeof(u64));
		if (input[12] || input[13] || input[14] || input[15] ||
		    argument.vm_timeline_point || argument.vm_timeline_syncobj_out ||
		    argument.num_syncobj_handles || argument.input_fence_syncobj_handles ||
		    !argument.va_address || !argument.map_size)
			return -EINVAL;
		return private_ioctl(file, DRM_IOCTL_AMDGPU_GEM_VA, &argument);
	}
	case KB2_GPU_DRM_AMDGPU_COMMAND_WAIT_CS: {
		union drm_amdgpu_wait_cs argument = {0};
		u32 busy;

		if (request_size != KB2_GPU_DRM_AMDGPU_RECORD_WAIT_CS_REQUEST_SIZE ||
		    !deadline_ns || deadline_ns > S64_MAX)
			return -EINVAL;
		memcpy(&argument.in.handle, input, sizeof(u64));
		argument.in.timeout = file_deadline(file, deadline_ns);
		memcpy(&argument.in.ip_type, input + 8, sizeof(u32) * 4);
		result = private_ioctl(file, DRM_IOCTL_AMDGPU_WAIT_CS, &argument);
		if (!result) {
			if (argument.out.status > 1)
				return -EUCLEAN;
			busy = argument.out.status;
			memcpy(output, &busy, sizeof(busy));
			*record_id = KB2_GPU_DRM_AMDGPU_RECORD_WAIT_STATUS_RESULT;
			*record_size = KB2_GPU_DRM_AMDGPU_RECORD_WAIT_STATUS_RESULT_SIZE;
		}
		return result;
	}
	case KB2_GPU_DRM_AMDGPU_COMMAND_VM: {
		union drm_amdgpu_vm argument = {0};

		if (request_size != sizeof(argument.in) || deadline_ns)
			return -EINVAL;
		memcpy(&argument.in, input, sizeof(argument.in));
		if ((argument.in.op != AMDGPU_VM_OP_RESERVE_VMID &&
		     argument.in.op != AMDGPU_VM_OP_UNRESERVE_VMID) ||
		    argument.in.flags)
			return -EINVAL;
		result = private_ioctl(file, DRM_IOCTL_AMDGPU_VM, &argument);
		if (!result) {
			memcpy(output, &argument.out.flags, sizeof(u64));
			*record_id = KB2_GPU_DRM_AMDGPU_RECORD_VM_RESULT;
			*record_size = KB2_GPU_DRM_AMDGPU_RECORD_VM_RESULT_SIZE;
		}
		return result;
	}
	default:
		return -EOPNOTSUPP;
	}
}

static int amdgpu_sensor(struct kobox_linux_drm_file *file, u32 type,
			 u32 *value)
{
	u32 sensor_value = 0;
	struct drm_amdgpu_info argument = {
		.return_pointer = (u64)(unsigned long)&sensor_value,
		.return_size = sizeof(sensor_value),
		.query = AMDGPU_INFO_SENSOR,
		.sensor_info.type = type,
	};
	int result;

	if (!value)
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	result = private_ioctl(file, DRM_IOCTL_AMDGPU_INFO, &argument);
	if (!result)
		*value = sensor_value;
	return result;
}

int kobox_linux_drm_amdgpu_temperature(struct kobox_linux_drm_file *file,
					  u32 *millidegrees)
{
	return amdgpu_sensor(file, AMDGPU_INFO_SENSOR_GPU_TEMP, millidegrees);
}

int kobox_linux_drm_amdgpu_average_power(struct kobox_linux_drm_file *file,
					    u32 *watts)
{
	/* Upstream falls back to input power on older ASICs; SMU 14.0.2 itself
	 * implements average socket power, not the input-power sensor. */
	return amdgpu_sensor(file, AMDGPU_INFO_SENSOR_GPU_AVG_POWER, watts);
}

int kobox_linux_drm_set_client_cap(struct kobox_linux_drm_file *file,
				    u64 capability, u64 value)
{
	struct drm_set_client_cap argument = {
		.capability = capability,
		.value = value,
	};
	int result = check_owner(file);

	return result ?: private_ioctl(file, DRM_IOCTL_SET_CLIENT_CAP, &argument);
}

int kobox_linux_drm_get_magic(struct kobox_linux_drm_file *file, u32 *magic)
{
	struct drm_auth argument = {};
	int result = check_owner(file);

	if (!magic)
		return -EINVAL;
	result = result ?: private_ioctl(file, DRM_IOCTL_GET_MAGIC, &argument);
	if (!result)
		*magic = argument.magic;
	return result;
}

int kobox_linux_drm_get_client(struct kobox_linux_drm_file *file, s32 index,
			      struct kobox_linux_drm_client *client)
{
	struct drm_client argument = { .idx = index };
	int result;

	if (!client)
		return -EINVAL;
	result = check_owner(file);
	result = result ?: private_ioctl(file, DRM_IOCTL_GET_CLIENT, &argument);
	if (!result) {
		client->authenticated = argument.auth;
		client->process_id = argument.pid;
		client->user_id = argument.uid;
		client->magic = argument.magic;
		client->ioctl_count = argument.iocs;
	}
	return result;
}

int kobox_linux_drm_auth_magic(struct kobox_linux_drm_file *file, u32 magic)
{
	struct drm_auth argument = { .magic = magic };
	int result = check_owner(file);

	return result ?: private_ioctl(file, DRM_IOCTL_AUTH_MAGIC, &argument);
}

int kobox_linux_drm_wait_vblank(struct kobox_linux_drm_file *file,
		u32 type, u32 sequence, u64 event_token,
		struct kobox_linux_drm_vblank *out)
{
	union drm_wait_vblank argument = {
		.request = {.type = type, .sequence = sequence,
			.signal = event_token},
	};
	u64 seconds;
	int result;

	if (!out)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_WAIT_VBLANK, &argument);
	if (result)
		return result;
	out->type = argument.reply.type;
	out->sequence = argument.reply.sequence;
	/* EVENT returns a queued event, not a timestamp. The request's signal
	 * token still occupies the reply union's timeval storage. */
	if (type & _DRM_VBLANK_EVENT) {
		out->timestamp_ns = 0;
		return 0;
	}
	if (argument.reply.tval_sec < 0 || argument.reply.tval_usec < 0 ||
	    argument.reply.tval_usec >= 1000000)
		return -EUCLEAN;
	seconds = argument.reply.tval_sec;
	if (seconds > (U64_MAX - (u64)argument.reply.tval_usec * 1000ULL) /
		1000000000ULL)
		return -EOVERFLOW;
	out->timestamp_ns = seconds * 1000000000ULL +
		(u64)argument.reply.tval_usec * 1000ULL;
	return file_timestamp(file, out->timestamp_ns, &out->timestamp_ns);
}

int kobox_linux_drm_crtc_get_sequence(struct kobox_linux_drm_file *file,
		u32 crtc_id, struct kobox_linux_drm_crtc_sequence *out)
{
	struct drm_crtc_get_sequence argument = {.crtc_id = crtc_id};
	int result;

	if (!crtc_id || !out)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_CRTC_GET_SEQUENCE, &argument);
	if (result)
		return result;
	if (argument.active > 1 || argument.sequence_ns < 0)
		return -EUCLEAN;
	out->active = argument.active;
	out->sequence = argument.sequence;
	out->timestamp_ns = argument.sequence_ns;
	return file_timestamp(file, out->timestamp_ns, &out->timestamp_ns);
}

int kobox_linux_drm_crtc_queue_sequence(struct kobox_linux_drm_file *file,
		u32 crtc_id, u32 flags, u64 sequence, u64 event_token,
		u64 *actual_sequence)
{
	struct drm_crtc_queue_sequence argument = {
		.crtc_id = crtc_id, .flags = flags,
		.sequence = sequence, .user_data = event_token,
	};
	int result;

	if (!crtc_id || !actual_sequence ||
	    (flags & ~(DRM_CRTC_SEQUENCE_RELATIVE |
		DRM_CRTC_SEQUENCE_NEXT_ON_MISS)))
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_CRTC_QUEUE_SEQUENCE,
			&argument);
	if (!result)
		*actual_sequence = argument.sequence;
	return result;
}

int kobox_linux_drm_gamma(struct kobox_linux_drm_file *file, bool set,
		u32 crtc_id, u32 count, u16 *red, u16 *green, u16 *blue)
{
	struct drm_mode_crtc_lut argument = {
		.crtc_id = crtc_id,
		.gamma_size = count,
		.red = (uintptr_t)red,
		.green = (uintptr_t)green,
		.blue = (uintptr_t)blue,
	};
	int result;

	if (!crtc_id || !count || count > 65536 || !red || !green || !blue)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file,
			set ? DRM_IOCTL_MODE_SETGAMMA : DRM_IOCTL_MODE_GETGAMMA,
			&argument);
	return result;
}

int kobox_linux_drm_master(struct kobox_linux_drm_file *file, bool acquire)
{
	int result = check_owner(file);

	return result ?: private_ioctl(file,
		acquire ? DRM_IOCTL_SET_MASTER : DRM_IOCTL_DROP_MASTER, NULL);
}

int kobox_linux_drm_resources(struct kobox_linux_drm_file *file,
		u32 *fbs, size_t fb_capacity, u32 *crtcs, size_t crtc_capacity,
		u32 *connectors, size_t connector_capacity,
		u32 *encoders, size_t encoder_capacity,
		struct kobox_linux_drm_resources *out)
{
	struct drm_mode_card_res argument = {
		.fb_id_ptr = (uintptr_t)fbs,
		.crtc_id_ptr = (uintptr_t)crtcs,
		.connector_id_ptr = (uintptr_t)connectors,
		.encoder_id_ptr = (uintptr_t)encoders,
		.count_fbs = fb_capacity,
		.count_crtcs = crtc_capacity,
		.count_connectors = connector_capacity,
		.count_encoders = encoder_capacity,
	};
	int result;

	if (!out || (!fbs && fb_capacity) || (!crtcs && crtc_capacity) ||
	    (!connectors && connector_capacity) || (!encoders && encoder_capacity) ||
	    fb_capacity > U32_MAX || crtc_capacity > U32_MAX ||
	    connector_capacity > U32_MAX || encoder_capacity > U32_MAX)
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	result = private_ioctl(file, DRM_IOCTL_MODE_GETRESOURCES, &argument);
	if (!result)
		*out = (struct kobox_linux_drm_resources) {
			.fb_count = argument.count_fbs,
			.crtc_count = argument.count_crtcs,
			.connector_count = argument.count_connectors,
			.encoder_count = argument.count_encoders,
			.min_width = argument.min_width,
			.max_width = argument.max_width,
			.min_height = argument.min_height,
			.max_height = argument.max_height,
		};
	return result;
}

int kobox_linux_drm_connector(struct kobox_linux_drm_file *file,
		u32 connector_id,
		struct kobox_linux_drm_mode *modes, size_t mode_capacity,
		struct kobox_linux_drm_property_value *properties,
		size_t property_capacity,
		u32 *encoders, size_t encoder_capacity,
		struct kobox_linux_drm_connector *out)
{
	u32 *property_ids = NULL;
	u64 *property_values = NULL;
	struct drm_mode_get_connector argument;
	size_t index;
	int result;

	static_assert(sizeof(struct kobox_linux_drm_mode) ==
		      sizeof(struct drm_mode_modeinfo));
	static_assert(offsetof(struct kobox_linux_drm_mode, name) ==
		      offsetof(struct drm_mode_modeinfo, name));
	if (!connector_id || !out || (!modes && mode_capacity) ||
	    (!properties && property_capacity) || (!encoders && encoder_capacity) ||
	    mode_capacity > U32_MAX || property_capacity > U32_MAX ||
	    encoder_capacity > U32_MAX)
		return -EINVAL;
	if (property_capacity) {
		property_ids = kcalloc(property_capacity, sizeof(*property_ids),
			GFP_KERNEL);
		property_values = kcalloc(property_capacity,
			sizeof(*property_values), GFP_KERNEL);
		if (!property_ids || !property_values) {
			result = -ENOMEM;
			goto done;
		}
	}
	argument = (struct drm_mode_get_connector) {
		.encoders_ptr = (uintptr_t)encoders,
		.modes_ptr = (uintptr_t)modes,
		.props_ptr = (uintptr_t)property_ids,
		.prop_values_ptr = (uintptr_t)property_values,
		.count_modes = mode_capacity,
		.count_props = property_capacity,
		.count_encoders = encoder_capacity,
		.connector_id = connector_id,
	};
	result = check_owner(file);
	if (result)
		goto done;
	result = private_ioctl(file, DRM_IOCTL_MODE_GETCONNECTOR, &argument);
	if (result)
		goto done;
	for (index = 0; index < property_capacity; index++)
		properties[index] = (struct kobox_linux_drm_property_value) {
			.property_id = property_ids[index],
			.value = property_values[index],
		};
	*out = (struct kobox_linux_drm_connector) {
		.encoder_id = argument.encoder_id,
		.connector_id = argument.connector_id,
		.connector_type = argument.connector_type,
		.connector_type_id = argument.connector_type_id,
		.connection = argument.connection,
		.width_mm = argument.mm_width,
		.height_mm = argument.mm_height,
		.subpixel = argument.subpixel,
		.mode_count = argument.count_modes,
		.property_count = argument.count_props,
		.encoder_count = argument.count_encoders,
	};
done:
	kfree(property_values);
	kfree(property_ids);
	return result;
}

int kobox_linux_drm_encoder(struct kobox_linux_drm_file *file,
		u32 encoder_id, struct kobox_linux_drm_encoder *out)
{
	struct drm_mode_get_encoder argument = {.encoder_id = encoder_id};
	int result;

	if (!encoder_id || !out)
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	result = private_ioctl(file, DRM_IOCTL_MODE_GETENCODER, &argument);
	if (!result)
		*out = (struct kobox_linux_drm_encoder) {
			.encoder_id = argument.encoder_id,
			.encoder_type = argument.encoder_type,
			.crtc_id = argument.crtc_id,
			.possible_crtcs = argument.possible_crtcs,
			.possible_clones = argument.possible_clones,
		};
	return result;
}

int kobox_linux_drm_get_crtc(struct kobox_linux_drm_file *file,
		u32 crtc_id, struct kobox_linux_drm_crtc *out)
{
	struct drm_mode_crtc argument = {.crtc_id = crtc_id};
	int result;

	static_assert(sizeof(struct kobox_linux_drm_mode) ==
		      sizeof(struct drm_mode_modeinfo));
	if (!crtc_id || !out)
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	result = private_ioctl(file, DRM_IOCTL_MODE_GETCRTC, &argument);
	if (!result) {
		*out = (struct kobox_linux_drm_crtc) {
			.crtc_id = argument.crtc_id,
			.fb_id = argument.fb_id,
			.x = argument.x,
			.y = argument.y,
			.gamma_size = argument.gamma_size,
			.mode_valid = argument.mode_valid,
		};
		memcpy(&out->mode, &argument.mode, sizeof(out->mode));
	}
	return result;
}

int kobox_linux_drm_set_crtc(struct kobox_linux_drm_file *file,
		u32 crtc_id, u32 fb_id, u32 x, u32 y,
		const u32 *connectors, size_t connector_count,
		const struct kobox_linux_drm_mode *mode)
{
	struct drm_mode_crtc argument = {
		.set_connectors_ptr = (uintptr_t)connectors,
		.count_connectors = connector_count,
		.crtc_id = crtc_id,
		.fb_id = fb_id,
		.x = x,
		.y = y,
		.mode_valid = !!mode,
	};
	int result;

	static_assert(sizeof(struct kobox_linux_drm_mode) ==
		      sizeof(struct drm_mode_modeinfo));
	if (!crtc_id || connector_count > U32_MAX ||
	    (!!connector_count != !!connectors))
		return -EINVAL;
	if (mode)
		memcpy(&argument.mode, mode, sizeof(argument.mode));
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_SETCRTC, &argument);
	return result;
}

int kobox_linux_drm_page_flip(struct kobox_linux_drm_file *file,
		u32 crtc_id, u32 fb_id, u32 flags, u32 sequence,
		u64 event_token)
{
	struct drm_mode_crtc_page_flip argument = {
		.crtc_id = crtc_id,
		.fb_id = fb_id,
		.flags = flags,
		.reserved = sequence,
		.user_data = event_token,
	};
	u32 target = flags & DRM_MODE_PAGE_FLIP_TARGET;
	int result;

	if (!crtc_id || !fb_id ||
	    (flags & ~(DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_PAGE_FLIP_ASYNC |
		DRM_MODE_PAGE_FLIP_TARGET)) ||
	    target == DRM_MODE_PAGE_FLIP_TARGET || (!target && sequence) ||
	    (!(flags & DRM_MODE_PAGE_FLIP_EVENT) && event_token))
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_PAGE_FLIP, &argument);
	return result;
}

int kobox_linux_drm_set_plane(struct kobox_linux_drm_file *file,
		const struct kobox_linux_drm_plane_set *plane)
{
	struct drm_mode_set_plane argument;
	int result;

	if (!plane || !plane->plane_id || plane->flags)
		return -EINVAL;
	argument = (struct drm_mode_set_plane) {
		.plane_id = plane->plane_id,
		.crtc_id = plane->crtc_id,
		.fb_id = plane->fb_id,
		.flags = plane->flags,
		.crtc_x = plane->crtc_x,
		.crtc_y = plane->crtc_y,
		.crtc_w = plane->crtc_width,
		.crtc_h = plane->crtc_height,
		.src_x = plane->source_x,
		.src_y = plane->source_y,
		.src_w = plane->source_width,
		.src_h = plane->source_height,
	};
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_SETPLANE, &argument);
	return result;
}

int kobox_linux_drm_cursor(struct kobox_linux_drm_file *file,
		const struct kobox_linux_drm_cursor *cursor)
{
	struct drm_mode_cursor2 argument;
	int result;

	if (!cursor)
		return -EINVAL;
	argument = (struct drm_mode_cursor2) {
		.flags = cursor->flags,
		.crtc_id = cursor->crtc_id,
		.x = cursor->x, .y = cursor->y,
		.width = cursor->width, .height = cursor->height,
		.handle = cursor->handle,
		.hot_x = cursor->hot_x, .hot_y = cursor->hot_y,
	};
	/* Keep DRM's master/lease, GEM ownership and device checks intact.
	 * Legacy CURSOR has the same semantics with a zero hotspot. */
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_CURSOR2, &argument);
	return result;
}

int kobox_linux_drm_dirty_fb(struct kobox_linux_drm_file *file,
		u32 fb_id, u32 flags, u32 color,
		const struct kobox_linux_drm_rectangle *rectangles,
		size_t rectangle_count)
{
	struct drm_mode_fb_dirty_cmd argument = {
		.fb_id = fb_id,
		.flags = flags,
		.color = color,
		.num_clips = rectangle_count,
	};
	struct drm_clip_rect *clips = NULL;
	int result;

	if (flags & ~DRM_MODE_FB_DIRTY_FLAGS ||
	    rectangle_count > DRM_MODE_FB_DIRTY_MAX_CLIPS ||
	    (!!rectangle_count != !!rectangles) ||
	    ((flags & DRM_MODE_FB_DIRTY_ANNOTATE_COPY) &&
	     (rectangle_count & 1)))
		return -EINVAL;
	result = check_owner(file);
	if (result || !rectangle_count)
		return result ?: private_ioctl(file, DRM_IOCTL_MODE_DIRTYFB,
					       &argument);
	clips = kmalloc_array(rectangle_count, sizeof(*clips), GFP_KERNEL);
	if (!clips)
		return -ENOMEM;
	for (size_t index = 0; index < rectangle_count; index++) {
		const struct kobox_linux_drm_rectangle *rectangle =
			&rectangles[index];

		if (rectangle->x1 > U16_MAX || rectangle->y1 > U16_MAX ||
		    rectangle->x2 > U16_MAX || rectangle->y2 > U16_MAX) {
			result = -ERANGE;
			goto free_clips;
		}
		clips[index] = (struct drm_clip_rect) {
			.x1 = rectangle->x1,
			.y1 = rectangle->y1,
			.x2 = rectangle->x2,
			.y2 = rectangle->y2,
		};
	}
	argument.clips_ptr = (uintptr_t)clips;
	result = private_ioctl(file, DRM_IOCTL_MODE_DIRTYFB, &argument);
free_clips:
	kfree(clips);
	return result;
}

static void diagnose_backing_owners(struct drm_file *requester)
{
	struct drm_device *device = requester->minor->dev;
	struct drm_file *file;
	unsigned int files = 0;
	u64 handles = 0, render_bytes = 0, display_bytes = 0;
	u64 largest_file = 0, requester_bytes = 0;
	static unsigned int reports;

	/* Real multi-tab use exhausted the hosted RAM pool. On only the first
	 * two denials, distinguish live handle ownership from memory retained
	 * outside handle tables. Imported objects can be counted more than once:
	 * these sums describe references, not unique physical resident bytes. */
	if (reports >= 2)
		return;
	reports++;
	mutex_lock(&device->filelist_mutex);
	list_for_each_entry(file, &device->filelist, lhead) {
		struct drm_gem_object *object;
		unsigned long flags;
		u64 bytes = 0;
		int id;

		spin_lock_irqsave(&file->table_lock, flags);
		idr_for_each_entry(&file->object_idr, object, id) {
			bytes += object->size;
			handles++;
		}
		spin_unlock_irqrestore(&file->table_lock, flags);
		files++;
		if (drm_is_render_client(file))
			render_bytes += bytes;
		else
			display_bytes += bytes;
		largest_file = max(largest_file, bytes);
		if (file == requester)
			requester_bytes = bytes;
	}
	mutex_unlock(&device->filelist_mutex);
	kobox_linux_boot_diagnostic("kobox-drm: memory handle-references files=%u "
		"handles=%llu render-bytes=%llu display-bytes=%llu largest-file-bytes=%llu "
		"requester-bytes=%llu\n", files, handles, render_bytes, display_bytes,
		largest_file, requester_bytes);
}

static int admit_backing_memory(struct kobox_linux_drm_file *file, u64 bytes)
{
	struct sysinfo memory;
	struct drm_file *drm_file;
	int result = check_owner(file);

	if (result)
		return result;
	drm_file = file->guard->private_data;
	if (!drm_file || !drm_file->minor)
		return -ENODEV;
	si_meminfo(&memory);
	if (kobox_drm_memory_admit((u64)memory.freeram * memory.mem_unit,
				   bytes, drm_is_render_client(drm_file)))
		return 0;
#if KOBOX_BOOT_I915
	/* Admission runs on the sleepable owner before entering the driver ioctl.
	 * Supply the shortage, including the existing completion/metadata reserve. */
	u64 required = kobox_drm_memory_required(bytes, drm_is_render_client(drm_file));
	if (required) {
		kobox_linux_resident_ensure_free((required - 1) / PAGE_SIZE + 1);
		si_meminfo(&memory);
		if ((u64)memory.freeram * memory.mem_unit >= required)
			return 0;
	}
#endif
	kobox_linux_boot_diagnostic(
		"kobox-drm: backing admission denied bytes=%llu free-pages=%lu "
		"shmem-pages=%lu render=%u\n", bytes, memory.freeram,
		memory.sharedram, drm_is_render_client(drm_file));
	diagnose_backing_owners(drm_file);
	return -ENOMEM;
}

int kobox_linux_drm_create_dumb(struct kobox_linux_drm_file *file,
		struct kobox_linux_drm_dumb_buffer *buffer)
{
	struct drm_mode_create_dumb argument;
	u64 stride;
	int result;

	if (!buffer || !buffer->height || !buffer->width ||
	    !buffer->bits_per_pixel || buffer->handle || buffer->pitch ||
	    buffer->size)
		return -EINVAL;
	argument = (struct drm_mode_create_dumb) {
		.height = buffer->height,
		.width = buffer->width,
		.bpp = buffer->bits_per_pixel,
		.flags = buffer->flags,
	};
	/*
	 * Use wide arithmetic before admission; the driver still validates its
	 * supported formats and computes the final pitch/size.
	 */
	stride = (u64)buffer->width * DIV_ROUND_UP((u64)buffer->bits_per_pixel, 8);
	if (stride > U64_MAX / buffer->height)
		return -EINVAL;
	result = admit_backing_memory(file, stride * buffer->height);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_CREATE_DUMB, &argument);
	if (!result) {
		if (!argument.handle || !argument.pitch || !argument.size)
			return -EUCLEAN;
		buffer->handle = argument.handle;
		buffer->pitch = argument.pitch;
		buffer->size = argument.size;
	}
	return result;
}

int kobox_linux_drm_add_fb(struct kobox_linux_drm_file *file,
		struct kobox_linux_drm_fb *framebuffer)
{
	struct drm_mode_fb_cmd argument;
	int result;

	if (!framebuffer || framebuffer->fb_id || !framebuffer->width ||
	    !framebuffer->height || !framebuffer->pitch ||
	    !framebuffer->bits_per_pixel || !framebuffer->depth ||
	    !framebuffer->handle)
		return -EINVAL;
	argument = (struct drm_mode_fb_cmd) {
		.width = framebuffer->width,
		.height = framebuffer->height,
		.pitch = framebuffer->pitch,
		.bpp = framebuffer->bits_per_pixel,
		.depth = framebuffer->depth,
		.handle = framebuffer->handle,
	};
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_ADDFB, &argument);
	if (!result)
		framebuffer->fb_id = argument.fb_id;
	return result;
}

int kobox_linux_drm_close_fb(struct kobox_linux_drm_file *file, u32 fb_id)
{
	struct drm_mode_closefb argument = {.fb_id = fb_id};
	int result;

	if (!fb_id)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_CLOSEFB, &argument);
	return result;
}

int kobox_linux_drm_remove_fb(struct kobox_linux_drm_file *file, u32 fb_id)
{
	int result;

	if (!fb_id)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_RMFB, &fb_id);
	return result;
}

int kobox_linux_drm_destroy_dumb(struct kobox_linux_drm_file *file,
		u32 handle)
{
	struct drm_mode_destroy_dumb argument = {.handle = handle};
	int result;

	if (!handle)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_DESTROY_DUMB, &argument);
	return result;
}

int kobox_linux_drm_set_property(struct kobox_linux_drm_file *file,
		u32 connector_id, u32 property_id, u64 value)
{
	struct drm_mode_connector_set_property argument = {
		.connector_id = connector_id,
		.prop_id = property_id,
		.value = value,
	};
	int result;

	if (!connector_id || !property_id)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_SETPROPERTY, &argument);
	return result;
}

int kobox_linux_drm_get_fb(struct kobox_linux_drm_file *file,
		u32 fb_id, struct kobox_linux_drm_fb *out)
{
	struct drm_mode_fb_cmd argument = {.fb_id = fb_id};
	int result;

	if (!fb_id || !out)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_GETFB, &argument);
	if (!result) {
		out->fb_id = argument.fb_id;
		out->width = argument.width;
		out->height = argument.height;
		out->pitch = argument.pitch;
		out->bits_per_pixel = argument.bpp;
		out->depth = argument.depth;
		out->handle = argument.handle;
	}
	return result;
}

int kobox_linux_drm_get_fb2(struct kobox_linux_drm_file *file,
		u32 fb_id, struct kobox_linux_drm_fb2 *out)
{
	struct drm_mode_fb_cmd2 argument = {.fb_id = fb_id};
	int result;

	if (!fb_id || !out)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_GETFB2, &argument);
	if (!result) {
		out->fb_id = argument.fb_id;
		out->width = argument.width;
		out->height = argument.height;
		out->pixel_format = argument.pixel_format;
		out->flags = argument.flags;
		memcpy(out->handles, argument.handles, sizeof(out->handles));
		memcpy(out->pitches, argument.pitches, sizeof(out->pitches));
		memcpy(out->offsets, argument.offsets, sizeof(out->offsets));
		memcpy(out->modifiers, argument.modifier, sizeof(out->modifiers));
	}
	return result;
}

int kobox_linux_drm_add_fb2(struct kobox_linux_drm_file *file,
		struct kobox_linux_drm_fb2 *framebuffer)
{
	struct drm_mode_fb_cmd2 argument;
	int result;

	if (!framebuffer || framebuffer->fb_id || !framebuffer->width ||
	    !framebuffer->height || !framebuffer->pixel_format ||
	    !framebuffer->handles[0] || !framebuffer->pitches[0] ||
	    (framebuffer->flags & ~DRM_MODE_FB_MODIFIERS))
		return -EINVAL;
	memset(&argument, 0, sizeof(argument));
	argument.width = framebuffer->width;
	argument.height = framebuffer->height;
	argument.pixel_format = framebuffer->pixel_format;
	argument.flags = framebuffer->flags;
	memcpy(argument.handles, framebuffer->handles, sizeof(argument.handles));
	memcpy(argument.pitches, framebuffer->pitches, sizeof(argument.pitches));
	memcpy(argument.offsets, framebuffer->offsets, sizeof(argument.offsets));
	memcpy(argument.modifier, framebuffer->modifiers, sizeof(argument.modifier));
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_ADDFB2, &argument);
	if (!result)
		framebuffer->fb_id = argument.fb_id;
	return result;
}

/* Optional atomic properties whose values are process-local FDs or pointers
 * cannot be advertised by the scalar-only atomic bridge. Let clients select
 * implicit synchronization instead of discovering a feature we reject later. */
static int scalar_atomic_property(const char *name)
{
	return strcmp(name, "IN_FENCE_FD") && strcmp(name, "OUT_FENCE_PTR") &&
		strcmp(name, "WRITEBACK_OUT_FENCE_PTR");
}

int kobox_linux_drm_object_properties(struct kobox_linux_drm_file *file,
		u32 object_id, u32 object_type,
		struct kobox_linux_drm_property_value *properties,
		size_t property_capacity, u32 *property_count)
{
	u32 *property_ids = NULL;
	u64 *property_values = NULL;
	struct drm_mode_obj_get_properties argument = {
		.obj_id = object_id, .obj_type = object_type,
	};
	size_t total, visible = 0, index;
	int result;

	if (!object_id || !object_type || !property_count ||
	    (!properties && property_capacity) || property_capacity > U32_MAX)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &argument);
	if (result)
		return result;
	total = argument.count_props;
	if (!total) {
		*property_count = 0;
		return 0;
	}
	/* Count and fill must expose the same filtered list even when the caller
	 * requests zero or fewer entries than the underlying driver publishes. */
	property_ids = kcalloc(total, sizeof(*property_ids), GFP_KERNEL);
	property_values = kcalloc(total, sizeof(*property_values), GFP_KERNEL);
	if (!property_ids || !property_values) {
		result = -ENOMEM;
		goto done;
	}
	argument.props_ptr = (uintptr_t)property_ids;
	argument.prop_values_ptr = (uintptr_t)property_values;
	result = private_ioctl(file, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &argument);
	if (result)
		goto done;
	if (argument.count_props > total) {
		result = -EAGAIN;
		goto done;
	}
	for (index = 0; index < argument.count_props; index++) {
		struct drm_mode_get_property property = {
			.prop_id = property_ids[index],
		};

		result = private_ioctl(file, DRM_IOCTL_MODE_GETPROPERTY, &property);
		if (result)
			goto done;
		if (!scalar_atomic_property(property.name))
			continue;
		if (visible < property_capacity)
			properties[visible] = (struct kobox_linux_drm_property_value) {
				.property_id = property_ids[index],
				.value = property_values[index],
			};
		visible++;
	}
	*property_count = visible;
done:
	kfree(property_values);
	kfree(property_ids);
	return result;
}

int kobox_linux_drm_plane_resources(struct kobox_linux_drm_file *file,
		u32 *planes, size_t capacity, u32 *count)
{
	struct drm_mode_get_plane_res argument = {
		.plane_id_ptr = (uintptr_t)planes,
		.count_planes = capacity,
	};
	int result;

	if (!count || (capacity && !planes) || capacity > U32_MAX)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_GETPLANERESOURCES,
				       &argument);
	if (!result)
		*count = argument.count_planes;
	return result;
}

int kobox_linux_drm_plane(struct kobox_linux_drm_file *file, u32 plane_id,
		u32 *formats, size_t capacity, struct kobox_linux_drm_plane *out)
{
	struct drm_mode_get_plane argument = {
		.plane_id = plane_id,
		.count_format_types = capacity,
		.format_type_ptr = (uintptr_t)formats,
	};
	int result;

	if (!plane_id || !out || (capacity && !formats) || capacity > U32_MAX)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_GETPLANE, &argument);
	if (!result)
		*out = (struct kobox_linux_drm_plane) {
			.plane_id = argument.plane_id,
			.crtc_id = argument.crtc_id,
			.fb_id = argument.fb_id,
			.possible_crtcs = argument.possible_crtcs,
			.gamma_size = argument.gamma_size,
			.format_count = argument.count_format_types,
		};
	return result;
}

int kobox_linux_drm_property(struct kobox_linux_drm_file *file,
		u32 property_id, u64 *values, size_t value_capacity,
		struct kobox_linux_drm_property_enum *enums,
		size_t enum_capacity, struct kobox_linux_drm_property *out)
{
	struct drm_mode_get_property argument = {
		.prop_id = property_id,
		.values_ptr = (uintptr_t)values,
		.enum_blob_ptr = (uintptr_t)enums,
		.count_values = value_capacity,
		.count_enum_blobs = enum_capacity,
	};
	int result;

	if (!property_id || !out || (value_capacity && !values) ||
	    (enum_capacity && !enums) || value_capacity > U32_MAX ||
	    enum_capacity > U32_MAX)
		return -EINVAL;
	static_assert(sizeof(struct drm_mode_property_enum) ==
		      sizeof(struct kobox_linux_drm_property_enum));
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_GETPROPERTY, &argument);
	if (!result) {
		*out = (struct kobox_linux_drm_property) {
			.flags = argument.flags,
			.value_count = argument.count_values,
			.enum_count = argument.count_enum_blobs,
		};
		memcpy(out->name, argument.name, sizeof(out->name));
	}
	return result;
}

int kobox_linux_drm_property_blob(struct kobox_linux_drm_file *file,
		u32 blob_id, void *data, size_t capacity, u32 *required)
{
	struct drm_mode_get_blob argument = {
		.blob_id = blob_id,
		.length = capacity,
		.data = (uintptr_t)data,
	};
	int result;

	if (!blob_id || !required || (capacity && !data) || capacity > U32_MAX)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_GETPROPBLOB, &argument);
	if (!result)
		*required = argument.length;
	return result;
}

int kobox_linux_drm_create_property_blob(struct kobox_linux_drm_file *file,
		const void *data, size_t bytes, u32 *blob_id)
{
	struct drm_mode_create_blob argument = {
		.data = (uintptr_t)data,
		.length = bytes,
	};
	int result;

	if (!data || !bytes || bytes > U32_MAX || !blob_id)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_CREATEPROPBLOB,
				       &argument);
	if (!result)
		*blob_id = argument.blob_id;
	return result;
}

int kobox_linux_drm_destroy_property_blob(struct kobox_linux_drm_file *file,
		u32 blob_id)
{
	struct drm_mode_destroy_blob argument = {.blob_id = blob_id};
	int result;

	if (!blob_id)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_DESTROYPROPBLOB,
				       &argument);
	return result;
}

int kobox_linux_drm_atomic(struct kobox_linux_drm_file *file, u32 flags,
		const struct kobox_linux_drm_atomic_object *objects,
		size_t object_count,
		const struct kobox_linux_drm_atomic_property *properties,
		size_t property_count, u64 event_token)
{
	struct drm_mode_atomic argument = {.flags = flags,
		.count_objs = object_count, .user_data = event_token};
	u32 *ids = NULL, *counts = NULL, *property_ids = NULL;
	u64 *values = NULL;
	size_t index, cursor = 0;
	int result;

	/* This bridge carries values, not Linux pointers or sync-file FDs. Native
	 * DRM performs the final property, object and modeset validation. */
	if (!objects || !properties || !object_count || !property_count ||
	    object_count > 64 || property_count > 256 ||
	    (flags & ~(DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_PAGE_FLIP_ASYNC |
			 DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_NONBLOCK |
			 DRM_MODE_ATOMIC_ALLOW_MODESET)) ||
	    (!(flags & DRM_MODE_PAGE_FLIP_EVENT) && event_token))
		return -EINVAL;
	ids = kcalloc(object_count, sizeof(*ids), GFP_KERNEL);
	counts = kcalloc(object_count, sizeof(*counts), GFP_KERNEL);
	property_ids = kcalloc(property_count, sizeof(*property_ids), GFP_KERNEL);
	values = kcalloc(property_count, sizeof(*values), GFP_KERNEL);
	if (!ids || !counts || !property_ids || !values) {
		result = -ENOMEM;
		goto done;
	}
	for (index = 0; index < object_count; index++) {
		if (!objects[index].object_id || !objects[index].property_count ||
		    objects[index].first_property != cursor ||
		    objects[index].property_count > property_count - cursor) {
			result = -EINVAL;
			goto done;
		}
		ids[index] = objects[index].object_id;
		counts[index] = objects[index].property_count;
		cursor += counts[index];
	}
	if (cursor != property_count) {
		result = -EINVAL;
		goto done;
	}
	for (index = 0; index < property_count; index++) {
		struct drm_mode_get_property property = {
			.prop_id = properties[index].property_id,
		};

		if (!properties[index].property_id ||
		    (properties[index].value_kind != 1 &&
		     properties[index].value_kind != 2 &&
		     properties[index].value_kind != 3)) {
			result = -EOPNOTSUPP;
			goto done;
		}
		/* Atomic values are usually scalars, but these named properties
		 * interpret the number as a Linux pointer or FD. A fixed property ID
		 * would be wrong on a second GPU; inspect the live property instead. */
		result = check_owner(file);
		if (!result)
			result = private_ioctl(file, DRM_IOCTL_MODE_GETPROPERTY,
					       &property);
		if (result)
			goto done;
		if ((!strncmp(property.name, "IN_FENCE_FD", sizeof(property.name)) &&
		     properties[index].value != U64_MAX) ||
		    (!strncmp(property.name, "OUT_FENCE_PTR", sizeof(property.name)) &&
		     properties[index].value) ||
		    (!strncmp(property.name, "WRITEBACK_OUT_FENCE_PTR",
			      sizeof(property.name)) && properties[index].value)) {
			result = -EOPNOTSUPP;
			goto done;
		}
		property_ids[index] = properties[index].property_id;
		values[index] = properties[index].value;
	}
	argument.objs_ptr = (uintptr_t)ids;
	argument.count_props_ptr = (uintptr_t)counts;
	argument.props_ptr = (uintptr_t)property_ids;
	argument.prop_values_ptr = (uintptr_t)values;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_MODE_ATOMIC, &argument);
done:
	kfree(values);
	kfree(property_ids);
	kfree(counts);
	kfree(ids);
	return result;
}

int kobox_linux_drm_poll_events(struct kobox_linux_drm_file *file,
				u32 requested, u32 *ready)
{
	__poll_t mask;
	int result;

	if (!ready || (requested & ~1U))
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	mask = vfs_poll(file->guard, NULL);
	*ready = requested && (mask & (EPOLLIN | EPOLLRDNORM));
	return 0;
}

static int event_timestamp(struct kobox_linux_drm_file *file, void *data)
{
	struct drm_event header;
	u64 timestamp;
	int result;

	memcpy(&header, data, sizeof(header));
	if (header.type == DRM_EVENT_VBLANK ||
	    header.type == DRM_EVENT_FLIP_COMPLETE) {
		struct drm_event_vblank event;

		if (header.length != sizeof(event))
			return -EUCLEAN;
		memcpy(&event, data, sizeof(event));
		if (event.tv_usec >= USEC_PER_SEC)
			return -EUCLEAN;
		timestamp = (u64)event.tv_sec * NSEC_PER_SEC +
			(u64)event.tv_usec * NSEC_PER_USEC;
		result = file_timestamp(file, timestamp, &timestamp);
		if (result || timestamp / NSEC_PER_SEC > U32_MAX)
			return result ?: -EOVERFLOW;
		event.tv_sec = timestamp / NSEC_PER_SEC;
		event.tv_usec = (timestamp % NSEC_PER_SEC) / NSEC_PER_USEC;
		memcpy(data, &event, sizeof(event));
	} else if (header.type == DRM_EVENT_CRTC_SEQUENCE) {
		struct drm_event_crtc_sequence event;

		if (header.length != sizeof(event))
			return -EUCLEAN;
		memcpy(&event, data, sizeof(event));
		if (event.time_ns < 0)
			return -EUCLEAN;
		result = file_timestamp(file, event.time_ns, &timestamp);
		if (result || timestamp > S64_MAX)
			return result ?: -EOVERFLOW;
		event.time_ns = timestamp;
		memcpy(data, &event, sizeof(event));
	}
	return 0;
}

int kobox_linux_drm_read_events(struct kobox_linux_drm_file *file,
				void *output, size_t capacity, size_t *bytes)
{
	struct drm_file *drm_file;
	struct drm_device *device;
	size_t copied = 0;
	int result;

	if (!output || !capacity || !bytes)
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	drm_file = file->guard->private_data;
	device = drm_file->minor->dev;
	result = mutex_lock_interruptible(&drm_file->event_read_lock);
	if (result)
		return result;
	for (;;) {
		struct drm_pending_event *event = NULL;
		unsigned int length;

		spin_lock_irq(&device->event_lock);
		if (!list_empty(&drm_file->event_list)) {
			event = list_first_entry(&drm_file->event_list,
				struct drm_pending_event, link);
			drm_file->event_space += event->event->length;
			list_del(&event->link);
		}
		spin_unlock_irq(&device->event_lock);
		if (!event)
			break;
		length = event->event->length;
		if (length > capacity - copied) {
			spin_lock_irq(&device->event_lock);
			drm_file->event_space -= length;
			list_add(&event->link, &drm_file->event_list);
			spin_unlock_irq(&device->event_lock);
			wake_up_interruptible_poll(&drm_file->event_wait,
				EPOLLIN | EPOLLRDNORM);
			break;
		}
		memcpy((u8 *)output + copied, event->event, length);
		/* Translate the private copy, not Linux's queued event. Query and
		 * completion timestamps must use the same epoch for Present/GLX. */
		result = event_timestamp(file, (u8 *)output + copied);
		if (result) {
			kfree(event);
			break;
		}
		copied += length;
		kfree(event);
	}
	mutex_unlock(&drm_file->event_read_lock);
	*bytes = copied;
	return result;
}

/* Driver-private handlers receive only fully decoded, private kernel buffers.
 * Keep the real DRM permission, unplug and module-lifetime checks by entering
 * through the installed file operation. */
static int virtgpu_ioctl(struct kobox_linux_drm_file *file, unsigned int command,
			 void *argument)
{
	struct drm_file *drm_file;
	struct drm_device *device;
	int result = check_owner(file);

	if (result)
		return result;
	drm_file = file->guard->private_data;
	device = drm_file->minor->dev;
	if (!device->driver || strcmp(device->driver->name, "virtio_gpu"))
		return -ENODEV;
	/* command is selected only by the fixed typed wrappers below.  Enter via
	 * the installed file operation so module lifetime, descriptor lookup,
	 * permission checks and unplug handling stay on the normal DRM path. */
	return private_ioctl(file, command, argument);
}

int kobox_linux_drm_gem_close(struct kobox_linux_drm_file *file, u32 handle)
{
	struct drm_gem_close argument = {.handle = handle};

	if (!handle)
		return -EINVAL;
	/* This fixed typed call deliberately retains the upstream core ioctl table,
	 * feature and DRM_RENDER_ALLOW permission path. */
	return check_owner(file) ?: private_ioctl(file, DRM_IOCTL_GEM_CLOSE,
							 &argument);
}

int kobox_linux_drm_prime_export(struct kobox_linux_drm_file *file,
				 u32 handle, u32 flags, int *dma_fd)
{
	struct drm_prime_handle argument = {
		.handle = handle, .flags = flags, .fd = -1,
	};
	int result;

	if (!handle || !dma_fd || (flags & ~(DRM_CLOEXEC | DRM_RDWR)))
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_PRIME_HANDLE_TO_FD, &argument);
	if (!result) {
		if (argument.fd < 0)
			return -EUCLEAN;
		*dma_fd = argument.fd;
	}
	return result;
}

int kobox_linux_drm_prime_import(struct kobox_linux_drm_file *file,
				 int dma_fd, u32 *handle)
{
	struct drm_prime_handle argument = {.fd = dma_fd};
	int result;

	if (dma_fd < 0 || !handle)
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_PRIME_FD_TO_HANDLE, &argument);
	if (!result) {
		if (!argument.handle)
			return -EUCLEAN;
		*handle = argument.handle;
	}
	return result;
}

static int decode_handles(const void *bytes, size_t count, u32 **handles_out)
{
	const u8 *encoded = bytes;
	u32 *handles;
	size_t index;

	if (!handles_out || !bytes || !count || count > 65536 ||
	    count > SIZE_MAX / sizeof(*handles))
		return -EINVAL;
	handles = kvmalloc_array(count, sizeof(*handles), GFP_KERNEL);
	if (!handles)
		return -ENOMEM;
	for (index = 0; index < count; index++) {
		const u8 *value = encoded + index * sizeof(*handles);

		handles[index] = value[0] | (u32)value[1] << 8 |
			(u32)value[2] << 16 | (u32)value[3] << 24;
		if (!handles[index]) {
			kvfree(handles);
			return -EINVAL;
		}
	}
	*handles_out = handles;
	return 0;
}

static int decode_exec_syncobjs(const void *bytes, size_t count, bool output,
				struct drm_virtgpu_execbuffer_syncobj **out)
{
	const u8 *encoded = bytes;
	struct drm_virtgpu_execbuffer_syncobj *syncobjs;
	size_t index;

	if (!out || !bytes || !count || count > 65536 ||
	    count > SIZE_MAX / sizeof(*syncobjs))
		return -EINVAL;
	syncobjs = kvmalloc_array(count, sizeof(*syncobjs), GFP_KERNEL);
	if (!syncobjs)
		return -ENOMEM;
	for (index = 0; index < count; index++) {
		const u8 *value = encoded + index * 16;
		u32 handle = value[0] | (u32)value[1] << 8 |
			(u32)value[2] << 16 | (u32)value[3] << 24;
		u32 flags = value[4] | (u32)value[5] << 8 |
			(u32)value[6] << 16 | (u32)value[7] << 24;
		u64 point = value[8] | (u64)value[9] << 8 |
			(u64)value[10] << 16 | (u64)value[11] << 24 |
			(u64)value[12] << 32 | (u64)value[13] << 40 |
			(u64)value[14] << 48 | (u64)value[15] << 56;

		if (!handle || (output ? flags != 0 :
			(flags & ~VIRTGPU_EXECBUF_SYNCOBJ_FLAGS))) {
			kvfree(syncobjs);
			return -EINVAL;
		}
		syncobjs[index] = (struct drm_virtgpu_execbuffer_syncobj) {
			.handle = handle, .flags = flags, .point = point,
		};
	}
	*out = syncobjs;
	return 0;
}

int kobox_linux_drm_syncobj_export_file(struct kobox_linux_drm_file *file,
    u32 handle, int *internal_fd)
{
    struct drm_syncobj_handle argument = {
        .handle=handle, .flags=DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd=-1,
    };
    int error;
    if(!handle || !internal_fd) return -EINVAL;
    error=check_owner(file);
    if(!error) error=private_ioctl(file,DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD,&argument);
    if(!error) {
        if(argument.fd<0) return -EPROTO;
        *internal_fd=argument.fd;
    }
    return error;
}

int kobox_linux_drm_syncobj_import_file(struct kobox_linux_drm_file *file,
    u32 handle, int internal_fd)
{
    struct drm_syncobj_handle argument = {
        .handle=handle, .flags=DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE,
        .fd=internal_fd,
    };
    int error;
    if(!handle || internal_fd<0) return -EINVAL;
    error=check_owner(file);
    return error ? error : private_ioctl(file,DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE,&argument);
}

static int dmabuf_file_ioctl(int internal_fd, unsigned int command, void *argument)
{
    struct pt_regs regs = {.di=internal_fd, .si=command, .dx=(unsigned long)argument};
    int error;
    if(!valid_context()) return -EPERM;
    if(internal_fd<0) return -EINVAL;
    error=__x64_sys_ioctl(&regs);
    task_work_run();
    return error;
}

int kobox_linux_drm_dmabuf_export_file(int internal_fd, u32 flags, int *sync_fd)
{
    struct dma_buf_export_sync_file argument = {.flags=flags, .fd=-1};
    int error;
    if(!sync_fd || !flags || (flags & ~DMA_BUF_SYNC_RW)) return -EINVAL;
    error=dmabuf_file_ioctl(internal_fd,DMA_BUF_IOCTL_EXPORT_SYNC_FILE,&argument);
    if(!error) {
        if(argument.fd<0) return -EPROTO;
        *sync_fd=argument.fd;
    }
    return error;
}

int kobox_linux_drm_dmabuf_import_file(int internal_fd, u32 flags, int sync_fd)
{
    struct dma_buf_import_sync_file argument = {.flags=flags, .fd=sync_fd};
    if(sync_fd<0 || !flags || (flags & ~DMA_BUF_SYNC_RW)) return -EINVAL;
    return dmabuf_file_ioctl(internal_fd,DMA_BUF_IOCTL_IMPORT_SYNC_FILE,&argument);
}

int kobox_linux_drm_syncobj_create(struct kobox_linux_drm_file *file,
					 u32 flags, u32 *handle)
{
	struct drm_syncobj_create argument = {.flags = flags};
	int result;

	if (!handle || (flags & ~DRM_SYNCOBJ_CREATE_SIGNALED))
		return -EINVAL;
	result = check_owner(file);
	if (!result)
		result = private_ioctl(file, DRM_IOCTL_SYNCOBJ_CREATE, &argument);
	if (!result) {
		if (!argument.handle)
			return -EUCLEAN;
		*handle = argument.handle;
	}
	return result;
}

int kobox_linux_drm_syncobj_destroy(struct kobox_linux_drm_file *file,
					  u32 handle)
{
	struct drm_syncobj_destroy argument = {.handle = handle};

	if (!handle)
		return -EINVAL;
	return check_owner(file) ?: private_ioctl(file,
		DRM_IOCTL_SYNCOBJ_DESTROY, &argument);
}

int kobox_linux_drm_syncobj_wait(struct kobox_linux_drm_file *file,
				       const void *handle_bytes, size_t handle_count,
				       s64 timeout_nsec, u32 flags,
				       u64 fence_deadline_ns, u32 *first_signaled)
{
	struct drm_syncobj_wait argument = {
		.timeout_nsec = timeout_nsec,
		.count_handles = handle_count,
		.flags = flags,
		.deadline_nsec = fence_deadline_ns,
	};
	u32 single_handle;
	u32 *handles = NULL;
	int result;

	if (!first_signaled || handle_count > U32_MAX || (flags & ~15U) ||
	    (!(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE) && fence_deadline_ns))
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	argument.timeout_nsec = file_deadline(file, timeout_nsec);
	argument.deadline_nsec = file_deadline(file, fence_deadline_ns);
	if (handle_count == 1 && handle_bytes) {
		single_handle = get_unaligned_le32(handle_bytes);
		if (!single_handle)
			return -EINVAL;
		argument.handles = (uintptr_t)&single_handle;
	} else {
		result = decode_handles(handle_bytes, handle_count, &handles);
		if (result)
			return result;
		argument.handles = (uintptr_t)handles;
	}
	result = private_ioctl(file, DRM_IOCTL_SYNCOBJ_WAIT, &argument);
	if (!result)
		*first_signaled = argument.first_signaled;
	kvfree(handles);
	return result;
}

int kobox_linux_drm_syncobj_array(struct kobox_linux_drm_file *file,
					const void *handle_bytes, size_t handle_count,
					bool signal)
{
	struct drm_syncobj_array argument = {.count_handles = handle_count};
	u32 *handles = NULL;
	int result;

	if (handle_count > U32_MAX)
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	result = decode_handles(handle_bytes, handle_count, &handles);
	if (result)
		return result;
	argument.handles = (uintptr_t)handles;
	result = private_ioctl(file, signal ? DRM_IOCTL_SYNCOBJ_SIGNAL :
		DRM_IOCTL_SYNCOBJ_RESET, &argument);
	kvfree(handles);
	return result;
}

int kobox_linux_drm_virtgpu_getparam(struct kobox_linux_drm_file *file,
				     u64 parameter, u64 *value)
{
	int private_value = 0;
	struct drm_virtgpu_getparam argument = {
		.param = parameter,
		.value = (uintptr_t)&private_value,
	};
	int result;

	if (!value)
		return -EINVAL;
	result = virtgpu_ioctl(file, DRM_IOCTL_VIRTGPU_GETPARAM, &argument);
	if (!result)
		*value = private_value;
	return result;
}

int kobox_linux_drm_virtgpu_get_caps(struct kobox_linux_drm_file *file,
				     u32 capset_id, u32 capset_version,
				     void *output, size_t capacity)
{
	struct drm_virtgpu_get_caps argument = {0};
	void *private;
	int result;

	if (!output || !capacity || capacity > SZ_1M || capacity > U32_MAX)
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	/* Never expose a Pacha mapping to Linux uaccess or the virtio-gpu driver. */
	private = kvzalloc(capacity, GFP_KERNEL);
	if (!private)
		return -ENOMEM;
	argument.cap_set_id = capset_id;
	argument.cap_set_ver = capset_version;
	argument.addr = (uintptr_t)private;
	argument.size = capacity;
	result = virtgpu_ioctl(file, DRM_IOCTL_VIRTGPU_GET_CAPS, &argument);
	if (!result)
		memcpy(output, private, capacity);
	kvfree(private);
	return result;
}

int kobox_linux_drm_virtgpu_context_init(struct kobox_linux_drm_file *file,
					 u32 parameter_mask, u32 capset_id,
					 u32 ring_count, u64 poll_ring_mask,
					 const void *debug_name,
					 size_t debug_name_size)
{
	enum {
		HAS_CAPSET = 1U << 0,
		HAS_RINGS = 1U << 1,
		HAS_POLL_MASK = 1U << 2,
		HAS_DEBUG_NAME = 1U << 3,
	};
	struct drm_virtgpu_context_set_param parameters[4] = {0};
	struct drm_virtgpu_context_init argument = {0};
	char private_name[65] = {0};
	size_t count = 0;
	int result;

	if (!parameter_mask || (parameter_mask & ~0xfU) || capset_id > 63 ||
	    ring_count > 64 ||
	    (!(parameter_mask & HAS_CAPSET) && capset_id) ||
	    (!(parameter_mask & HAS_RINGS) && ring_count) ||
	    (!(parameter_mask & HAS_POLL_MASK) && poll_ring_mask) ||
	    ((parameter_mask & HAS_POLL_MASK) &&
	     (!(parameter_mask & HAS_RINGS) || !ring_count ||
	      (ring_count < 64 && (poll_ring_mask >> ring_count)))) ||
	    debug_name_size > 64 ||
	    (!!(parameter_mask & HAS_DEBUG_NAME) != !!debug_name_size) ||
	    (debug_name_size && !debug_name))
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
	if (parameter_mask & HAS_CAPSET)
		parameters[count++] = (struct drm_virtgpu_context_set_param) {
			.param = VIRTGPU_CONTEXT_PARAM_CAPSET_ID, .value = capset_id,
		};
	if (parameter_mask & HAS_RINGS)
		parameters[count++] = (struct drm_virtgpu_context_set_param) {
			.param = VIRTGPU_CONTEXT_PARAM_NUM_RINGS, .value = ring_count,
		};
	if (parameter_mask & HAS_POLL_MASK)
		parameters[count++] = (struct drm_virtgpu_context_set_param) {
			.param = VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK,
			.value = poll_ring_mask,
		};
	if (parameter_mask & HAS_DEBUG_NAME) {
		memcpy(private_name, debug_name, debug_name_size);
		parameters[count++] = (struct drm_virtgpu_context_set_param) {
			.param = VIRTGPU_CONTEXT_PARAM_DEBUG_NAME,
			.value = (uintptr_t)private_name,
		};
	}
	argument.num_params = count;
	argument.ctx_set_params = (uintptr_t)parameters;
	return virtgpu_ioctl(file, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &argument);
}

int kobox_linux_drm_virtgpu_execbuffer(struct kobox_linux_drm_file *file,
				       u32 flags, u32 ring_index,
				       const void *command, size_t command_size,
				       const void *handle_bytes, size_t handle_count,
				       const void *input_bytes, size_t input_count,
				       const void *output_bytes, size_t output_count,
				       struct dma_fence **completion)
{
	struct drm_virtgpu_execbuffer argument = {0};
	void *private_command;
	u32 *private_handles = NULL;
	struct drm_virtgpu_execbuffer_syncobj *private_input = NULL;
	struct drm_virtgpu_execbuffer_syncobj *private_output = NULL;
	int result;
#if defined(KOBOX_DRM_EXEC_PROFILE)
	u64 profile_start, profile_copied, profile_submitted;
#endif

	if (!completion || *completion ||
	    (flags & ~(VIRTGPU_EXECBUF_FENCE_FD_OUT |
		     VIRTGPU_EXECBUF_RING_IDX)) ||
	    (!(flags & VIRTGPU_EXECBUF_RING_IDX) && ring_index) ||
	    !command || !command_size || command_size > SZ_16M ||
	    handle_count > 65536 || input_count > 65536 || output_count > 65536 ||
	    (handle_count && !handle_bytes) || (input_count && !input_bytes) ||
	    (output_count && !output_bytes))
		return -EINVAL;
	result = check_owner(file);
	if (result)
		return result;
#if defined(KOBOX_DRM_EXEC_PROFILE)
	profile_start = exec_profile_stamp();
#endif
	private_command = kvmemdup(command, command_size, GFP_KERNEL);
	if (!private_command)
		return -ENOMEM;
	if (handle_count && (result = decode_handles(handle_bytes, handle_count,
			&private_handles)))
		goto free_command;
	if (input_count && (result = decode_exec_syncobjs(input_bytes, input_count,
			false, &private_input)))
		goto free_handles;
	if (output_count && (result = decode_exec_syncobjs(output_bytes, output_count,
			true, &private_output)))
		goto free_input;
	argument.flags = flags;
	argument.size = command_size;
	argument.command = (uintptr_t)private_command;
	argument.bo_handles = (uintptr_t)private_handles;
	argument.num_bo_handles = handle_count;
	argument.fence_fd = -1;
	argument.ring_idx = ring_index;
	argument.syncobj_stride = input_count || output_count ?
		sizeof(struct drm_virtgpu_execbuffer_syncobj) : 0;
	argument.num_in_syncobjs = input_count;
	argument.num_out_syncobjs = output_count;
	argument.in_syncobjs = (uintptr_t)private_input;
	argument.out_syncobjs = (uintptr_t)private_output;
#if defined(KOBOX_DRM_EXEC_PROFILE)
	profile_copied = exec_profile_stamp();
#endif
	result = virtgpu_ioctl(file, DRM_IOCTL_VIRTGPU_EXECBUFFER, &argument);
#if defined(KOBOX_DRM_EXEC_PROFILE)
	profile_submitted = exec_profile_stamp();
#endif
	if (!result && (flags & VIRTGPU_EXECBUF_FENCE_FD_OUT)) {
		struct dma_fence *fence;
		int closed;

		if (argument.fence_fd < 0) {
			result = -EPROTO;
		} else {
			fence = sync_file_get_fence(argument.fence_fd);
			closed = close_fd(argument.fence_fd);
			if (!fence)
				result = -EPROTO;
			else
				*completion = fence;
			if (!result && closed)
				result = closed;
		}
	}
	if (result && *completion) {
		dma_fence_put(*completion);
		*completion = NULL;
	}

#if defined(KOBOX_DRM_EXEC_PROFILE)
	exec_profile_record(file, flags, profile_start, profile_copied,
			    profile_submitted, result);
#endif
	if (result)
		pr_err("kobox-drm: virtgpu execbuffer failed status=%d flags=0x%x "
		       "command=%zu handles=%zu in-syncobjs=%zu out-syncobjs=%zu\n",
		       result, flags, command_size, handle_count, input_count,
		       output_count);
	kvfree(private_output);
free_input:
	kvfree(private_input);
free_handles:
	kvfree(private_handles);
free_command:
	kvfree(private_command);
	return result;
}

int kobox_linux_drm_virtgpu_resource_create(
	struct kobox_linux_drm_file *file,
	struct kobox_linux_virtgpu_resource_create *resource)
{
	struct drm_virtgpu_resource_create argument;
	int result;

	if (!resource)
		return -EINVAL;
	result = admit_backing_memory(file, resource->size);
	if (result)
		return result;
	argument = (struct drm_virtgpu_resource_create) {
		.target = resource->target, .format = resource->format,
		.bind = resource->bind, .width = resource->width,
		.height = resource->height, .depth = resource->depth,
		.array_size = resource->array_size, .last_level = resource->last_level,
		.nr_samples = resource->sample_count, .flags = resource->flags,
		.bo_handle = resource->backing_handle, .size = resource->size,
		.stride = resource->stride,
	};
	result = virtgpu_ioctl(file, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, &argument);
	if (result == -ENOMEM) {
		struct drm_file *drm_file = file->guard->private_data;
		struct sysinfo memory;

		si_meminfo(&memory);
		kobox_linux_boot_diagnostic("kobox-drm: resource memory failure size=%u dimensions=%ux%ux%u "
		       "free-pages=%lu total-pages=%lu shmem-pages=%lu\n",
		       resource->size, resource->width, resource->height,
		       resource->depth, memory.freeram, memory.totalram,
		       memory.sharedram);
		kobox_linux_dma_diagnose(drm_file->minor->dev->dev);
	}
	if (!result) {
		resource->bo_handle = argument.bo_handle;
		resource->resource_handle = argument.res_handle;
		resource->size = argument.size;
		resource->stride = argument.stride;
	}
	return result;
}

int kobox_linux_drm_virtgpu_resource_info(
	struct kobox_linux_drm_file *file,
	struct kobox_linux_virtgpu_resource_info *resource)
{
	struct drm_virtgpu_resource_info argument;
	int result;

	if (!resource || !resource->bo_handle)
		return -EINVAL;
	argument = (struct drm_virtgpu_resource_info) {
		.bo_handle = resource->bo_handle,
	};
	result = virtgpu_ioctl(file, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &argument);
	if (!result) {
		resource->resource_handle = argument.res_handle;
		resource->size = argument.size;
		resource->blob_memory = argument.blob_mem;
	}
	return result;
}

int kobox_linux_drm_virtgpu_transfer(struct kobox_linux_drm_file *file,
				     bool from_host,
				     const struct kobox_linux_virtgpu_transfer *transfer)
{
	struct drm_virtgpu_3d_transfer_from_host argument;

	if (!transfer || !transfer->bo_handle)
		return -EINVAL;
	argument = (struct drm_virtgpu_3d_transfer_from_host) {
		.bo_handle = transfer->bo_handle,
		.box = {.x = transfer->x, .y = transfer->y, .z = transfer->z,
			.w = transfer->width, .h = transfer->height, .d = transfer->depth},
		.level = transfer->level, .offset = transfer->offset,
		.stride = transfer->stride, .layer_stride = transfer->layer_stride,
	};
	return virtgpu_ioctl(file, from_host ? DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST :
		DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &argument);
}

int kobox_linux_drm_virtgpu_wait(struct kobox_linux_drm_file *file,
				 u32 handle, u32 flags)
{
	struct drm_virtgpu_3d_wait argument = {.handle = handle, .flags = flags};

	if (!handle || (flags & ~VIRTGPU_WAIT_NOWAIT))
		return -EINVAL;
	return virtgpu_ioctl(file, DRM_IOCTL_VIRTGPU_WAIT, &argument);
}

#if KOBOX_BOOT_I915
/* Shmem GEM creation reserves a size; the map provider pins its pages later.
 * The handle table holds the object and its backing file during this snapshot.
 * Carry only the missing byte count across the sleepable supply operation. */
static u64 i915_missing_backing_bytes(struct drm_file *file, u32 handle, size_t capacity)
{
	struct drm_gem_object *object;
	unsigned long flags;
	u64 bytes = 0;

	spin_lock_irqsave(&file->table_lock, flags);
	object = idr_find(&file->object_idr, handle);
	if (object && object->filp && !drm_gem_is_imported(object)) {
		u64 pages = object->size >> PAGE_SHIFT;
		unsigned long resident = READ_ONCE(object->filp->f_mapping->nrpages);

		if (pages <= capacity && resident < pages)
			bytes = (pages - resident) << PAGE_SHIFT;
	}
	spin_unlock_irqrestore(&file->table_lock, flags);
	return bytes;
}
#endif

static int map_pages(struct kobox_linux_drm_file *file,
			      u32 handle, u32 mapping_rights, u32 cache_kind, u64 driver_offset,
			      u64 *page_indices, size_t page_capacity,
			      struct kobox_linux_drm_map_pages *result,
			      struct kobox_linux_drm_mapping **owner)
{
	struct kobox_linux_drm_mapping *mapping;
	const struct kobox_linux_drm_mapping_operations *operations;
	struct module *module;
	int error;

	if (!handle || !mapping_rights || (mapping_rights & ~3U) ||
	    !page_indices || !page_capacity || !result || !owner || *owner)
		return -EINVAL;
	error = check_owner(file);
	if (error)
		return error;
#if KOBOX_BOOT_I915
	u64 missing = i915_missing_backing_bytes(file->guard->private_data, handle, page_capacity);
	if (missing) {
		error = admit_backing_memory(file, missing);
		if (error)
			return error;
	}
#endif
	mapping = kzalloc(sizeof(*mapping), GFP_KERNEL);
	if (!mapping)
		return -ENOMEM;
	mutex_lock(&mapping_provider_lock);
	operations = mapping_provider;
	module = mapping_provider_module;
	if (!operations || !try_module_get(module)) {
		error = -ENODEV;
		goto unlock;
	}
	error = operations->map(file->guard, handle, mapping_rights, cache_kind, driver_offset, page_indices,
		page_capacity, result, &mapping->private_mapping);
	if (error) {
		module_put(module);
		goto unlock;
	}
	mapping->operations = operations;
	mapping->module = module;
	mapping->owner = current;
	get_task_struct(mapping->owner);
	mapping->files = current->files;
	*owner = mapping;

unlock:
	mutex_unlock(&mapping_provider_lock);
	if (error)
		kfree(mapping);
	return error;
}

int kobox_linux_drm_map_pages(struct kobox_linux_drm_file *file,
    u32 handle, u32 rights, u64 *pages, size_t capacity,
    struct kobox_linux_drm_map_pages *result, struct kobox_linux_drm_mapping **owner)
{
    return map_pages(file,handle,rights,KOBOX_I915_MAP_CURRENT,0,pages,capacity,result,owner);
}

int kobox_linux_drm_i915_map_pages(struct kobox_linux_drm_file *file,
    u32 handle, u32 rights, u32 kind, u64 *pages, size_t capacity,
    struct kobox_linux_drm_map_pages *result, struct kobox_linux_drm_mapping **owner)
{
    struct drm_i915_gem_mmap_offset argument = {.handle=handle};
    int error;
    if(!handle || !rights || (rights & ~3u) || !pages || !capacity ||
        !result || !owner || *owner) return -EINVAL;
    error=check_owner(file);
    if(error) return error;
    struct drm_file *drm_file=file->guard->private_data;
    if(!drm_file->minor->dev->driver || strcmp(drm_file->minor->dev->driver->name,"i915")) return -ENODEV;
    if(kind>KOBOX_I915_MAP_WC) return -EINVAL;
    if(kind==KOBOX_I915_MAP_CURRENT) {
        /* MODE_MAP_DUMB chooses its offset through the original driver.
         * The owned adapter must validate that this is its WC mmap node;
         * unsupported aperture/local-memory offsets cannot become RAM views. */
        struct drm_mode_map_dumb dumb = {.handle=handle};
        error=private_ioctl(file,DRM_IOCTL_MODE_MAP_DUMB,&dumb);
        if(error) return error;
        return map_pages(file,handle,rights,KOBOX_I915_MAP_WC,dumb.offset,
                         pages,capacity,result,owner);
    }
    argument.flags=kind==KOBOX_I915_MAP_WB ? I915_MMAP_OFFSET_WB : I915_MMAP_OFFSET_WC;
    error=private_ioctl(file,DRM_IOCTL_I915_GEM_MMAP_OFFSET,&argument);
    if(error) return error;
    return map_pages(file,handle,rights,kind,argument.offset,pages,capacity,result,owner);
}

int kobox_linux_drm_mapping_release(
	struct kobox_linux_drm_mapping **owner)
{
	struct kobox_linux_drm_mapping *mapping;
	int error;

	if (!owner || !*owner)
		return -EINVAL;
	mapping = *owner;
	if (!valid_context() || current != mapping->owner ||
	    current->files != mapping->files)
		return -EPERM;
	error = mapping->operations->release(mapping->private_mapping);
	if (error)
		return error; /* Keep owner, provider, and private lease for retry. */
	/* The final GEM reference can enqueue the backing file's last fput. */
	task_work_run();
	module_put(mapping->module);
	put_task_struct(mapping->owner);
	kfree(mapping);
	*owner = NULL;
	return 0;
}

int kobox_linux_drm_close(struct kobox_linux_drm_file **owner)
{
	struct kobox_linux_drm_file *file;
	int result;

	if (!owner || !*owner)
		return -EINVAL;
	file = *owner;
	result = check_owner(file);
	if (result)
		return result;
	/* No other task or raw FD consumer can enter an ioctl. The guard keeps
	 * close_fd from deferring the last put to task_work after module unload.
	 * A flush error still consumes the installed FD; never retry close_fd.
	 */
	result = close_fd(file->fd);
	__fput_sync(file->guard);
	task_work_run();
	kern_unmount(file->mount);
	put_task_struct(file->owner);
	kfree(file);
	*owner = NULL;
	return result;
}
