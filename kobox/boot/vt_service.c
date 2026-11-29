// SPDX-License-Identifier: GPL-2.0-only
#include "vt_service.h"
#include <linux/console.h>
#include <linux/poll.h>
#include <linux/completion.h>
#include <linux/kthread.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include "../arch/x86_64/host_call.h"
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/kdev_t.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/sched.h>
#include <linux/syscalls.h>
#include <linux/task_work.h>
#include <linux/tty.h>
#include <linux/vt_kern.h>
#include <asm/ptrace.h>
#include <asm/syscall.h>
long __x64_sys_ioctl(const struct pt_regs *regs);

static struct { struct vfsmount *mount; int fd; unsigned refs; } terminals[MAX_NR_CONSOLES];

struct vt_controller {
    struct task_struct *task;
    struct file *file;
    uint64_t process;
    wait_queue_head_t wait;
    struct completion completed;
    struct kobox_vt_request *request;
    int result, mode, keyboard;
};
static struct vt_controller *controllers[MAX_NR_CONSOLES];
static int (*notify_signal)(uint64_t,uint32_t);

int kobox_linux_vt_set_notify(int (*notify)(uint64_t,uint32_t))
{
    if (!notify || notify_signal) return -EINVAL;
    notify_signal=notify;
    return 0;
}

/* Keep the upstream kernfs open file: it owns both the shared offset and
 * the sysfs event generation. No sampled/fabricated foreground VT state. */
static struct active_file {
    struct file *file;
    struct vfsmount *mount;
    wait_queue_entry_t wait;
    wait_queue_head_t *head;
} active_files[MAX_NR_CONSOLES];

static int active_wake(wait_queue_entry_t *entry, unsigned mode, int flags, void *key)
{
    (void)entry; (void)mode; (void)flags; (void)key;
    if (notify_signal) (void)kobox_host_call(notify_signal(0, 0));
    return 0;
}
struct active_poll { poll_table table; struct active_file *active; };
static void active_queue(struct file *file, wait_queue_head_t *head, poll_table *table)
{
    struct active_file *active = container_of(table, struct active_poll, table)->active;
    (void)file;
    if (!active->head) {
        init_waitqueue_func_entry(&active->wait, active_wake);
        active->head = head;
        add_wait_queue(head, &active->wait);
    }
}
static int active_request(struct kobox_vt_request *r)
{
    unsigned slot = r->terminal;
    struct active_file *active;
    if (r->operation == KOBOX_VT_OPEN_ACTIVE) {
        for (slot = 0; slot < ARRAY_SIZE(active_files); slot++)
            if (!active_files[slot].file) break;
        if (slot == ARRAY_SIZE(active_files)) return -EMFILE;
        active = &active_files[slot];
        struct file_system_type *type = get_fs_type("sysfs");
        if (!type) return -ENODEV;
        active->mount = kern_mount(type);
        put_filesystem(type);
        if (IS_ERR(active->mount)) return PTR_ERR(active->mount);
        active->file = file_open_root_mnt(active->mount, "class/tty/tty0/active", O_RDONLY, 0);
        if (IS_ERR(active->file)) {
            int error = PTR_ERR(active->file);
            active->file = NULL;
            kern_unmount(active->mount);
            return error;
        }
        struct active_poll watch = {.active=active};
        init_poll_funcptr(&watch.table, active_queue);
        (void)vfs_poll(active->file, &watch.table);
        r->terminal = slot;
        return 0;
    }
    if (slot >= ARRAY_SIZE(active_files) || !active_files[slot].file) return -EBADF;
    active = &active_files[slot];
    if (r->operation == KOBOX_VT_CLOSE_ACTIVE) {
        if (active->head) remove_wait_queue(active->head, &active->wait);
        fput(active->file);
        task_work_run();
        kern_unmount(active->mount);
        memset(active, 0, sizeof(*active));
        return 0;
    }
    if (r->operation == KOBOX_VT_READ_ACTIVE) {
        ssize_t result = kernel_read(active->file, r->data,
            min_t(uint64_t, r->argument, sizeof(r->data)), &active->file->f_pos);
        if (result < 0) return result;
        r->argument = result;
        return 0;
    }
    if (r->operation == KOBOX_VT_SEEK_ACTIVE) {
        loff_t result = vfs_llseek(active->file, (loff_t)r->argument, r->command);
        if (result < 0) return result;
        r->argument = result;
        return 0;
    }
    if (r->operation == KOBOX_VT_POLL_ACTIVE) {
        r->argument = vfs_poll(active->file, NULL);
        return 0;
    }
    return -EINVAL;
}

