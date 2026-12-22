/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once

/* STATX と FCHMODAT の拡張。操作ごとの権限は元の要求で検査する。 */
enum fs_xattr_op {
    FS_XATTR_GET = 0x58410001,
    FS_XATTR_LIST,
    FS_XATTR_SET,
    FS_XATTR_REMOVE,
};
