/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KOBOX_VT_SERVICE_H
#define KOBOX_VT_SERVICE_H
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

/* Private, single-owner termd backend. Never contains a peer pointer. */
enum { KOBOX_VT_OPEN, KOBOX_VT_OPEN_ACTIVE, KOBOX_VT_CLOSE_ACTIVE,
    KOBOX_VT_READ_ACTIVE, KOBOX_VT_SEEK_ACTIVE, KOBOX_VT_POLL_ACTIVE,
    KOBOX_VT_CLOSE, KOBOX_VT_RELEASE, KOBOX_VT_IOCTL };
struct kobox_vt_request {
    uint32_t operation, terminal, command, reserved;
    uint64_t argument, process;
    unsigned char data[256];
};
struct kobox_vt_boot {
    uint64_t size, core_address, core_size;
};
#define KOBOX_VT_BOOT_ADDRESS UINT64_C(0x47000000)
#define KOBOX_VT_CORE_ADDRESS UINT64_C(0x48000000)
#define KOBOX_VT_CHANNEL_FD 16
#define KOBOX_VT_PAGE_FD 17
int kobox_linux_vt_request(struct kobox_vt_request *request);
int kobox_linux_vt_set_notify(int (*notify)(uint64_t process,uint32_t signal));
#endif
