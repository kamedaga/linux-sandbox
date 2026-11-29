#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Run under the repository's nix develop environment (LLVM 18).
# This is a subsystem probe, not Plasma/QEMU acceptance.
set -euo pipefail
if [[ $# != 1 ]]; then
    echo "usage: $0 NEW_OUTPUT_DIRECTORY" >&2
    exit 2
fi
source_tree="$(cd "$(dirname "$0")/../.." && pwd)"
output="$(realpath -m "$1")"
if [[ -e "$output" ]]; then
    echo "output already exists: $output" >&2
    exit 2
fi
canonical="$output/canonical"
jobs="${JOBS:-8}"
mkdir -p "$canonical"
entry="$(python3 "$source_tree/kobox/boot/prepare_kconfig.py" \
    --source-tree "$source_tree" --build-dir "$canonical")"
make -C "$source_tree" O="$canonical" ARCH=x86 LLVM=-18 \
    KBUILD_KCONFIG="$entry" tinyconfig
"$source_tree/scripts/kconfig/merge_config.sh" -m -r -O "$canonical" \
    "$canonical/.config" "$source_tree/kobox/task/config" \
    "$source_tree/kobox/boot/config" \
    "$source_tree/kobox/manifest/profiles/block_devices.config" \
    "$source_tree/kobox/manifest/profiles/storage.config" \
    "$source_tree/kobox/boot/vt.config"
make -C "$source_tree" O="$canonical" ARCH=x86 LLVM=-18 \
    KBUILD_KCONFIG="$entry" olddefconfig
for symbol in TTY VT VT_CONSOLE DUMMY_CONSOLE; do
    grep -qx "CONFIG_$symbol=y" "$canonical/.config"
done
if grep -Eq '^CONFIG_(VGA_CONSOLE|SERIO_I8042|SERIO_SERPORT|KEYBOARD_ATKBD|MOUSE_PS2)=y' "$canonical/.config"; then
    echo 'VT probe must not assume a physical VGA/PS2/serial grant' >&2
    exit 1
fi
make -C "$source_tree" O="$canonical" ARCH=x86 LLVM=-18 \
    KBUILD_KCONFIG="$entry" -j"$jobs" vmlinux
python3 "$source_tree/kobox/boot/build_boot_runtime.py" \
    --source-tree "$source_tree" --canonical-build-dir "$canonical" \
    --provider-build-dir "$output/provider" --output-dir "$output/runtime" \
    --device-profile storage --with-gates --link --ld ld.lld-18 --jobs "$jobs"
# Keep the host harness compiler and libc together, outside the SDK wrappers.
cmake_command="$(command -v cmake)"
host_cc="$(command -v "${HOST_CC:-/usr/bin/cc}")"
export PATH="$(dirname "$host_cc"):$PATH"
unset LIBRARY_PATH HOSTCFLAGS
"$cmake_command" -S "$source_tree/.." -B "$output/host" \
    -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER="$host_cc" \
    -DKOBOX_LINUX_TASK_BUILD_DIR="$canonical" \
    -DKOBOX_LINUX_BOOT_RUNTIME_CORE="$output/runtime/linux-boot-runtime.so"
"$cmake_command" --build "$output/host" --target kobox_linux_boot_test -j"$jobs"
"$output/host/linux-sandbox/kobox/kobox_linux_boot_test" \
    "$output/runtime/linux-boot-runtime.so" --vt
