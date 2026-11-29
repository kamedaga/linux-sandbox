// SPDX-License-Identifier: GPL-2.0-only
#include <linux/acpi.h>
#include <linux/memblock.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/rcupdate.h>
#include <asm/io.h>
#include <asm/x86_init.h>

#include "power_tables.h"
#include "diagnostic.h"
#include "power_ecam.h"
#include "host.h"
#include "../arch/x86_64/host_call.h"

static const struct kobox_linux_boot_layout *power_host;

/* The boot layout and its grants survive for the life of this machine.
 * Slab is available here, before ACPI enumerates the pinctrl device. */
static int __init register_gpio_windows(void)
{
	static struct kobox_mmio_region *regions[5];
	size_t i;
	int err;

	if (!power_host)
		return 0;
	if (power_host->gpio_window_count > ARRAY_SIZE(regions))
		return -EINVAL;
	for (i = 0; i < power_host->gpio_window_count; ++i) {
		err = kobox_mmio_register(&power_host->gpio_windows[i], &regions[i]);
		if (err) {
			kobox_mmio_unregister(regions, i);
			return err;
		}
	}
	return 0;
}
early_initcall(register_gpio_windows);

static acpi_status power_transfer(u32 space, u32 function, u64 address,
				  u32 width, u64 *value)
{
	int err;

	if (!value || (width != 8 && width != 16 && width != 32 &&
		       !((space == ACPI_ADR_SPACE_SYSTEM_MEMORY || space == ACPI_ADR_SPACE_PCI_CONFIG) && width == 64)))
		return AE_BAD_PARAMETER;
	if (address > U64_MAX - (width / 8 - 1))
		return AE_BAD_ADDRESS;
	if (function == ACPI_READ)
		err = kobox_host_call(power_host->acpi_read(space, address, width, value));
	else if (function == ACPI_WRITE)
		err = kobox_host_call(power_host->acpi_write(space, address, width, *value));
	else
		return AE_BAD_PARAMETER;
	return err ? AE_ACCESS : AE_OK;
}

static const struct acpi_table_mcfg *power_mcfg;

typeof(acpi_ev_system_memory_region_setup) __wrap_acpi_ev_system_memory_region_setup;
acpi_status __wrap_acpi_ev_system_memory_region_setup(acpi_handle handle, u32 function,
		void *context, void **region)
{
	*region = function == ACPI_REGION_ACTIVATE ? handle : NULL;
	return AE_OK;
}

typeof(acpi_os_read_pci_configuration) __wrap_acpi_os_read_pci_configuration;
acpi_status __wrap_acpi_os_read_pci_configuration(struct acpi_pci_id *id, u32 reg,
		u64 *value, u32 width)
{
	if (!id || id->bus > 255 || id->device > 31 || id->function > 7 || reg >= 4096)
		return AE_BAD_PARAMETER;
	u64 address = ((u64)id->segment << 32) | ((u64)id->bus << 20) |
		(id->device << 15) | (id->function << 12) | reg;
	return power_transfer(ACPI_ADR_SPACE_PCI_CONFIG, ACPI_READ, address, width, value);
}

typeof(acpi_os_write_pci_configuration) __wrap_acpi_os_write_pci_configuration;
acpi_status __wrap_acpi_os_write_pci_configuration(struct acpi_pci_id *id, u32 reg,
		u64 value, u32 width)
{
	return AE_ACCESS;
}

acpi_status __wrap_acpi_ex_system_memory_space_handler(u32 function,
		acpi_physical_address address, u32 width, u64 *value,
		void *handler_context, void *region_context)
{
	if (function == ACPI_READ) {
		acpi_status status = power_ecam_read(power_mcfg, region_context, address, width, value, NULL);
		if (status != AE_NOT_EXIST)
			return status;
	}
	acpi_status status = power_transfer(ACPI_ADR_SPACE_SYSTEM_MEMORY, function, address, width, value);
	if (ACPI_FAILURE(status)) {
		static atomic_t denied = ATOMIC_INIT(0);
		if (atomic_inc_return(&denied) <= 16)
			kobox_linux_boot_diagnostic("kobox-power: denied SystemMemory %s %#llx/%u\n",
				function == ACPI_READ ? "read" : "write", (u64)address, width);
	}
	return status;
}

static const struct acpi_table_ecdt *power_ecdt;
static u8 gpe_enables[2][32];
static u16 fixed_enables[2];
static u8 post_code;

/* This Linux instance owns the ECDT GPE. ACPICA also initializes and reads
 * back the complete FADT banks. Keep its other enables private, with no
 * pending status, so initialization cannot change a sibling physical GPE. */
