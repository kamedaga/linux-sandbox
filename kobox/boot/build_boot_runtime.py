#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only

"""Build hosted inputs from the whole canonical Linux boot core, not a closure.

This compiler stage deliberately does not certify a runtime gate. Its input
inventory must include every canonical built-in object, in upstream link order,
and no initcall or boot metadata is removed. Architecture integration and the
final shared-object/runtime checks consume these objects separately.
"""

import argparse
import importlib.util
import json
import pathlib
import shutil
import sys


SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
CORE_LINK_BASE = 0x10000000
CORE_PHYSICAL_BASE = 0x01000000
SPEC = importlib.util.spec_from_file_location(
    "kobox_task_build", SCRIPT_DIR.parent / "task/build_task_smp.py"
)
task = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(task)
memory = task.memory
provider = task.provider

# Reviewed architecture definitions supplied by the existing machine ports.
# Do not derive this allowlist from duplicate symbols: an accidental upper
# implementation must fail the build, not silently override upstream Linux.
MACHINE_DEFINITIONS = {
    "arch/x86/kernel/head64.o": (
        "__pgtable_l5_enabled", "page_offset_base", "pgdir_shift",
        "ptrs_per_p4d", "vmalloc_base", "vmemmap_base",
    ),
    "arch/x86/kernel/head_64.o": (
        "empty_zero_page", "init_top_pgt", "initial_code",
        "level2_kernel_pgt", "level3_kernel_pgt", "phys_base", "smpboot_control",
    ),
    "arch/x86/kernel/setup.o": ("boot_cpu_data", "max_pfn_mapped", "setup_arch"),
    "arch/x86/kernel/setup_percpu.o": (
        "__per_cpu_offset", "cpu_number", "pcpu_populate_pte", "setup_per_cpu_areas",
    ),
    "arch/x86/kernel/cpu/common.o": (
        "__max_threads_per_core", "__preempt_count", "current_task",
        "arch_cpu_finalize_init",
    ),
    "arch/x86/kernel/smpboot.o": ("__cpu_primary_thread_mask", "__max_smt_threads"),
    "arch/x86/kernel/process.o": (
        "arch_cpu_idle", "arch_release_task_struct", "copy_thread",
        "exit_thread",
    ),
    "arch/x86/kernel/process_64.o": (
        "x86_gsbase_read_cpu_inactive", "x86_gsbase_write_cpu_inactive",
        "__show_regs",
    ),
    "arch/x86/kernel/fpu/core.o": ("fpu_thread_struct_whitelist",),
    "arch/x86/kernel/cpu/mtrr/generic.o": ("mtrr_type_lookup",),
    "arch/x86/lib/iomem.o": ("memcpy_fromio", "memcpy_toio", "memset_io"),
    "arch/x86/kernel/fpu/init.o": ("fpu__init_cpu",),
    "arch/x86/kernel/alternative.o": ("text_poke_early",),
    "arch/x86/entry/entry_64.o": ("__switch_to_asm",),
    "arch/x86/mm/init.o": (
        "after_bootmem", "pfn_range_is_mapped", "free_init_pages", "execmem_arch_setup",
    ),
    "arch/x86/mm/init_64.o": (
        "__default_kernel_pte_mask", "__supported_pte_mask", "arch_mm_preinit",
        "arch_sync_kernel_mappings", "kernel_set_to_readonly", "mem_init",
        "vmemmap_populate", "vmemmap_populate_print_last", "mark_rodata_ro",
    ),
    "arch/x86/mm/tlb.o": (
        "__flush_tlb_all", "enter_lazy_tlb", "flush_tlb_kernel_range",
        "switch_mm", "switch_mm_irqs_off", "flush_tlb_mm_range", "arch_tlbbatch_flush",
    ),
    "arch/x86/mm/fault.o": ("pgd_lock",),
    "arch/x86/mm/physaddr.o": ("__virt_addr_valid",),
    "arch/x86/mm/maccess.o": ("copy_from_kernel_nofault_allowed",),
    "arch/x86/kernel/tsc.o": ("sched_clock", "sched_clock_noinstr"),
    "arch/x86/kernel/smp.o": ("smp_ops",),
    "arch/x86/kernel/time.o": ("time_init",),
    "arch/x86/kernel/traps.o": ("trap_init",),
    "arch/x86/kernel/irqinit.o": ("init_IRQ",),
    "arch/x86/kernel/irq_work.o": ("arch_irq_work_raise",),
}

MACHINE_LOCAL_EXPORTS = {
    "arch/x86/kernel/traps.o": ("handle_bug", "do_int3"),
    "arch/x86/mm/fault.o": ("do_user_addr_fault",),
}

# Per-object compile overlays are machine-port input, not source patches.
# Apply these after the complete canonical build so Kbuild recompiles only the
# named unchanged source with the architecture contract it requires.
MACHINE_COMPILE_OVERLAYS = {
    "arch/x86/kernel/traps.o": (
        "-include",
        str(SCRIPT_DIR / "include/linux/kobox_traps_compile.h"),
    ),
    "arch/x86/kernel/fpu/signal.o": (
        "-include",
        str(SCRIPT_DIR / "include/linux/kobox_fpu_signal_compile.h"),
    ),
    "arch/x86/mm/pat/set_memory.o": (
        "-include",
        str(SCRIPT_DIR / "include/linux/kobox_cpa_compile.h"),
    ),
}

WEAK_MACHINE_HOOKS = {
    "mm/maccess.o": ("copy_from_kernel_nofault_allowed",),
    "mm/execmem.o": ("execmem_arch_setup",),
    "init/main.o": ("trap_init",),
    "kernel/irq_work.o": ("arch_irq_work_raise",),
    "kernel/sched/build_policy.o": ("arch_cpu_idle", "arch_cpu_idle_exit"),
    "kernel/fork.o": ("arch_release_task_struct",),
    "mm/mm_init.o": ("arch_mm_preinit", "mem_init"),
    "mm/percpu.o": ("pcpu_populate_pte",),
    "mm/sparse.o": ("vmemmap_populate_print_last",),
    "kernel/sched/build_utility.o": ("sched_clock",),
    "kernel/time/timekeeping.o": ("read_persistent_wall_and_boot_offset",),
}

