// SPDX-License-Identifier: GPL-2.0-only

#include <linux/export.h>
#include <linux/sched/task_stack.h>
#include <asm/current.h>
#include <asm/irqflags.h>
#include <asm/percpu.h>
#include <asm/preempt.h>
#include <asm/io.h>
#include "../mm/port.h"
#if !defined(KOBOX_BOOT_GPU) || KOBOX_BOOT_GPU
#include "drm_file.h"
#if KOBOX_BOOT_I915
#include "../memory/reporting.h"
EXPORT_SYMBOL_GPL(kobox_linux_resident_capacity);
#endif
#include "../arch/x86_64/host_call.h"

static void (*host_hotplug)(void);
void kobox_linux_set_hotplug(void (*notify)(void))
{
    WRITE_ONCE(host_hotplug, notify);
}
void kobox_linux_drm_hotplug(void)
{
    void (*notify)(void) = READ_ONCE(host_hotplug);
    if (notify)
        kobox_host_call((notify(), 0));
}
EXPORT_SYMBOL_GPL(kobox_linux_drm_hotplug);
#endif
#include "resource_port.h"

/* Hosted module instructions use the same arch boundary as built-in code.
 * Upstream modpost generates the actual ksymtab and symbol-version records.
 */
EXPORT_SYMBOL_GPL(kobox_provider_current_task);
EXPORT_SYMBOL_GPL(kobox_task_object_is_on_stack);
#ifndef KOBOX_PERCPU_SEGMENT
/* Only masked generic per-CPU code calls these. A segment core's modules are
 * built with the same %gs-relative operations and reference neither. */
EXPORT_SYMBOL_GPL(kobox_provider_current_percpu_offset);
#endif
/* Loadable drivers use these hosted CPU/IRQ hooks through the same header
 * overlays as the boot core; modpost must see their real core exports. */
EXPORT_SYMBOL_GPL(kobox_provider_current_cpu_id);
EXPORT_SYMBOL_GPL(kobox_provider_irq_save_flags);
EXPORT_SYMBOL_GPL(kobox_provider_irq_save);
EXPORT_SYMBOL_GPL(kobox_provider_irq_restore);
EXPORT_SYMBOL_GPL(kobox_provider_irq_disable);
EXPORT_SYMBOL_GPL(kobox_provider_irq_enable);
#ifndef KOBOX_PERCPU_SEGMENT
EXPORT_SYMBOL_GPL(kobox_provider_preempt_save);
EXPORT_SYMBOL_GPL(kobox_provider_preempt_restore);
#endif
EXPORT_SYMBOL_GPL(kobox_vm_space_create);
EXPORT_SYMBOL_GPL(kobox_vm_space_bind);
EXPORT_SYMBOL_GPL(kobox_vm_space_destroy);
EXPORT_SYMBOL_GPL(kobox_vm_resolve_fault);
EXPORT_SYMBOL_GPL(kobox_linux_resource_bind);
#if !defined(KOBOX_BOOT_GPU) || KOBOX_BOOT_GPU
EXPORT_SYMBOL_GPL(kobox_linux_drm_i915_mapping_get);
EXPORT_SYMBOL_GPL(kobox_linux_drm_i915_mapping_put);
EXPORT_SYMBOL_GPL(kobox_linux_drm_mapping_register);
EXPORT_SYMBOL_GPL(kobox_linux_drm_mapping_unregister);
EXPORT_SYMBOL_GPL(kobox_linux_drm_poll_events);
EXPORT_SYMBOL_GPL(kobox_linux_drm_read_events);
#endif
EXPORT_SYMBOL_GPL(kobox_mmio_read);
EXPORT_SYMBOL_GPL(kobox_mmio_write);