static acpi_status event_port(u32 operation, u64 address, u32 width, u64 *value)
{
	const struct acpi_table_fadt *f = &acpi_gbl_FADT;
	for (unsigned bank = 0; bank < 2; ++bank) {
		const struct acpi_generic_address *g = bank ? &f->xgpe1_block : &f->xgpe0_block;
		unsigned len = bank ? f->gpe1_block_length : f->gpe0_block_length;
		unsigned half = len / 2;
		if (!g->address || g->space_id != ACPI_ADR_SPACE_SYSTEM_IO ||
		    address < g->address || address - g->address >= len) continue;
		if (width != 8 || !half || (len & 1) || half > sizeof(gpe_enables[bank]) || !power_ecdt)
			return AE_BAD_ADDRESS;
		unsigned offset = address - g->address;
		bool enable = offset >= half;
		unsigned index = enable ? offset - half : offset;
		unsigned first = (bank ? f->gpe1_base : 0) + 8 * index;
		u8 mask = power_ecdt->gpe >= first && power_ecdt->gpe - first < 8 ?
			1U << (power_ecdt->gpe - first) : 0;
		u64 data = operation == ACPI_READ ? 0 : *value & mask;
		if (mask) {
			acpi_status status = power_transfer(ACPI_ADR_SPACE_SYSTEM_IO, operation,
							    address, width, &data);
			if (ACPI_FAILURE(status)) return status;
		}
		if (operation == ACPI_READ)
			*value = (data & mask) | (enable ? READ_ONCE(gpe_enables[bank][index]) : 0);
		else if (enable)
			WRITE_ONCE(gpe_enables[bank][index], *value & ~mask);
		return AE_OK;
	}
	for (unsigned bank = 0; bank < 2; ++bank) {
		const struct acpi_generic_address *g = bank ? &f->xpm1b_event_block : &f->xpm1a_event_block;
		if (!g->address || g->space_id != ACPI_ADR_SPACE_SYSTEM_IO ||
		    address < g->address || address - g->address >= f->pm1_event_length) continue;
		unsigned offset = address - g->address;
		if (f->pm1_event_length != 4 || width != 16 || (offset != 0 && offset != 2))
			return AE_BAD_ADDRESS;
		if (operation == ACPI_READ) *value = offset ? READ_ONCE(fixed_enables[bank]) : 0;
		else if (offset) WRITE_ONCE(fixed_enables[bank], *value);
		return AE_OK;
	}
	/* AML POST diagnostic writes have no device side effects here. */
	if (address == 0x80 && width == 8) {
		if (operation == ACPI_READ) *value = READ_ONCE(post_code);
		else WRITE_ONCE(post_code, *value);
		return AE_OK;
	}
	return AE_NOT_EXIST;
}

typeof(acpi_os_read_port) __wrap_acpi_os_read_port;
typeof(acpi_os_write_port) __wrap_acpi_os_write_port;

acpi_status __wrap_acpi_os_read_port(acpi_io_address address, u32 *value, u32 width)
{
	u64 data = 0;
	acpi_status result;

	if (!value)
		return AE_BAD_PARAMETER;
	result = event_port(ACPI_READ, address, width, &data);
	if (result == AE_NOT_EXIST)
		result = power_transfer(ACPI_ADR_SPACE_SYSTEM_IO, ACPI_READ, address, width, &data);
	if (ACPI_SUCCESS(result))
		*value = data;
	return result;
}

acpi_status __wrap_acpi_os_write_port(acpi_io_address address, u32 value, u32 width)
{
	u64 data = value;

	acpi_status status = event_port(ACPI_WRITE, address, width, &data);
	return status == AE_NOT_EXIST ?
		power_transfer(ACPI_ADR_SPACE_SYSTEM_IO, ACPI_WRITE, address, width, &data) : status;
}

static bool awaiting_query_result;

unsigned char kobox_power_ec_inb(unsigned short address)
{
	u32 value;

	if (ACPI_FAILURE(__wrap_acpi_os_read_port(address, &value, 8)))
		panic("kobox-power: EC read failed at %#x", address);
	if (power_ecdt && address == power_ecdt->data.address && READ_ONCE(awaiting_query_result)) {
		WRITE_ONCE(awaiting_query_result, false);
		kobox_linux_boot_diagnostic("power: EC query %#x\n", value);
	}
	return value;
}

void kobox_power_ec_outb(unsigned char value, unsigned short address)
{
	if (power_ecdt && address == power_ecdt->control.address)
		WRITE_ONCE(awaiting_query_result, value == 0x84);
	if (ACPI_FAILURE(__wrap_acpi_os_write_port(address, value, 8)))
		panic("kobox-power: EC write failed at %#x", address);
}