SOURCES_SPEC = importlib.util.spec_from_file_location(
    "boot_sources", SCRIPT_DIR / "sources.py")
sources = importlib.util.module_from_spec(SOURCES_SPEC)
SOURCES_SPEC.loader.exec_module(sources)

UPSTREAM_STARTUP_ONLY = {
    "kobox_linux_memory_early_boot", "kobox_linux_task_smp_boot",
    "mm_core_init", "sched_init", "workqueue_init_early", "workqueue_init",
    "rcu_init", "srcu_init", "tick_init", "timers_init", "hrtimers_init",
    "softirq_init", "timekeeping_init", "sched_clock_init", "call_function_init",
    "pid_idr_init", "cred_init", "fork_init", "proc_caches_init", "cpu_stop_init",
    "rcu_scheduler_starting", "idle_threads_init", "kthreadd",
    "vfs_caches_init_early", "vfs_caches_init", "mnt_init", "shmem_init",
    "init_rootfs", "pagecache_init", "kmem_cache_init", "kmem_cache_init_late",
}

REQUIRED_MEMORY_CONFIG = (
    "CONFIG_MMU=y", "CONFIG_SHMEM=y", "CONFIG_TMPFS=y", "CONFIG_MEMFD_CREATE=y",
    "CONFIG_SLUB=y", "CONFIG_SPARSEMEM_VMEMMAP=y",
    "CONFIG_MTRR=y", "CONFIG_X86_PAT=y",
)

REQUIRED_DMA_CONFIG = (
    "CONFIG_IOMMU_SUPPORT=y", "CONFIG_IOMMU_API=y", "CONFIG_IOMMU_DMA=y",
    "CONFIG_IOMMU_IOVA=y", "CONFIG_IOMMU_DEFAULT_DMA_STRICT=y",
)

REQUIRED_IRQ_CONFIG = (
    "CONFIG_KOBOX_HOSTED=y", "CONFIG_IRQ_MSI_LIB=y",
    "CONFIG_PCI_MSI=y", "CONFIG_GENERIC_MSI_IRQ=y",
    "CONFIG_IRQ_DOMAIN_HIERARCHY=y", "CONFIG_SPARSE_IRQ=y",
)

REQUIRED_CLIENT_CONFIG = (
    "CONFIG_MULTIUSER=y", "CONFIG_FUTEX=y", "CONFIG_NET=y", "CONFIG_UNIX=y",
    "CONFIG_BINFMT_ELF=y",
)


class BootBuildError(Exception):
    """The canonical boot inputs cannot be preserved for the hosted runtime."""


def validate_config(config):
    task.validate_config(config)
    for required in REQUIRED_MEMORY_CONFIG:
        if required not in config.splitlines():
            raise BootBuildError(f"boot memory gate requires {required}")
    for required in REQUIRED_DMA_CONFIG:
        if required not in config.splitlines():
            raise BootBuildError(f"boot DMA port requires {required}")
    for required in REQUIRED_IRQ_CONFIG:
        if required not in config.splitlines():
            raise BootBuildError(f"boot IRQ port requires {required}")
    for required in REQUIRED_CLIENT_CONFIG:
        if required not in config.splitlines():
            raise BootBuildError(f"boot client port requires {required}")


def validate_source_order(objects):
    if not objects or len(objects) != len(set(objects)):
        raise BootBuildError("empty or duplicate canonical core object set")
    for name in objects:
        path = pathlib.PurePosixPath(name)
        if path.is_absolute() or ".." in path.parts or path.suffix != ".o":
            raise BootBuildError(f"invalid canonical source object: {name}")
    for required in (
        "init/main.o", "kernel/cpu.o", "kernel/smp.o", "kernel/softirq.o",
        "kernel/workqueue.o", "kernel/rcu/tree.o", "kernel/rcu/srcutree.o",
        "mm/shmem.o", "mm/filemap.o", "mm/vmscan.o", "fs/namespace.o",
        "fs/namei.o", "fs/open.o", "fs/read_write.o", "fs/file_table.o",
        "fs/file.o", "fs/inode.o", "fs/dcache.o", "fs/super.o",
        "mm/memory.o", "mm/mprotect.o", "mm/mmap.o", "kernel/fork.o",
        "kernel/cred.o", "kernel/groups.o",
        "fs/exec.o", "fs/binfmt_elf.o",
        "kernel/signal.o", "arch/x86/kernel/signal.o",
        "arch/x86/kernel/fpu/signal.o", "arch/x86/kernel/fpu/core.o",
        "kernel/futex/core.o", "kernel/futex/syscalls.o", "kernel/futex/pi.o",
        "kernel/futex/requeue.o", "kernel/futex/waitwake.o",
        "net/socket.o", "net/core/scm.o", "net/unix/af_unix.o",
        "net/unix/garbage.o",
        "kernel/kthread.o", "arch/x86/mm/fault.o", "arch/x86/mm/pgtable.o",
        "arch/x86/mm/tlb.o",
        "kernel/dma/mapping.o", "lib/scatterlist.o",
        "drivers/iommu/iommu.o", "drivers/iommu/dma-iommu.o", "drivers/iommu/iova.o",
        "kernel/irq/irqdomain.o", "kernel/irq/msi.o", "kernel/irq/manage.o",
        "kernel/irq/chip.o", "drivers/pci/msi/api.o", "drivers/pci/msi/msi.o",
        "drivers/pci/msi/irqdomain.o",
        "drivers/irqchip/irq-msi-lib.o",
    ):
        if required not in objects:
            raise BootBuildError(f"canonical boot core omits {required}")


def input_identity(arguments):
    return {
        name: memory.sha256(arguments.canonical_build_dir / name)
        for name in (".config", "vmlinux", "vmlinux.a")
    }


