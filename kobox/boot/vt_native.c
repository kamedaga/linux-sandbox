// SPDX-License-Identifier: GPL-2.0-only
/* termd's private VT worker: no PCI/device authority and no libc TLS. */
#include "../../../../userland/kobox2_adapter/host.h"
#include "../../../../userland/kobox2_adapter/boot.h"
#include "vt_service.h"

static int (*request_vt)(struct kobox_vt_request *);
static int notify_vt(uint64_t process,uint32_t signal)
{
    if (!process && !signal)
        return pacha_syscall1(PACHA_IPC_SYSCALL_NOTIFY, KOBOX_VT_CHANNEL_FD);
    struct pacha_ipc_msg message={.word2=process,.word3=signal};
    for (;;) {
        long result=pacha_ipc_message_syscall(PACHA_IPC_SYSCALL_SEND,
            KOBOX_VT_CHANNEL_FD,&message,NULL,0,0,0);
        if (!result) return 0;
        if (result!=PACHA_SYSCALL_ERR_NOT_READY) return -1;
        struct pacha_pollfd wait={.fd=KOBOX_VT_CHANNEL_FD,
            .events=PACHA_FD_EVENT_WRITABLE|PACHA_FD_EVENT_HANGUP};
        if (ph_wait_readable(&wait,1)<0 || (wait.revents&PACHA_FD_EVENT_HANGUP)) return -1;
    }
}

static void serve(const struct kobox_linux_task_report *report, void *context)
{
    (void)report; (void)context;
    void *symbol = ph_image_lookup(&ph_core, "kobox_linux_vt_request");
    PH_CHECK(symbol);
    memcpy(&request_vt, &symbol, sizeof(request_vt));
    int (*set_notify)(int (*)(uint64_t,uint32_t));
    symbol=ph_image_lookup(&ph_core,"kobox_linux_vt_set_notify");
    PH_CHECK(symbol);
    memcpy(&set_notify,&symbol,sizeof(set_notify));
    PH_OK(set_notify(notify_vt));
    struct kobox_vt_request *page = (void *)(uintptr_t)pacha_syscall6(
        PACHA_VM_SYSCALL_MMAP, KOBOX_VT_PAGE_FD, 0, PH_PAGE_SIZE,
        PACHA_PROT_READ | PACHA_PROT_WRITE, PACHA_MMAP_SHARED, 0);
    PH_CHECK((uintptr_t)page >= PH_PAGE_SIZE);
    struct pacha_ipc_msg ready = {.word0 = sizeof(*page)};
    PH_OK(pacha_ipc_message_syscall(PACHA_IPC_SYSCALL_SEND, KOBOX_VT_CHANNEL_FD, &ready, NULL, 0, 0, 0));
    for (;;) {
        struct pacha_ipc_msg message = {0};
        long status = pacha_ipc_message_syscall(PACHA_IPC_SYSCALL_RECV,
            KOBOX_VT_CHANNEL_FD, NULL, &message, 0, 0, 0);
        if (status == PACHA_SYSCALL_ERR_EMPTY || status == PACHA_SYSCALL_ERR_NOT_READY) {
            struct pacha_pollfd wait = {.fd = KOBOX_VT_CHANNEL_FD,
                .events = PACHA_FD_EVENT_READABLE | PACHA_FD_EVENT_HANGUP};
            PH_CHECK(ph_wait_readable(&wait, 1) >= 0);
            if (wait.revents & PACHA_FD_EVENT_HANGUP) return;
            continue;
        }
        PH_OK(status);
        /* The only peer is termd; copy the entire local request before use. */
        struct kobox_vt_request local;
        memcpy(&local, page, sizeof(local));
        int result = request_vt(&local);
        memcpy(page, &local, sizeof(local));
        struct pacha_ipc_msg reply = {.word0 = message.word0,
            .word1 = (uint64_t)(int64_t)result};
        PH_OK(pacha_ipc_message_syscall(PACHA_IPC_SYSCALL_SEND,
            KOBOX_VT_CHANNEL_FD, &reply, NULL, 0, 0, 0));
    }
}

void ph_main(void)
{
    const struct kobox_vt_boot *cfg = (void *)KOBOX_VT_BOOT_ADDRESS;
    PH_CHECK(cfg->size == sizeof(*cfg) && cfg->core_address == KOBOX_VT_CORE_ADDRESS &&
        cfg->core_size && cfg->core_size <= (64u << 20));
    ph_core.ram_size = 128u << 20;
    ph_boot_run((void *)(uintptr_t)cfg->core_address, cfg->core_size, NULL, serve, NULL);
}
