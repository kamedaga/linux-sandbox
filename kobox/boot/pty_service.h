// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
#endif

enum term_op { TERM_OPEN = 1, TERM_READ, TERM_WRITE, TERM_IOCTL, TERM_CLOSE, TERM_POLL, TERM_BIND };
struct term_request {
    uint16_t operation, size;
    uint32_t command;
    unsigned char data[56];
};
struct term_reply {
    int32_t result;
    unsigned char data[56];
};

/* LinuxのFDはサンドボックスの中だけで使う。IPCからは指定できない。 */
struct kobox_pty {
    int master, slave;
    void *listener;
    int (*notify)(int, int);
    int port, master_port;
};
int kobox_linux_pty_request(struct kobox_pty *, int, struct term_request *);