def prepare_build(arguments, identity):
    target = arguments.provider_build_dir
    marker = target / ".kobox-boot-source.json"
    if target == arguments.canonical_build_dir or target == arguments.source_tree:
        raise BootBuildError("hosted output must not replace an input tree")
    if target.exists():
        if not marker.is_file() or json.loads(marker.read_text()) != identity:
            raise BootBuildError("use a fresh build directory for different boot inputs")
    else:
        shutil.copytree(arguments.canonical_build_dir, target, symlinks=True)
        marker.write_text(json.dumps(identity, sort_keys=True) + "\n")


def section_records(path, objdump):
    records = {}
    for line in task.run([objdump, "--section-headers", path]).splitlines():
        fields = line.split()
        if len(fields) >= 4 and fields[0].isdigit():
            try:
                records[fields[1]] = int(fields[2], 16)
            except ValueError:
                continue
    return records


def boot_sections(records):
    return {
        name: size for name, size in records.items()
        if name.startswith(".initcall") or name in (
            ".con_initcall.init", ".init.setup", ".init.text", ".init.data",
            ".init.rodata", "__param",
        )
    }


def validate_initcalls(canonical, hosted, owner):
    def tables(records):
        return {name: size for name, size in records.items()
                if name.startswith(".initcall") or name == ".con_initcall.init"}

    if tables(canonical) != tables(hosted):
        raise BootBuildError(f"boot initcall tables changed: {owner}")


def compile_linker_script(arguments):
    source = arguments.source_tree / "kobox/boot/runtime.lds.S"
    output = arguments.output_dir / "runtime.lds"
    task.run([
        arguments.cc, "-E", "-P", "-x", "assembler-with-cpp", "-nostdinc",
        "-MD", "-MF", str(output) + ".d",
        "-D__ASSEMBLY__", "-D__ASSEMBLER__", "-DLINKER_SCRIPT",
        *provider.provider_include_flags(
            arguments.source_tree, arguments.provider_build_dir
        ).split(),
        source, "-o", output,
    ])
    return output


def validate_machine_overrides(support_defined, definitions):
    records = []
    for symbol in sorted(support_defined & definitions.keys()):
        for definition in definitions[symbol]:
            owner = definition["source_object"]
            weak = definition["symbol_type"] in ("W", "V")
            if weak:
                allowed = WEAK_MACHINE_HOOKS.get(owner, ())
            else:
                allowed = MACHINE_DEFINITIONS.get(owner, ())
            if symbol not in allowed:
                raise BootBuildError(f"unreviewed upstream override: {owner}:{symbol}")
            records.append({"symbol": symbol, "source_object": owner, "weak": weak})
    return records


def validate_startup_ownership(symbols):
    forbidden = sorted(symbols & UPSTREAM_STARTUP_ONLY)
    if forbidden:
        raise BootBuildError(f"machine port bypasses upstream startup: {forbidden[0]}")


def compile_module_exports(arguments, source_names, support):
    """Let native modpost generate exports for the already-linked arch port.

    The partial link is metadata input only; the final core retains separate
    canonical objects and their native boot/initcall layout.
    """
    root = arguments.output_dir / ".module-exports"
    root.mkdir(parents=True, exist_ok=True)
    selected = [path for name, path in zip(source_names, support)
                if name in ("kobox/task/port.c", "kobox/task/user.c", "kobox/memory/early_boot.c",
                            "kobox/memory/cache_lease.c",
                            "kobox/arch/x86_64/registers.c",
                            "kobox/memory/mmio.c",
                            "kobox/mm/port.c", "kobox/mm/uaccess.c",
                            "kobox/boot/module_exports.c",
                            "kobox/boot/resource_port.c", "kobox/boot/ps2_port.c")]
    task.run([arguments.ld, "-r", "-o", root / "vmlinux.o", *selected])
    task.run([arguments.provider_build_dir / "scripts/mod/modpost", "-M", "-E",
              "-o", "core-module.symvers", "vmlinux.o"], cwd=root)
    exports = [task.compile_support(arguments, str(root / ".vmlinux.export.c"))]
    native = root / "native"
    native.mkdir(parents=True, exist_ok=True)
    shutil.copy2(arguments.provider_build_dir / "vmlinux.o", native / "vmlinux.o")
    task.run([arguments.provider_build_dir / "scripts/mod/modpost", "-M", "-E",
              "-o", "native.symvers", "vmlinux.o"], cwd=native)
    exports.append(task.compile_support(arguments, str(native / ".vmlinux.export.c")))
    return exports


