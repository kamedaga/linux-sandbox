// SPDX-License-Identifier: GPL-2.0-only
#include "pty_service.h"
#include "../arch/x86_64/host_call.h"
#include <linux/completion.h>
#include <linux/kthread.h>
#include <linux/sched/signal.h>
#include <linux/syscalls.h>
#include <linux/slab.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mount.h>
#include <linux/poll.h>
#include <linux/task_work.h>
#include <linux/tty.h>
#include <asm/ptrace.h>

long __x64_sys_ioctl(const struct pt_regs *);
long __x64_sys_read(const struct pt_regs *);
long __x64_sys_write(const struct pt_regs *);

static int control(int fd, unsigned cmd, unsigned long arg)
{
    struct pt_regs regs = {.di = fd, .si = cmd, .dx = arg};
    return __x64_sys_ioctl(&regs);
}

/* このLinuxインスタンス専用のdevpts。番号をパスに戻さずに対になる
 * slaveを開く。制御端末をサーバー自身のLinuxタスクに取得させない。 */
static int open_pair(struct kobox_pty *pair)
{
    static struct vfsmount *mount;
    int flags = O_RDWR | O_NOCTTY | O_NONBLOCK;
    int unlocked = 0;
    if (!mount) {
        struct file_system_type *type = get_fs_type("devpts");
        if (!type) return -ENODEV;
        struct vfsmount *mnt = kern_mount(type);
        put_filesystem(type);
        if (IS_ERR(mnt)) return PTR_ERR(mnt);
        mount = mnt;
    }
    struct file *file = file_open_root_mnt(mount, "ptmx", flags, 0);
    if (IS_ERR(file)) return PTR_ERR(file);
    int fd = get_unused_fd_flags(0);
    if (fd < 0) {
        fput(file);
        return fd;
    }
    fd_install(fd, file);
    int rc = control(fd, TIOCSPTLCK, (unsigned long)&unlocked);
    if (!rc) rc = control(fd, TIOCGPTPEER, flags);
    if (rc < 0) {
        close_fd(fd);
        return rc;
    }
    *pair = (struct kobox_pty){.master = fd, .slave = rc, .port = -1};
    return 0;
}

/* PTYごとに独立したLinuxセッションを作る。特殊文字とISIGの解釈は
 * n_ttyに任せ、届いたシグナルだけを対応するSupervisorへ中継する。 */
/* Linuxのread/write待ち行列を購読する。通知は再検査の契機であり、
 * 実際の読み書き可否は必ずttyのpollで判定する。 */
struct tty_interest {
    wait_queue_entry_t entry;
    wait_queue_head_t *head;
    int (*notify)(int, int);
    int port;
};

struct tty_watch {
    poll_table table;
    struct tty_interest read, write;
};

static int tty_wake(wait_queue_entry_t *entry, unsigned mode, int flags, void *key)
{
    struct tty_interest *interest = container_of(entry, struct tty_interest, entry);
    (void)kobox_host_call(interest->notify(interest->port, 0));
    return 0;
}

static void tty_queue(struct file *file, wait_queue_head_t *head, poll_table *table)
{
    struct tty_watch *w = container_of(table, struct tty_watch, table);
    struct tty_interest *i = w->read.head ? &w->write : &w->read;
    if (i->head) return;
    i->head = head;
    init_waitqueue_func_entry(&i->entry, tty_wake);
    add_wait_queue(head, &i->entry);
}

static void subscribe_tty(struct tty_watch *w, struct file *file, struct kobox_pty *pair, int port)
{
    w->read.notify = w->write.notify = pair->notify;
    w->read.port = w->write.port = port;
    init_poll_funcptr(&w->table, tty_queue);
    vfs_poll(file, &w->table);
}

static void unsubscribe_tty(struct tty_watch *w)
{
    if (w->read.head) remove_wait_queue(w->read.head, &w->read.entry);
    if (w->write.head) remove_wait_queue(w->write.head, &w->write.entry);
    w->read.head = w->write.head = NULL;
}

struct listener {
    struct task_struct *task;
    struct completion ready;
    struct tty_watch input, output;
    struct file *slave;
    struct kobox_pty *pair;
    int status;
};