/* ACPICA serializes SCI handler installation and removal. Native interrupt
 * notifications can already be in flight when the final handler is removed. */
static int sci_irq = -1, gpio_irq = -1;
static atomic_t sci_dispatches = ATOMIC_INIT(0);

void kobox_power_report_events(void)
{
	if (!power_ecdt)
		return;
	acpi_event_status flags = 0;
	acpi_status status = acpi_get_gpe_status(NULL, power_ecdt->gpe, &flags);
	kobox_linux_boot_diagnostic("power: SCI irq=%d installed=%u dispatched=%d GPE=%#x flags=%#x status=%s\n",
		READ_ONCE(sci_irq), acpi_sci_irq_valid(), atomic_read(&sci_dispatches),
		power_ecdt->gpe, flags, acpi_format_exception(status));
}

static void sci_set_mask(int masked)
{
	if (kobox_host_call(power_host->acpi_sci_mask(masked)))
		panic("kobox-power: SCI mask update failed");
}

static void sci_mask(struct irq_data *irq)
{
	sci_set_mask(1);
}

static void sci_unmask(struct irq_data *irq)
{
	sci_set_mask(0);
}

static struct irq_chip sci_chip = {
	.name = "host-acpi-sci",
	.irq_mask = sci_mask,
	.irq_unmask = sci_unmask,
};

static void gpio_set_mask(int masked)
{
	if (kobox_host_call(power_host->gpio_irq_mask(masked)))
		panic("kobox-power: GPIO parent mask update failed");
}
static void gpio_mask(struct irq_data *irq) { gpio_set_mask(1); }
static void gpio_unmask(struct irq_data *irq) { gpio_set_mask(0); }
static struct irq_chip gpio_chip = {
	.name = "host-gpio-parent",
	.irq_mask = gpio_mask,
	.irq_unmask = gpio_unmask,
};

static int __init register_gpio_parent(void)
{
	int desc;

	if (!power_host || !power_host->gpio_irq_mask)
		return 0;
	desc = irq_alloc_descs(-1, 1, 1, NUMA_NO_NODE);
	if (desc < 0)
		return desc;
	irq_set_chip_and_handler(desc, &gpio_chip, handle_level_irq);
	irq_clear_status_flags(desc, IRQ_NOREQUEST | IRQ_NOPROBE);
	WRITE_ONCE(gpio_irq, desc);
	return 0;
}
early_initcall(register_gpio_parent);

/* Linux normally programs the legacy PIC ELCR during early ACPI init.
 * PachaOS has already set the SCI trigger from MADT on its IOAPIC before
 * granting the IRQ. The sandbox owns only the mask of that native route. */
void __init __wrap_acpi_pic_sci_set_trigger(unsigned int irq, u16 trigger)
{
}

int __wrap_acpi_gsi_to_irq(u32 gsi, unsigned int *irq)
{
	int desc = READ_ONCE(sci_irq);

	if (power_host->gpio_irq_mask && gsi == power_host->gpio_gsi)
		desc = READ_ONCE(gpio_irq);
	else if (gsi != acpi_gbl_FADT.sci_interrupt)
		return -EINVAL;
	if (!irq || desc < 0)
		return -EINVAL;
	*irq = desc;
	return 0;
}

/* Native PIC registration can execute inb/outb on ELCR while scanning an
 * unrelated ACPI child. Only expose lines with a hosted descriptor. */
static int hosted_register_gsi(struct device *dev, u32 gsi, int trigger, int polarity)
{
	unsigned int irq;
	if (power_host->gpio_irq_mask && gsi == power_host->gpio_gsi &&
	    (trigger != ACPI_LEVEL_SENSITIVE || polarity != ACPI_ACTIVE_LOW))
		return -EINVAL;
	return __wrap_acpi_gsi_to_irq(gsi, &irq) ? -ENXIO : (int)irq;
}

typeof(acpi_os_install_interrupt_handler) __real_acpi_os_install_interrupt_handler;
typeof(acpi_os_remove_interrupt_handler) __real_acpi_os_remove_interrupt_handler;

static void sci_free(int desc)
{
	WRITE_ONCE(sci_irq, -1);
	synchronize_rcu();
	irq_set_chip_and_handler(desc, NULL, NULL);
	irq_free_descs(desc, 1);
}

