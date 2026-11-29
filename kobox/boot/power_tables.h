/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KOBOX_POWER_TABLES_H
#define KOBOX_POWER_TABLES_H
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#endif

/* The input is the immutable sequence copied by seed0boot. With image NULL
 * return the exact allocation size. Otherwise construct a new RSDP at image,
 * whose addresses refer only to the supplied sandbox physical allocation. */
int kobox_power_tables_build(const void *snapshot, size_t bytes, void *image,
			     size_t capacity, uint64_t physical, size_t *required);
#ifdef __KERNEL__
struct kobox_linux_boot_layout;
void kobox_power_report_events(void);
void kobox_power_sci_dispatch(void);
int kobox_power_acpi_init(const struct kobox_linux_boot_layout *layout);
#endif
#endif
