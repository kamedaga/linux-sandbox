// SPDX-License-Identifier: GPL-2.0-only
#include <linux/mm.h>
#include "../memory/reporting.h"
#include "intel_memory_region.h"

extern typeof(intel_memory_region_create) __real_intel_memory_region_create;
extern typeof(intel_memory_region_create) __wrap_intel_memory_region_create;

struct intel_memory_region *
__wrap_intel_memory_region_create(struct drm_i915_private *i915,
    resource_size_t start, resource_size_t size, resource_size_t min_page_size,
    resource_size_t io_start, resource_size_t io_size, u16 type, u16 instance,
    const struct intel_memory_region_ops *ops)
{
    /* i915 takes a one-time size snapshot for shmem and uses it as the
     * per-object limit on every subsequent pin. Guest RAM can grow. */
    if (type == INTEL_MEMORY_SYSTEM && !start && !io_size)
        size = kobox_linux_resident_capacity() << PAGE_SHIFT;
    return __real_intel_memory_region_create(i915, start, size, min_page_size,
        io_start, io_size, type, instance, ops);
}