acpi_status __wrap_acpi_os_install_interrupt_handler(u32 gsi,
		acpi_osd_handler handler, void *context)
{
	int desc;
	acpi_status status;

	if (!handler || gsi != acpi_gbl_FADT.sci_interrupt)
		return AE_BAD_PARAMETER;
	if (READ_ONCE(sci_irq) >= 0)
		return AE_ALREADY_ACQUIRED;
	desc = irq_alloc_descs(-1, 1, 1, NUMA_NO_NODE);
	if (desc < 0)
		return AE_NOT_ACQUIRED;
	irq_set_chip_and_handler(desc, &sci_chip, handle_level_irq);
	irq_clear_status_flags(desc, IRQ_NOREQUEST | IRQ_NOPROBE);
	WRITE_ONCE(sci_irq, desc);
	status = __real_acpi_os_install_interrupt_handler(gsi, handler, context);
	if (ACPI_FAILURE(status))
		sci_free(desc);
	return status;
}

acpi_status __wrap_acpi_os_remove_interrupt_handler(u32 gsi, acpi_osd_handler handler)
{
	int desc = READ_ONCE(sci_irq);
	acpi_status status;

	if (desc < 0 || gsi != acpi_gbl_FADT.sci_interrupt)
		return AE_BAD_PARAMETER;
	status = __real_acpi_os_remove_interrupt_handler(gsi, handler);
	if (ACPI_SUCCESS(status))
		sci_free(desc);
	return status;
}

void kobox_power_sci_dispatch(void)
{
	int desc;

	rcu_read_lock();
	unsigned int pending = kobox_host_call(power_host->platform_irq_pending());
	desc = READ_ONCE(sci_irq);
	if ((pending & 1) && desc >= 0) {
		atomic_inc(&sci_dispatches);
		generic_handle_irq(desc);
	}
	desc = READ_ONCE(gpio_irq);
	if ((pending & 2) && desc >= 0)
		generic_handle_irq(desc);
	rcu_read_unlock();
}

/* Private to this booted Linux instance. ACPICA can retain table mappings
 * for its entire lifetime, including after its early allocator goes away. */
static void *firmware_image;
static size_t firmware_bytes;
static phys_addr_t firmware_base;

typeof(acpi_os_map_memory) __wrap_acpi_os_map_memory;
typeof(acpi_os_unmap_memory) __wrap_acpi_os_unmap_memory;

static u64 root_pointer(void)
{
	return firmware_base;
}

void *__wrap_acpi_os_map_memory(acpi_physical_address address, acpi_size bytes)
{
	if (!firmware_image || !bytes || address < firmware_base ||
	    bytes > firmware_bytes || address - firmware_base > firmware_bytes - bytes)
		return NULL;
	return (u8 *)firmware_image + (address - firmware_base);
}

void __wrap_acpi_os_unmap_memory(void *address, acpi_size bytes)
{
	/* All successful maps are borrows of the lifetime-pinned table image. */
}

int __init kobox_power_acpi_init(const struct kobox_linux_boot_layout *layout)
{
	size_t size;
	const void *snapshot = layout->acpi_snapshot;
	size_t length = layout->acpi_snapshot_size;
	int err;

	if (!layout->acpi_read || !layout->acpi_write || !layout->acpi_sci_mask)
		return -ENODEV;
	power_host = layout;
	err = kobox_power_tables_build(snapshot, length, NULL, 0, 0, &size);
	if (err)
		return err;
	firmware_image = memblock_alloc(size, PAGE_SIZE);
	if (!firmware_image)
		return -ENOMEM;
	firmware_base = __pa(firmware_image);
	err = kobox_power_tables_build(snapshot, length, firmware_image, size,
				       firmware_base, &firmware_bytes);
	if (err)
		return err;
	/* power_tables_build validated the contiguous SDT stream and copied it
	 * to the tail of this pinned image. */
	for (size_t offset = size - length; offset < size;) {
		const struct acpi_table_header *t = (void *)((u8 *)firmware_image + offset);
		if (!memcmp(t->signature, ACPI_SIG_ECDT, 4))
			power_ecdt = (const void *)t;
		if (!memcmp(t->signature, ACPI_SIG_MCFG, 4))
			power_mcfg = (const void *)t;
		offset += t->length;
	}
	/* The table image deliberately omits the shared, writable FACS.
	 * Keep ACPICA's interpreter mutex without advertising its hardware lock. */
	acpi_gbl_use_global_lock = FALSE;
	acpi_irq_model = ACPI_IRQ_MODEL_IOAPIC;
	__acpi_register_gsi = hosted_register_gsi;
	__acpi_unregister_gsi = NULL;
	x86_init.acpi.get_root_pointer = root_pointer;
	return acpi_locate_initial_tables();
}