def link_runtime(arguments):
    """Strict fixed-image link; no unresolved host boundary or source patches."""
    arguments.protocol_include = arguments.source_tree.parent / "protocol/generated/include"
    (arguments.output_dir / ".metadata").mkdir(parents=True, exist_ok=True)
    source_names = sources.support_sources(arguments.with_gates,
        arguments.device_profile,
        "CONFIG_VT=y" in (arguments.canonical_build_dir / ".config").read_text().splitlines())
    support = []
    common_cflags = arguments.extra_cflags
    for source in source_names:
        arguments.extra_cflags = common_cflags
        if arguments.drm_exec_profile and source == "kobox/boot/drm_file.c":
            arguments.extra_cflags = [*common_cflags, "-DKOBOX_DRM_EXEC_PROFILE=1"]
        support.append(task.compile_support(arguments, source))
    arguments.extra_cflags = common_cflags
    support.extend(compile_module_exports(arguments, source_names, support))
    support_defined = set().union(*(
        memory.defined_symbols(path, arguments.nm) for path in support
    ))
    support_undefined = set().union(*(
        memory.undefined_symbols(path, arguments.nm) for path in support
    ))
    validate_startup_ownership(support_defined | support_undefined)
    definitions = provider.parse_archive_definitions(arguments.provider_build_dir, arguments.nm)
    overrides = validate_machine_overrides(support_defined, definitions)
    objects = []
    local_exports = []
    relocation_bindings = []
    for owner in provider.canonical_object_order(arguments.provider_build_dir, arguments.ar):
        source = arguments.provider_build_dir / owner
        names = [item["symbol"] for item in overrides
                 if item["source_object"] == owner and not item["weak"]]
        exported = MACHINE_LOCAL_EXPORTS.get(owner, ())
        if exported:
            local = {fields[0] for line in task.run([
                arguments.nm, "--defined-only", "--format=posix", source
            ]).splitlines() if len(fields := line.split()) >= 2 and fields[1] == "t"}
            for name in exported:
                if name not in local or name not in support_undefined:
                    raise BootBuildError(f"native machine helper changed: {owner}:{name}")
                local_exports.append({"source_object": owner, "symbol": name})
        head_cr3_binding = owner == "arch/x86/kernel/head_64.o"
        if names or exported or head_cr3_binding:
            destination = arguments.output_dir / ".objects" / owner
            destination.parent.mkdir(parents=True, exist_ok=True)
            task.run([
                arguments.objcopy, *(f"--weaken-symbol={name}" for name in names),
                *(f"--globalize-symbol={name}" for name in exported),
                *(["--redefine-sym=init_top_pgt=__kobox_head_init_top_pgt"]
                  if head_cr3_binding else []),
                source, destination,
            ])
            objects.append(destination)
            if head_cr3_binding:
                relocation_bindings.append({
                    "source_object": owner,
                    "input_symbol": "init_top_pgt",
                    "link_symbol": "__kobox_head_init_top_pgt",
                    "purpose": "native-head CR3 physical address",
                })
        else:
            objects.append(source)
    # Keep each input separate until the final link. Relinking a merged
    # vmlinux.o would coalesce init text across unrelated source owners.
    response = arguments.output_dir / ".metadata/boot-objects.rsp"
    response.write_text("\n".join(json.dumps(str(path), ensure_ascii=False)
                                  for path in [*objects, *support]) + "\n")
    (arguments.output_dir / "machine-bindings.json").write_text(
        json.dumps({"stage": "link-inputs-not-runtime-certified", "overrides": overrides,
                    "source_patches": [],
                    "native_source_patches": {},
                    "relocation_bindings": relocation_bindings,
                    "local_exports": local_exports,
                    "support_sources": list(source_names),
                    "with_gates": arguments.with_gates,
                    "drm_exec_profile": arguments.drm_exec_profile,
                    "os_backend": arguments.os_backend, "cpu_arch": arguments.cpu_arch},
                   indent=2, sort_keys=True) + "\n"
    )
    cr3_alias = (
        "--defsym=__kobox_head_init_top_pgt=init_top_pgt-"
        f"0x{CORE_LINK_BASE:x}+0x{CORE_PHYSICAL_BASE:x}-0x80000000"
    )
    task.run([
        arguments.ld, "-static", "-Bsymbolic", "-z", "defs",
        "--wrap=kernel_execve", "--wrap=prepare_namespace",
        *(("--wrap=acpi_os_map_memory", "--wrap=acpi_os_unmap_memory",
           "--wrap=acpi_ex_system_memory_space_handler", "--wrap=acpi_ev_system_memory_region_setup",
           "--wrap=acpi_os_read_pci_configuration", "--wrap=acpi_os_write_pci_configuration",
           "--wrap=acpi_os_read_port", "--wrap=acpi_os_write_port",
           "--wrap=acpi_pic_sci_set_trigger", "--wrap=acpi_gsi_to_irq", "--wrap=acpi_os_install_interrupt_handler",
           "--wrap=acpi_os_remove_interrupt_handler")
          if arguments.device_profile in ("acpi-power", "i2c-touchpad") else ()),
        *(("--wrap=acpi_pci_irq_enable", "--wrap=acpi_pci_irq_disable")
          if arguments.device_profile == "i2c-touchpad" else ()),
        *(("--wrap=iommu_dma_map_sg", "--wrap=iommu_dma_unmap_sg")
          if arguments.device_profile == "i915" else ()),
        "--wrap=ioremap_page_range",
        "--wrap=get_vm_area_caller", "--wrap=memtype_kernel_map_sync",
        "--wrap=set_direct_map_invalid_noflush",
        "--wrap=set_direct_map_default_noflush",
        "--wrap=set_direct_map_valid_noflush",
        "--build-id=none", cr3_alias,
        "--script=" + str(arguments.output_dir / "runtime.lds"),
        "-o", arguments.output_dir / "linux-boot-runtime.so",
        "@" + str(response),
    ])
    print(task.run([
        sys.executable, SCRIPT_DIR / "inspect_core.py",
        "--core", arguments.output_dir / "linux-boot-runtime.so",
        "--inputs", arguments.output_dir / "linux-boot-inputs.json",
        "--nm", arguments.nm,
    ]).strip(), flush=True)


