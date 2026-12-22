/* SPDX-License-Identifier: MIT */
#ifndef KOBOX_FS_LAYOUT_H
#define KOBOX_FS_LAYOUT_H

/* 管理経路だけが使う固定長の指定。パスは委譲元のルートを起点とする。 */
enum { FS_BIND = 1, FS_TMPFS, FS_OVERLAY, FS_MOUNTS = 10, FS_NAME = 128 };
struct fs_mount_rule {
    char source[FS_NAME], target[FS_NAME];
    unsigned int kind, readonly, mib;
};
/* CLIENT_REGISTER の flags は認証済みの所有者だけが指定できる。 */
#define FS_REGISTER_SELINUX_ADMIN 1U

struct fs_layout {
    struct fs_mount_rule root;
    unsigned int count, uid, gid;
    struct fs_mount_rule mounts[FS_MOUNTS];
};
#endif