static int controller_worker(void *argument)
{
    struct vt_controller *c=argument;
    for (;;) {
        wait_event_interruptible(c->wait,kthread_should_stop() || READ_ONCE(c->request));
        if (kthread_should_stop()) break;
        int signal;
        while ((signal=kernel_dequeue_signal())!=0)
            if (notify_signal)
                (void)kobox_host_call(notify_signal(c->process,signal));
        struct kobox_vt_request *r=smp_load_acquire(&c->request);
        if (!r) continue;
        unsigned long arg=r->argument;
        if (r->command==VT_SETMODE) {
            struct vt_mode mode;
            memcpy(&mode,r->data,sizeof(mode));
            if (mode.mode==VT_PROCESS) {
                if (valid_signal(mode.relsig) && mode.relsig>0) allow_signal(mode.relsig);
                if (valid_signal(mode.acqsig) && mode.acqsig>0) allow_signal(mode.acqsig);
            }
            arg=(unsigned long)r->data;
        }
        c->result=c->file->f_op->unlocked_ioctl(c->file,r->command,arg);
        WRITE_ONCE(c->request,NULL);
        complete(&c->completed);
    }
    return 0;
}

static int controller_call(struct vt_controller *c,struct kobox_vt_request *r)
{
    reinit_completion(&c->completed);
    smp_store_release(&c->request,r);
    wake_up(&c->wait);
    wait_for_completion(&c->completed);
    return c->result;
}

static int controller_release(unsigned n,uint64_t process)
{
    struct vt_controller *c=controllers[n];
    if (!c) return 0;
    if (c->process!=process) return -EPERM;
    struct kobox_vt_request reset={.command=VT_SETMODE};
    struct vt_mode automatic={.mode=VT_AUTO};
    memcpy(reset.data,&automatic,sizeof(automatic));
    int result=controller_call(c,&reset);
    reset.command=KDSETMODE; reset.argument=c->mode;
    int status=controller_call(c,&reset);
    if (!result) result=status;
    reset.command=KDSKBMODE; reset.argument=c->keyboard;
    status=controller_call(c,&reset);
    if (!result) result=status;
    if (result) return result;
    kthread_stop(c->task);
    fput(c->file);
    task_work_run();
    controllers[n]=NULL;
    kfree(c);
    return 0;
}

static int controller_ioctl(unsigned n,struct kobox_vt_request *r)
{
    struct vt_controller *c=controllers[n];
    bool created=false;
    if (!r->process) return -EINVAL;
    if (c && c->process!=r->process) return -EPERM;
    if (!c && (r->command==KDSETMODE || r->command==KDSKBMODE ||
        r->command==0x4b51 || r->command==VT_RELDISP ||
        (r->command==VT_SETMODE && ((struct vt_mode*)r->data)->mode==VT_AUTO))) {
        struct file *file=fget(terminals[n].fd);
        if (!file) return -EBADF;
        int value=-1;
        if (r->command==KDSETMODE || r->command==KDSKBMODE)
            (void)file->f_op->unlocked_ioctl(file,
                r->command==KDSETMODE?KDGETMODE:KDGKBMODE,(unsigned long)&value);
        if (r->command==0x4b51 || r->command==VT_RELDISP || r->command==VT_SETMODE ||
            value==(int)r->argument) {
            int result=file->f_op->unlocked_ioctl(file,r->command,
                r->command==VT_SETMODE?(unsigned long)r->data:r->argument);
            fput(file);
            return result;
        }
        fput(file);
    }
    if (!c) {
        c=kzalloc(sizeof(*c),GFP_KERNEL);
        if (!c) return -ENOMEM;
        c->file=fget(terminals[n].fd);
        if (!c->file) { kfree(c); return -EBADF; }
        c->process=r->process;
        init_waitqueue_head(&c->wait);
        init_completion(&c->completed);
        int status=c->file->f_op->unlocked_ioctl(c->file,KDGETMODE,(unsigned long)&c->mode);
        if (!status) status=c->file->f_op->unlocked_ioctl(c->file,KDGKBMODE,(unsigned long)&c->keyboard);
        if (status) { fput(c->file); kfree(c); return status; }
        c->task=kthread_run(controller_worker,c,"termd-vt%u",n);
        if (IS_ERR(c->task)) {
            status=PTR_ERR(c->task); fput(c->file); kfree(c); return status;
        }
        controllers[n]=c;
        created=true;
    }
    int result=controller_call(c,r);
    if (result) {
        if (created) (void)controller_release(n,r->process);
        return result;
    }
    if (r->command==VT_SETMODE && ((struct vt_mode*)r->data)->mode==VT_AUTO)
        return controller_release(n,r->process);
    return 0;
}