def build_inputs(arguments):
    config = (arguments.canonical_build_dir / ".config").read_text()
    validate_config(config)
    identity = input_identity(arguments)
    objects = provider.canonical_object_order(
        arguments.canonical_build_dir, arguments.ar
    )
    validate_source_order(objects)
    prepare_build(arguments, identity)
    arguments.architecture_include = arguments.source_tree / "kobox/task/include"
    arguments.extra_include_dirs = [
        arguments.canonical_build_dir / "security/selinux",
        arguments.source_tree / "kobox/boot/include",
        arguments.source_tree.parent / "protocol/include",
    ]
    arguments.architecture = "x86"
    arguments.kernel_release = (
        arguments.canonical_build_dir / "include/config/kernel.release"
    ).read_text().strip()
    arguments.extra_cflags = ["-DKOBOX_BOOT_RUNTIME=1",
                              f"-DKOBOX_BOOT_GPU={int(arguments.device_profile in ('gpu', 'amdgpu', 'i915'))}",
                              f"-DKOBOX_BOOT_VIRTIO_GPU={int(arguments.device_profile == 'gpu')}",
                              f"-DKOBOX_BOOT_I915={int(arguments.device_profile == 'i915')}",
                              f"-DKOBOX_BOOT_AMDGPU={int(arguments.device_profile == 'amdgpu')}",
                              f"-DKOBOX_BOOT_NET={int(arguments.device_profile in ('virtio-net', 'network', 'wifi'))}",
                              f"-DKOBOX_BOOT_WIFI={int(arguments.device_profile == 'wifi')}",
                              f"-DKOBOX_BOOT_INPUT={int(arguments.device_profile in ('usb-hid', 'usb-storage', 'ps2', 'i2c-touchpad'))}",
                              f"-DKOBOX_BOOT_PS2={int(arguments.device_profile == 'ps2')}",
                              f"-DKOBOX_BOOT_BLOCK={int(arguments.device_profile in ('usb-storage', 'nvme'))}",
                              f"-DKOBOX_BOOT_AUDIO={int(arguments.device_profile == 'virtio-sound')}",
                              f"-DKOBOX_BOOT_POWER={int(arguments.device_profile in ('acpi-power', 'i2c-touchpad'))}",
                              f"-DKOBOX_BOOT_FS={int(arguments.device_profile == 'storage')}"]
    if arguments.with_gates:
        arguments.extra_cflags.append("-DKOBOX_RUNTIME_GATES=1")
    if arguments.fs_internal_bench:
        if arguments.device_profile != "storage":
            raise BootBuildError("FS internal benchmark requires the storage profile")
        arguments.extra_cflags.append("-DKOBOX_FS_INTERNAL_BENCH=1")
        if arguments.fs_bench_elapsed_only:
            arguments.extra_cflags.append("-DKOBOX_FS_BENCH_ELAPSED_ONLY=1")
        else:
            arguments.extra_cflags.append("-DKOBOX_FS_SERVICE_PROFILE=1")
    elif arguments.fs_bench_elapsed_only:
        raise BootBuildError("elapsed-only measurement requires --fs-internal-bench")
    if arguments.fs_matched_bench:
        if not arguments.fs_internal_bench or not arguments.fs_inline_disabled or any((
                arguments.fs_cache_matrix, arguments.fs_handoff_bench_only,
                arguments.fs_publication_bench, arguments.fs_executor_bench)):
            raise BootBuildError("matched benchmark requires internal benchmark, disabled inline, and no other workload")
        arguments.extra_cflags.append("-DKOBOX_FS_MATCHED_BENCH=1")
    if arguments.fs_handoff_bench_only:
        if not arguments.fs_internal_bench or not arguments.fs_bench_elapsed_only:
            raise BootBuildError("handoff-only measurement requires elapsed-only FS benchmark")
        arguments.extra_cflags.append("-DKOBOX_FS_HANDOFF_BENCH_ONLY=1")
    if arguments.fs_cache_matrix:
        if not arguments.fs_internal_bench or not arguments.fs_bench_elapsed_only or arguments.fs_handoff_bench_only or arguments.fs_publication_bench:
            raise BootBuildError("cache matrix requires elapsed-only FS benchmark without other workloads")
        arguments.extra_cflags.append("-DKOBOX_FS_CACHE_MATRIX=1")
    if arguments.fs_cache_diagnostic:
        if not arguments.fs_cache_matrix:
            raise BootBuildError("cache diagnostics require --fs-cache-matrix")
        arguments.extra_cflags.append("-DKOBOX_FS_CACHE_DIAGNOSTIC=1")
    if arguments.fs_cache_stages:
        if not arguments.fs_cache_matrix or arguments.fs_cache_diagnostic:
            raise BootBuildError("cache stages require --fs-cache-matrix without I/O diagnostics")
        arguments.extra_cflags.append("-DKOBOX_FS_CACHE_STAGES=1")
    if arguments.fs_recycle_control:
        if not arguments.fs_cache_matrix or arguments.fs_cache_diagnostic or arguments.fs_cache_stages:
            raise BootBuildError("recycle control requires cache matrix without other probes")
        arguments.extra_cflags.append("-DKOBOX_FS_RECYCLE_CONTROL=1")
    if arguments.fs_tail_trace:
        if not arguments.fs_recycle_control:
            raise BootBuildError("tail trace requires --fs-recycle-control")
        arguments.extra_cflags.append("-DKOBOX_FS_TAIL_TRACE=1")
    if arguments.fs_publication_bench:
        if not arguments.fs_internal_bench or not arguments.fs_bench_elapsed_only or arguments.fs_handoff_bench_only:
            raise BootBuildError("publication measurement requires elapsed-only FS benchmark, not handoff-only")
        arguments.extra_cflags.append("-DKOBOX_FS_PUBLICATION_BENCH=1")
    if arguments.fs_executor_bench:
        if not arguments.fs_publication_bench or not arguments.fs_inline_disabled:
            raise BootBuildError("executor comparison requires publication benchmark and worker-only control")
        arguments.extra_cflags.append("-DKOBOX_FS_EXECUTOR_BENCH=1")
    if arguments.fs_inline_disabled:
        # Comparison control only: every data request goes to a worker, as
        # before inline (nowait) owner execution existed.
        arguments.extra_cflags.append("-DKOBOX_FS_INLINE_DISABLED=1")
    if arguments.percpu_generic_irq:
        # Comparison control only: the upstream IRQ-disabling this_cpu_*()
        # fallback instead of the notification-masked one in provider_percpu.h.
        arguments.extra_cflags.append("-DKOBOX_PERCPU_GENERIC_IRQ=1")
    elif arguments.device_profile == "storage":
        # Upstream x86 %gs-relative per-CPU operations on a host-set GS base
        # (runtime/host.h). Other profiles keep the masked generic form until
        # they are validated on their own hardware paths.
        arguments.extra_cflags.append("-DKOBOX_PERCPU_SEGMENT=1")

    print(f"Compiling all {len(objects)} canonical boot objects", flush=True)
    # vmlinux_o is the upstream full-tree target, including lib-y inputs.
    # Explicit .a/.o targets activate Kbuild's single-file mode, which can
    # reuse stale archives without descending into their owning directories.
    memory.compile_linux_objects(
        arguments, ["vmlinux.a", "vmlinux.o"], build_targets=["vmlinux_o"]
    )
    common_cflags = arguments.extra_cflags
    overlays = dict(MACHINE_COMPILE_OVERLAYS)
    if arguments.device_profile in ("acpi-power", "i2c-touchpad"):
        overlays["drivers/acpi/ec.o"] = (
            "-include", str(SCRIPT_DIR / "include/kobox/power_ec_io.h"),
        )
    for source_object, flags in overlays.items():
        if source_object == "arch/x86/kernel/traps.o":
            trap_source = (arguments.source_tree / "arch/x86/kernel/traps.c").read_text()
            if trap_source.count("TASK_SIZE_MAX") != 2 or trap_source.count("if (addr < TASK_SIZE_MAX)") != 2:
                raise BootBuildError("upstream trap address checks changed; review the hosted text overlay")
        if source_object == "drivers/acpi/ec.o":
            # ec.c defines pr_fmt itself. Its forced I/O header must never
            # reach Kbuild's prerequisite objects such as asm-offsets.o.
            arguments.extra_cflags = common_cflags
            memory.compile_linux_objects(arguments, [source_object],
                extra_make_args=["CFLAGS_ec.o=" + " ".join(flags)])
        else:
            arguments.extra_cflags = [*common_cflags, *flags]
            memory.compile_linux_objects(arguments, [source_object])
    arguments.extra_cflags = common_cflags
    if provider.canonical_object_order(arguments.provider_build_dir, arguments.ar) != objects:
        raise BootBuildError("Kbuild changed canonical core membership or input order")
    if (arguments.provider_build_dir / ".config").read_bytes() != (
        arguments.canonical_build_dir / ".config"
    ).read_bytes():
        raise BootBuildError("Kbuild changed the canonical boot configuration")
    records = []
    for owner in objects:
        original = boot_sections(section_records(
            arguments.canonical_build_dir / owner, arguments.objdump
        ))
        hosted = boot_sections(section_records(
            arguments.provider_build_dir / owner, arguments.objdump
        ))
        validate_initcalls(original, hosted, owner)
        records.append({
            "source_object": owner,
            "sha256": memory.sha256(arguments.provider_build_dir / owner),
            "canonical_boot_sections": original,
            "hosted_boot_sections": hosted,
        })
    if not any(record["hosted_boot_sections"].get(".init.text") for record in records):
        raise BootBuildError("hosted boot core has lost its init text")
    arguments.output_dir.mkdir(parents=True, exist_ok=True)
    linker_script = compile_linker_script(arguments)
    manifest = {
        "format": "kobox-linux-boot-inputs-dev",
        "stage": "compiled-inputs-not-runtime-certified",
        "root_symbol": "start_kernel",
        "with_gates": arguments.with_gates,
        "os_backend": arguments.os_backend,
        "cpu_arch": arguments.cpu_arch,
        "root_source": "init/main.o",
        "linux": identity,
        "required_memory_config": list(REQUIRED_MEMORY_CONFIG),
        "extra_cflags": arguments.extra_cflags,
        "machine_compile_overlays": overlays,
        "linker_script": {
            "source": "kobox/boot/runtime.lds.S",
            "source_sha256": memory.sha256(
                arguments.source_tree / "kobox/boot/runtime.lds.S"
            ),
            "preprocessed_sha256": memory.sha256(linker_script),
        },
        "objects": records,
    }
    (arguments.output_dir / "linux-boot-inputs.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n"
    )
    if arguments.link:
        link_runtime(arguments)
    if arguments.module_inventory:
        if not arguments.link:
            raise BootBuildError("hosted modules require a linked boot runtime")
        compile_hosted_modules(arguments)