static int listen_signals(void *arg)
{
    struct listener *l = arg;
    struct kobox_pty *pair = l->pair;
    int rc = ksys_setsid();
    if (rc >= 0)
        rc = l->slave->f_op->unlocked_ioctl(l->slave, TIOCSCTTY, 0);
    allow_signal(SIGINT);
    allow_signal(SIGQUIT);
    allow_signal(SIGTSTP);
    allow_signal(SIGWINCH);
    allow_signal(SIGHUP);
    l->status = rc;
    complete(&l->ready);
    while (!kthread_should_stop()) {
        int sig;
        set_current_state(TASK_INTERRUPTIBLE);
        if (!signal_pending(current) && !kthread_should_stop()) schedule();
        __set_current_state(TASK_RUNNING);
        while ((sig = kernel_dequeue_signal()) != 0)
            if (!rc && sig != SIGCONT)
                (void)kobox_host_call(pair->notify(pair->port, sig));
    }
    return 0;
}

static int bind_listener(struct kobox_pty *pair)
{
    if (pair->listener || !pair->notify) return -EBUSY;
    struct listener *l = kzalloc(sizeof(*l), GFP_KERNEL);
    if (!l) return -ENOMEM;
    l->slave = fget(pair->slave);
    if (!l->slave) { kfree(l); return -EBADF; }
    l->pair = pair;
    init_completion(&l->ready);
    l->task = kthread_run(listen_signals, l, "pty-%d", pair->slave);
    int rc;
    if (IS_ERR(l->task)) rc = PTR_ERR(l->task);
    else {
        wait_for_completion(&l->ready);
        rc = l->status;
        if (rc) kthread_stop(l->task);
    }
    if (!rc) {
        struct file *master = fget(pair->master);
        if (!master) {
            kthread_stop(l->task);
            rc = -EBADF;
        } else {
            subscribe_tty(&l->output, master, pair, pair->master_port);
            subscribe_tty(&l->input, l->slave, pair, pair->port);
            fput(master);
        }
    }
    fput(l->slave);
    if (rc) kfree(l);
    else pair->listener = l;
    return rc;
}

static int request(struct kobox_pty *pair, int master, struct term_request *r)
{
    int fd = master ? pair->master : pair->slave;
    struct pt_regs regs = {.di = fd, .si = (unsigned long)r->data, .dx = r->size};
    if (r->size > sizeof r->data) return -EINVAL;
    switch (r->operation) {
    case TERM_OPEN: return open_pair(pair);
    case TERM_BIND: return bind_listener(pair);
    case TERM_CLOSE:
        if (pair->listener) {
            struct listener *l = pair->listener;
            unsubscribe_tty(&l->output);
            if (!master) unsubscribe_tty(&l->input);
        }
        if (!master && pair->listener) {
            struct listener *l = pair->listener;
            kthread_stop(l->task);
            kfree(l);
            pair->listener = NULL;
        }
        return close_fd(fd);
    case TERM_READ: return __x64_sys_read(&regs);
    case TERM_WRITE: return __x64_sys_write(&regs);
    case TERM_POLL: {
        struct file *file = fget(fd);
        if (!file) return -EBADF;
        int mask = mangle_poll(vfs_poll(file, NULL));
        fput(file);
        return mask;
    }
    case TERM_IOCTL:
        /* 引数は固定長の値だけを許し、利用者のポインタは渡さない。 */
        switch (r->command) {
        case TCGETS: case TCSETS: case TCSETSW: case TCSETSF:
            if (r->size != sizeof(struct termios)) return -EINVAL;
            break;
        case TIOCGWINSZ: case TIOCSWINSZ:
            if (r->size != sizeof(struct winsize)) return -EINVAL;
            break;
        case FIONREAD:
            if (r->size != sizeof(int)) return -EINVAL;
            break;
        default: return -ENOTTY;
        }
        return control(fd, r->command, (unsigned long)r->data);
    default: return -EINVAL;
    }
}

int kobox_linux_pty_request(struct kobox_pty *pair, int master, struct term_request *r)
{
    int result = request(pair, master, r);
    task_work_run();
    cond_resched();
    return result;
}