static int open_terminal(unsigned n)
{
    struct file_system_type *type = get_fs_type("tmpfs");
    struct vfsmount *mnt;
    struct inode *parent;
    struct dentry *node;
    struct file *file;
    struct qstr name = QSTR_INIT("tty", 3);
    int result, fd;
    if (!type) return -ENODEV;
    mnt = kern_mount(type);
    put_filesystem(type);
    if (IS_ERR(mnt)) return PTR_ERR(mnt);
    parent = d_inode(mnt->mnt_root);
    result = mnt_want_write(mnt);
    if (result) goto unmount;
    inode_lock(parent);
    node = lookup_one(mnt_idmap(mnt), &name, mnt->mnt_root);
    if (IS_ERR(node)) result = PTR_ERR(node);
    else {
        result = vfs_mknod(mnt_idmap(mnt), parent, node, S_IFCHR | 0600,
            MKDEV(TTY_MAJOR, n));
        dput(node);
    }
    inode_unlock(parent);
    mnt_drop_write(mnt);
    if (result) goto unmount;
    file = file_open_root_mnt(mnt, "tty", O_RDWR | O_NOCTTY | O_NONBLOCK, 0);
    if (IS_ERR(file)) { result=PTR_ERR(file); goto unmount; }
    fd = get_unused_fd_flags(O_CLOEXEC);
    if (fd < 0) { result=fd; fput(file); goto unmount; }
    fd_install(fd, file);
    terminals[n].mount=mnt;
    terminals[n].fd=fd;
    return 0;
unmount:
    kern_unmount(mnt);
    return result;
}

int kobox_linux_vt_request(struct kobox_vt_request *r)
{
    unsigned n;
    unsigned long arg;
    int result;
    if (!r || r->reserved || r->terminal >= MAX_NR_CONSOLES ||
        current->mm || task_pid_nr(current) != 1) return -EINVAL;
    if (r->operation >= KOBOX_VT_OPEN_ACTIVE && r->operation <= KOBOX_VT_POLL_ACTIVE)
        return active_request(r);
    n=r->terminal;
    if (r->operation == KOBOX_VT_OPEN) {
        if (!n) {
            console_lock(); n=fg_console+1; console_unlock();
        }
        if (n>=MAX_NR_CONSOLES) return -ENXIO;
        if (terminals[n].refs==UINT_MAX) return -EMFILE;
        if (!terminals[n].refs) {
            result=open_terminal(n);
            if (result) return result;
        }
        terminals[n].refs++;
        r->terminal=n;
        return 0;
    }
    if (r->operation==KOBOX_VT_RELEASE) return n ? controller_release(n,r->process) : -EINVAL;
    if (!n || !terminals[n].refs) return -EBADF;
    if (r->operation == KOBOX_VT_CLOSE) {
        if (!--terminals[n].refs) {
            close_fd(terminals[n].fd);
            task_work_run();
            kern_unmount(terminals[n].mount);
            terminals[n].mount=NULL;
        }
        return 0;
    }
    if (r->operation != KOBOX_VT_IOCTL) return -EINVAL;
    /* Whitelist and copy every argument; never pass a peer pointer to uaccess.
     * VT_PROCESS needs a real controller task, never the backend's PID 1.
     */
    switch (r->command) {
    case VT_GETSTATE: case VT_GETMODE: case KDGETMODE: case KDGKBMODE:
    case VT_OPENQRY: case TCGETS: case TCSETS: case TCSETSW: case TCSETSF:
    case TIOCGWINSZ: case TIOCSWINSZ: case TIOCGDEV:
        arg=(unsigned long)r->data; break;
    case VT_SETMODE: case VT_RELDISP: case KDSETMODE: case KDSKBMODE: case 0x4b51:
        return controller_ioctl(n,r);
    case VT_ACTIVATE:
        arg=r->argument; break;
    case VT_WAITACTIVE:
        if (!r->argument || r->argument>MAX_NR_CONSOLES) return -ENXIO;
        console_lock(); n=fg_console+1; console_unlock();
        return n==r->argument ? 0 : -EAGAIN;
    default: return -EOPNOTSUPP;
    }
    struct pt_regs regs={.di=terminals[n].fd,.si=r->command,.dx=arg};
    result=__x64_sys_ioctl(&regs);
    task_work_run();
    return result;
}