def compile_hosted_modules(arguments):
    inventory = json.loads(arguments.module_inventory.read_text(encoding="utf-8"))
    expected = {"usb-hid": "usb-hid-xhci", "usb-storage": "usb-storage-xhci",
                "nvme": "nvme", "virtio-net": "virtio-net",
                "network": "network", "wifi": "wifi", "amdgpu": "amdgpu", "i915": "i915", "storage": "storage",
                "virtio-sound": "virtio-sound", "ps2": "ps2", "acpi-power": "acpi-power",
                "i2c-touchpad": "i2c-touchpad"}
    if inventory.get("format") != "kobox-linux-driver-closure-inventory-dev" or \
            inventory.get("profile") != expected.get(arguments.device_profile):
        raise BootBuildError("hosted module inventory does not match the runtime profile")
    modules = inventory.get("modules")
    if not isinstance(modules, list) or not modules:
        raise BootBuildError("hosted module inventory is empty")
    symvers = arguments.output_dir / ".module-exports/core-module.symvers"
    if not symvers.is_file():
        raise BootBuildError("hosted core export table is missing")
    output = arguments.output_dir / "modules"
    seen = set()
    module_objects = []
    for item in modules:
        path = item.get("path") if isinstance(item, dict) else None
        if not isinstance(path, str) or not path.endswith(".ko") or \
                pathlib.PurePosixPath(path).is_absolute() or \
                ".." in pathlib.PurePosixPath(path).parts or path in seen or \
                not (arguments.canonical_build_dir / path).is_file():
            raise BootBuildError(f"invalid hosted module path: {path}")
        seen.add(path)
        module_objects.append(str(pathlib.PurePosixPath(path).with_suffix(".o")))
    # In-tree Kbuild modpost does not consume KBUILD_EXTRA_SYMBOLS. Compile the
    # unchanged sources with hosted headers, then invoke upstream modpost with
    # the complete closure and port exports. Missing imports remain fatal.
    base_flags = arguments.extra_cflags
    segment = "-DKOBOX_PERCPU_SEGMENT=1" in base_flags
    # The in-kernel module loader accepts direct PC-relative relocations, not
    # the large-model GOT entries emitted by the boot-core support build.
    arguments.extra_cflags = [*base_flags, "-fPIE", "-mcmodel=small",
                              "-fdirect-access-external-data", "-fno-jump-tables",
                              "-include", str(arguments.source_tree /
                                  "kobox/boot/include/kobox/module_visibility.h")]
    if arguments.device_profile == "ps2":
        module_base_flags = list(arguments.extra_cflags)
        module_jobs = arguments.jobs
        # Single-object goals under input/serio match both drivers/input/
        # and drivers/input/serio/ in upstream drivers/Makefile. Parallel
        # recursive makes otherwise race on the same .o/.d; compile each
        # unchanged module serially, keeping the boot-core build parallel.
        arguments.jobs = 1
        for module_object in module_objects:
            arguments.extra_cflags = list(module_base_flags)
            if module_object == "drivers/input/serio/i8042.o":
                arguments.extra_cflags.extend(["-include", str(arguments.source_tree /
                    "kobox/boot/include/kobox/ps2_io_compile.h")])
            memory.compile_linux_objects(arguments, [module_object])
        arguments.extra_cflags = module_base_flags
        memory.compile_linux_objects(arguments, [], build_targets=["modules_prepare"])
        arguments.jobs = module_jobs
    else:
        memory.compile_linux_objects(arguments, module_objects,
                                     build_targets=[*module_objects, "modules_prepare"])
    for name in module_objects:
        source = arguments.provider_build_dir / name
        if not source.with_suffix(".mod").is_file():
            raise BootBuildError(f"hosted module manifest is missing: {name}")
        # A masked generic core gives host threads no GS base: any %gs access
        # is an upstream per-CPU form that escaped the provider headers. A
        # segment core sets that base, and modules share its operations.
        if not segment and "%gs:" in task.run([arguments.objdump, "-d", source]):
            raise BootBuildError(f"hosted module still uses host GS: {name}")
    # Keep the canonical upstream module object untouched. The owned i915
    # adapter needs real private headers/functions, so link it into a separate
    # staged input before modpost (not as a post-build binary patch).
    module_inputs = {}
    for name in module_objects:
        source = arguments.provider_build_dir / name
        if arguments.device_profile == "i915" and name == "drivers/gpu/drm/i915/i915.o":
            saved_flags = arguments.extra_cflags
            arguments.extra_cflags = [*saved_flags, "-DMODULE", '-DKBUILD_MODNAME="i915"',
                '-DKBUILD_BASENAME="kobox_i915_mapping"', "-D__KBUILD_MODNAME=kmod_i915",
                "-I" + str(arguments.source_tree / "drivers/gpu/drm/i915")]
            try:
                adapter = task.compile_support(arguments, "kobox/gem/i915_mapping.c")
                display_trace = task.compile_support(arguments, "kobox/gem/i915_display_trace.c")
                rps_trace = task.compile_support(arguments, "kobox/gem/i915_rps_trace.c")
                memory_region = task.compile_support(arguments, "kobox/gem/i915_memory_region.c")
                pt_stash = task.compile_support(arguments, "kobox/gem/i915_pt_stash.c")
                dsb_cache = task.compile_support(arguments, "kobox/gem/i915_dsb_cache.c")
                vmap_cache = task.compile_support(arguments, "kobox/gem/i915_vmap_cache.c")
            finally:
                arguments.extra_cflags = saved_flags
            staged = arguments.output_dir / ".owned-modules" / name
            staged.parent.mkdir(parents=True, exist_ok=True)
            task.run([arguments.ld, "-r", "-o", staged,
                      "--wrap=drm_atomic_helper_wait_for_flip_done",
                      "--wrap=drm_vblank_work_schedule",
                      "--wrap=drm_crtc_arm_vblank_event",
                      "--wrap=intel_rps_driver_register",
                      "--wrap=intel_rps_driver_unregister",
                      "--wrap=intel_dsb_prepare", "--wrap=intel_dsb_wait",
                      "--wrap=intel_dsb_buffer_create", "--wrap=intel_dsb_buffer_cleanup",
                      "--wrap=intel_display_driver_remove", "--wrap=intel_display_driver_suspend",
                      "--wrap=vmap", "--wrap=vunmap",
                      "--wrap=i915_gem_execbuffer2_ioctl", "--wrap=i915_vm_map_pt_stash",
                      "--wrap=i915_vm_free_pt_stash", "--wrap=intel_memory_region_create",
                      source, adapter, display_trace, rps_trace, vmap_cache, dsb_cache, pt_stash, memory_region])
            shutil.copy2(source.with_suffix(".mod"), staged.with_suffix(".mod"))
            source = staged
        if arguments.device_profile == "i915" and name == "drivers/gpu/drm/drm.o":
            adapter = task.compile_support(arguments, "kobox/boot/drm_hotplug.c")
            staged = arguments.output_dir / ".owned-modules" / name
            staged.parent.mkdir(parents=True, exist_ok=True)
            task.run([arguments.ld, "-r", "-o", staged, "--wrap=kobject_uevent_env",
                      source, adapter])
            shutil.copy2(source.with_suffix(".mod"), staged.with_suffix(".mod"))
            source = staged
        module_inputs[name] = source
    task.run([
        arguments.provider_build_dir / "scripts/mod/modpost", "-M", "-E",
        "-i", arguments.output_dir / ".module-exports/native/native.symvers",
        "-i", symvers, "-o", "hosted-modules.symvers",
        *(module_inputs[name] for name in module_objects),
    ], cwd=arguments.provider_build_dir)
    arguments.protocol_include = arguments.source_tree.parent / "protocol/generated/include"
    (arguments.output_dir / ".metadata").mkdir(parents=True, exist_ok=True)
    module_flags = arguments.extra_cflags
    for path in sorted(seen):
        source = module_inputs[str(pathlib.PurePosixPath(path).with_suffix(".o"))]
        name = source.stem.replace("-", "_")
        arguments.extra_cflags = [*module_flags, "-DMODULE", f'-DKBUILD_MODNAME="{name}"',
                                  f'-DKBUILD_BASENAME="{name}"',
                                  f"-D__KBUILD_MODNAME=kmod_{name}"]
        metadata = task.compile_support(arguments, str(source.with_suffix(".mod.c")))
        common = task.compile_support(arguments, "scripts/module-common.c")
        destination = output / path
        destination.parent.mkdir(parents=True, exist_ok=True)
        task.run([arguments.ld, "-r", "-T",
                  arguments.provider_build_dir / "scripts/module.lds", "-o",
                  destination, source, metadata, common])
        if not segment and "%gs:" in task.run([arguments.objdump, "-d", destination]):
            raise BootBuildError(f"hosted module still uses host GS: {path}")
        record = json.loads(task.run([
            "llvm-readobj" + arguments.llvm, "--elf-output-style=JSON",
            "--sections", "--relocations", destination,
        ]))[0]
        sections = {entry["Section"]["Index"]: entry["Section"]
                    for entry in record["Sections"]}
        allowed = {"R_X86_64_NONE", "R_X86_64_64", "R_X86_64_PC32",
                   "R_X86_64_PLT32", "R_X86_64_PC64"}
        for group in record["Relocations"]:
            section = sections[group["SectionIndex"]]
            if not section["Flags"]["Value"] & 2:  # SHF_ALLOC
                continue
            for entry in group["Relocs"]:
                kind = entry["Relocation"]["Type"]["Name"]
                if kind not in allowed:
                    raise BootBuildError(
                        f"hosted module relocation {kind} in {path} "
                        f"section {section['Name']['Name']} is unsupported")
    arguments.extra_cflags = base_flags


