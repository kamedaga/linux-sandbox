/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KOBOX_POWER_ECAM_H
#define KOBOX_POWER_ECAM_H
#include <acpi/acpi.h>
#include "../../drivers/acpi/acpica/accommon.h"
#include "../../drivers/acpi/acpica/acevents.h"
#ifndef __KERNEL__
#include <stdbool.h>
#endif

/* Firmware can use the secondary-bus byte of an absent bridge (0xff)
 * to probe its child's PCI ID through a SystemMemory OperationRegion. Such
 * a probe has no physical target. Establish the AML parent chain and the
 * missing bridge independently before answering an identification read. */
static bool integer_property(struct acpi_namespace_node *node, char *name,
                             bool optional, u64 *value)
{
    acpi_status s = acpi_ut_evaluate_numeric_object(name, node, value);
    if (s == AE_NOT_FOUND && optional) {
        *value = 0;
        return true;
    }
    return ACPI_SUCCESS(s);
}

static bool absent_pci_child(const struct acpi_mcfg_allocation *r,
                             union acpi_operand_object *obj, u64 addr, u32 width)
{
    if (r->end_bus_number == 255 || addr < r->address) return false;
    u64 off = addr - r->address;
    if ((off >> 20) != 255 || (off & 4095) + width / 8 > 4 ||
        (obj->region.address & 4095) || obj->region.length > 4096) return false;
    struct acpi_namespace_node *child = obj->region.node->parent;
    struct acpi_namespace_node *bridge = child ? child->parent : NULL;
    struct acpi_namespace_node *root = bridge ? bridge->parent : NULL;
    if (!root || child->type != ACPI_TYPE_DEVICE || bridge->type != ACPI_TYPE_DEVICE ||
        root->type != ACPI_TYPE_DEVICE || !acpi_ev_is_pci_root_bridge(root)) return false;
    u64 segment, bus, parent_adr, child_adr;
    if (!integer_property(root, "_SEG", true, &segment) || segment != r->pci_segment ||
        !integer_property(root, "_BBN", true, &bus) ||
        bus < r->start_bus_number || bus > r->end_bus_number ||
        !integer_property(bridge, "_ADR", false, &parent_adr) || (parent_adr & ~0x1f0007ULL) ||
        !integer_property(child, "_ADR", false, &child_adr) ||
        child_adr != (((off >> 15) & 31) << 16 | ((off >> 12) & 7))) return false;
    struct acpi_pci_id id = { .segment = segment, .bus = bus,
        .device = parent_adr >> 16, .function = parent_adr & 7 };
    u64 vendor;
    return ACPI_SUCCESS(acpi_os_read_pci_configuration(&id, 0, &vendor, 16)) && vendor == 0xffff;
}

/* AE_NOT_EXIST leaves ordinary SystemMemory to the platform grant. */
static acpi_status power_ecam_read(const struct acpi_table_mcfg *mcfg,
                                   union acpi_operand_object *obj, u64 addr, u32 width, u64 *value,
                                   bool *absent)
{
    if (absent) *absent = false;
    if (!obj || !value || (width != 8 && width != 16 && width != 32 && width != 64))
        return AE_BAD_PARAMETER;
    if (addr < obj->region.address || width/8 > obj->region.length ||
        addr - obj->region.address > obj->region.length - width/8) return AE_BAD_ADDRESS;
    if (mcfg) {
        const struct acpi_mcfg_allocation *ranges = (const void *)(mcfg + 1);
        size_t count = (mcfg->header.length - sizeof(*mcfg)) / sizeof(*ranges);
        const struct acpi_mcfg_allocation *match = NULL;
        for (size_t i = 0; i < count; ++i) {
            const struct acpi_mcfg_allocation *r = &ranges[i];
            if (!r->address || (r->address & 0xfffff) ||
                r->end_bus_number < r->start_bus_number ||
                r->address > (~(u64)0) - (((u64)r->end_bus_number + 1) << 20))
                return AE_BAD_DATA;
            u64 first = r->address + ((u64)r->start_bus_number << 20);
            u64 end = r->address + (((u64)r->end_bus_number + 1) << 20);
            if (addr >= end || (addr < first && first - addr >= width / 8)) continue;
            if (match || addr < first || end - addr < width / 8 ||
                (addr & 4095) + width / 8 > 4096) return AE_ACCESS;
            match = r;
        }
        if (match) {
            u64 off = addr - match->address;
            struct acpi_pci_id id = { .segment = match->pci_segment, .bus = off >> 20,
                .device = (off >> 15) & 31, .function = (off >> 12) & 7 };
            return acpi_os_read_pci_configuration(&id, off & 4095, value, width);
        }
        /* Only the synchronous discovery interpreter can re-enter AML here.
         * Linux may still hold its namespace lock during DSDT loading. */
        for (size_t i = 0; absent && i < count; ++i) {
            if (absent_pci_child(&ranges[i], obj, addr, width)) {
                *absent = true;
                *value = (~(u64)0) >> (64 - width);
                return AE_OK;
            }
        }
    }
    return AE_NOT_EXIST;
}
#endif
