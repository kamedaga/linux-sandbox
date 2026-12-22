/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KOBOX_FS_EXEC_ATTRIBUTES_H
#define KOBOX_FS_EXEC_ATTRIBUTES_H

/* 実行用に固定したファイルを管理経路で照会する。 */
struct fs_exec_request {
    unsigned no_new_privs;
    unsigned interpreter;
    char target[256];
};

struct fs_exec_attributes {
    unsigned long long size;
    unsigned long long permitted;
    unsigned long long inheritable;
    unsigned uid;
    unsigned gid;
    unsigned mode;
    unsigned nosuid;
    unsigned has_caps;
    unsigned effective;
    char context[256];
};

#endif