def parse_arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("source-tree", "canonical-build-dir", "provider-build-dir", "output-dir"):
        parser.add_argument("--" + name, required=True, type=pathlib.Path)
    parser.add_argument("--os-backend", choices=("linux",), default="linux")
    parser.add_argument("--cpu-arch", choices=("x86_64",), default="x86_64")
    parser.add_argument("--with-gates", action="store_true",
                        help="Link test workloads; omitted for the production core")
    parser.add_argument("--fs-inline-disabled", action="store_true",
                        help="comparison control: never execute FS requests inline on the ring owner")
    parser.add_argument("--percpu-generic-irq", action="store_true",
                        help="comparison control: build upstream's IRQ-disabling this_cpu_*() fallback")
    parser.add_argument("--fs-internal-bench", action="store_true",
                        help="Run IPC-free FS diagnostics before READY; off in production")
    parser.add_argument("--fs-matched-bench", action="store_true",
                        help="Match owned buffers/scope/recycle between same-task and forced-worker measurements")
    parser.add_argument("--fs-bench-elapsed-only", action="store_true",
                        help="Keep the FS benchmark workload without hot-path diagnostic probes")
    parser.add_argument("--fs-cache-matrix", action="store_true",
                        help="Expanded warm/cold single-flight workload, without IPC/LPR")
    parser.add_argument("--fs-cache-diagnostic", action="store_true",
                        help="Log selected per-operation CPU and block-I/O counters outside timing")
    parser.add_argument("--fs-cache-stages", action="store_true",
                        help="Diagnostic wrapper timing of encode/submit/wait/inspect/recycle")
    parser.add_argument("--fs-recycle-control", action="store_true",
                        help="Diagnostic same-binary alternating private-payload scrub control")
    parser.add_argument("--fs-tail-trace", action="store_true",
                        help="Correlate slow warm metadata requests with native adapter traces")
    parser.add_argument("--fs-handoff-bench-only", action="store_true",
                        help="Measure two same-CPU Linux tasks without filesystem operations")
    parser.add_argument("--fs-publication-bench", action="store_true",
                        help="Compare owner/worker publication into private buffers, without IPC/LPR")
    parser.add_argument("--fs-executor-bench", action="store_true",
                        help="Compare private executor intake/recycle against worker-only submit/collect")
    parser.add_argument("--device-profile", choices=("gpu", "usb-hid", "usb-storage", "nvme",
                                                     "virtio-net", "network", "wifi", "amdgpu", "i915", "storage", "virtio-sound", "ps2", "acpi-power", "i2c-touchpad", "console"),
                        default="gpu", help="Select a hosted device profile")
    parser.add_argument("--drm-exec-profile", action="store_true",
                        help="Opt-in bounded EXECBUFFER stage timing in the owned DRM bridge")
    parser.add_argument("--cc", default="clang-18")
    parser.add_argument("--ld", default="ld.lld")
    parser.add_argument("--llvm", default="-18")
    parser.add_argument("--ar", default="llvm-ar-18")
    parser.add_argument("--objdump", default="llvm-objdump-18")
    parser.add_argument("--nm", default="llvm-nm-18")
    parser.add_argument("--objcopy", default="llvm-objcopy-18")
    parser.add_argument("--link", action="store_true", help="attempt the strict runtime link")
    parser.add_argument("--module-inventory", type=pathlib.Path,
                        help="compile the declared .ko closure with hosted arch headers")
    parser.add_argument("--make", default="make")
    parser.add_argument("--jobs", type=int, default=4)
    arguments = parser.parse_args()
    for name in ("source_tree", "canonical_build_dir", "provider_build_dir", "output_dir"):
        setattr(arguments, name, getattr(arguments, name).resolve())
    if arguments.module_inventory:
        arguments.module_inventory = arguments.module_inventory.resolve()
    return arguments


def main():
    try:
        build_inputs(parse_arguments())
    except (BootBuildError, task.TaskBuildError, memory.MemoryBuildError,
            provider.ProviderBuildError, OSError, ValueError) as error:
        print(f"Linux hosted boot build: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
