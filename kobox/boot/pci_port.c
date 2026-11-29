// SPDX-License-Identifier: GPL-2.0-only

#include "pci_host.h"
#include "diagnostic.h"
#include "../arch/x86_64/host_call.h"

#include <linux/ioport.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/pci.h>
#include <linux/spinlock.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>
#include <asm/pci.h>

#if KOBOX_BOOT_I915
/* One i915 function per sandbox. Keep native calls on the host stack. */
static int (*opregion_exchange)(void *image, int publish);
void kobox_linux_i915_set_opregion(int (*exchange)(void *, int))
{
	opregion_exchange = exchange;
}
#endif

struct hosted_pci {
#if KOBOX_BOOT_I915
	void *opregion;
#endif
	struct pci_sysdata sysdata;
	struct kobox_linux_pci_host host;
	struct resource memory[KOBOX_PCI_MEMORY_WINDOWS];
	struct resource bus_numbers;
	raw_spinlock_t config_lock;
	struct kobox_mmio_region *mmio[KOBOX_PCI_MEMORY_WINDOWS];
	unsigned int mmio_count;
	struct pci_bus *firmware_bus;
	struct pci_ops *previous_ops;
	struct pci_dev *granted_device;
};

/* The combined ACPI runtime owns one granted PCI function. Its root
 * already has x86/ACPI sysdata, which must stay intact for companion lookup. */
static struct hosted_pci *firmware_port;

static struct hosted_pci *config_port(struct pci_bus *bus)
{
	if (firmware_port && firmware_port->firmware_bus == bus)
		return firmware_port;
	return container_of(bus->sysdata, struct hosted_pci, sysdata);
}

static bool config_valid(int offset, int size)
{
	return (size == 1 || size == 2 || size == 4) && offset >= 0 &&
	       offset <= PCI_CFG_SPACE_EXP_SIZE - size && !(offset & (size - 1));
}

static int config_read(struct pci_bus *bus, unsigned int devfn,
		       int offset, int size, u32 *value)
{
	struct hosted_pci *pci = config_port(bus);
	unsigned long flags;
	int result;

	*value = ~0U;
	if (bus->number != pci->host.bus)
		return PCIBIOS_DEVICE_NOT_FOUND;
	if (!config_valid(offset, size))
		return PCIBIOS_BAD_REGISTER_NUMBER;
	if (devfn != pci->host.devfn) {
		unsigned int i, byte;
		for (i = 0; i < pci->host.metadata_count; i++) {
			const struct kobox_linux_pci_metadata *m = &pci->host.metadata[i];
			if (m->devfn != devfn)
				continue;
			if (offset > sizeof(m->config) - size)
				return PCIBIOS_BAD_REGISTER_NUMBER;
			*value = 0;
			for (byte = 0; byte < size; byte++) {
				u8 v = m->config[offset + byte];
				/* Companion metadata has no capability/control interface.
				 * Do not advertise live MSI/PM/PCIe capabilities from a
				 * snapshot to Linux's generic device setup code. */
				if (offset + byte == PCI_STATUS)
					v &= ~PCI_STATUS_CAP_LIST;
				if (offset + byte == PCI_CAPABILITY_LIST)
					v = 0;
				*value |= (u32)v << (8 * byte);
			}
			return PCIBIOS_SUCCESSFUL;
		}
		return PCIBIOS_DEVICE_NOT_FOUND;
	}
#if KOBOX_BOOT_I915
	if (offset >= 0xfc && offset < 0x100 && opregion_exchange) {
		u32 asls = pci->opregion ? virt_to_phys(pci->opregion) : 0;
		*value = (asls >> (8 * (offset - 0xfc))) & (~0U >> (32 - 8 * size));
		return PCIBIOS_SUCCESSFUL;
	}
#endif
	raw_spin_lock_irqsave(&pci->config_lock, flags);
	result = kobox_host_call(pci->host.config_read(pci->host.context, offset, size, value));
	raw_spin_unlock_irqrestore(&pci->config_lock, flags);
	if (result)
		*value = ~0U;
	return result ? PCIBIOS_SET_FAILED : PCIBIOS_SUCCESSFUL;
}

static int config_write(struct pci_bus *bus, unsigned int devfn,
			int offset, int size, u32 value)
{
	struct hosted_pci *pci = config_port(bus);
	unsigned long flags;
	int result;

	if (bus->number != pci->host.bus)
		return PCIBIOS_DEVICE_NOT_FOUND;
	if (!config_valid(offset, size))
		return PCIBIOS_BAD_REGISTER_NUMBER;
	if (devfn != pci->host.devfn) {
		unsigned int i;
		for (i = 0; i < pci->host.metadata_count; i++)
			if (pci->host.metadata[i].devfn == devfn)
				return PCIBIOS_SET_FAILED;
		return PCIBIOS_DEVICE_NOT_FOUND;
	}
	raw_spin_lock_irqsave(&pci->config_lock, flags);
	result = kobox_host_call(pci->host.config_write(pci->host.context, offset, size, value));
	raw_spin_unlock_irqrestore(&pci->config_lock, flags);
	return result ? PCIBIOS_SET_FAILED : PCIBIOS_SUCCESSFUL;
}

static struct pci_ops hosted_ops = {.read = config_read, .write = config_write};

static void log_discovered_bars(struct pci_host_bridge *bridge,
				const struct kobox_linux_pci_host *host)
{
	struct pci_dev *device = pci_get_slot(bridge->bus, host->devfn);
	unsigned int bar, window;
	bool mismatch = false;

	if (!device)
		return;
	/* A driver may turn a missing BAR into a misleading ENOMEM before any
	 * ioremap hook is reached. Compare Linux's sized resources with the
	 * capability's apertures while both are still available. */
	for (window = 0; window < host->window_count; window++) {
		const struct kobox_linux_pci_window *expected = &host->windows[window];
		bool found = false;

		/* This one-time diagnostic must reach the hosted console even when
		 * Linux's INFO loglevel is filtered during a physical GPU probe. */
		pr_warn("kobox-pci: grant window%u base=%#llx size=%#llx\n",
			window, (unsigned long long)expected->start,
			(unsigned long long)expected->length);

		for (bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
			if (pci_resource_start(device, bar) == expected->start &&
			    pci_resource_len(device, bar) == expected->length &&
			    (pci_resource_flags(device, bar) & IORESOURCE_MEM)) {
				found = true;
				break;
			}
		}
		if (found)
			continue;
		mismatch = true;
		pr_err("kobox-pci: granted window%u base=%#llx size=%#llx absent from Linux BARs\n",
		       window, (unsigned long long)expected->start,
		       (unsigned long long)expected->length);
	}
	for (bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
		resource_size_t length = pci_resource_len(device, bar);

		if (!length && !mismatch)
			continue;
		pr_warn("kobox-pci: Linux BAR%u base=%#llx size=%#llx flags=%#lx\n",
			bar, (unsigned long long)pci_resource_start(device, bar),
			(unsigned long long)length, pci_resource_flags(device, bar));
	}
	pci_dev_put(device);
}

static void release_memory_windows(struct hosted_pci *pci)
{
	unsigned int index;

	for (index = 0; index < pci->host.window_count; index++) {
		if (pci->memory[index].parent)
			release_resource(&pci->memory[index]);
	}
}

static int scan_firmware_slot(struct hosted_pci *pci)
{
	struct pci_dev *dev;
	unsigned int i, bar;
	int result = 0;

	pci_lock_rescan_remove();
	dev = pci_get_slot(pci->firmware_bus, pci->host.devfn);
	if (dev || firmware_port) {
		pci_dev_put(dev);
		result = -EBUSY;
		goto out;
	}
	firmware_port = pci;
	pci->previous_ops = pci_bus_set_ops(pci->firmware_bus, &hosted_ops);
	dev = pci_scan_single_device(pci->firmware_bus, pci->host.devfn);
	if (!dev) {
		result = -ENODEV;
		goto restore;
	}
	for (i = 0; i < pci->host.window_count; i++) {
		for (bar = 0; bar < PCI_STD_NUM_BARS; bar++)
			if ((pci_resource_flags(dev, bar) & IORESOURCE_MEM) &&
			    pci_resource_start(dev, bar) == pci->host.windows[i].start &&
			    pci_resource_len(dev, bar) == pci->host.windows[i].length)
				break;
		if (bar == PCI_STD_NUM_BARS || pci_claim_resource(dev, bar)) {
			result = -ENXIO;
			pci_stop_and_remove_bus_device(dev);
			goto restore;
		}
	}
	pci->granted_device = dev;
	goto out;
restore:
	pci_bus_set_ops(pci->firmware_bus, pci->previous_ops);
	firmware_port = NULL;
out:
	pci_unlock_rescan_remove();
	return result;
}

int kobox_linux_pci_scan(const struct kobox_linux_pci_host *host,
			struct pci_host_bridge **bridge_out)
{
	struct pci_host_bridge *bridge;
	struct hosted_pci *pci;
	u64 end;
	unsigned int index, previous;
	int result;

	if (!bridge_out)
		return -EINVAL;
	*bridge_out = NULL;
	if (!host || host->size != sizeof(*host) || !host->context ||
	    !host->config_read || !host->config_write || !host->memory_map ||
	    !host->memory_unmap || (!!host->memory_read != !!host->memory_write) ||
	    host->segment > U16_MAX ||
	    host->bus > U8_MAX || host->devfn > U8_MAX ||
	    host->window_count > KOBOX_PCI_MEMORY_WINDOWS)
		return -EINVAL;
	{
		struct kobox_linux_pci_topology topology = {
			.segment = host->segment, .bus = host->bus, .devfn = host->devfn,
			.metadata_count = host->metadata_count,
		};
		if (host->metadata_count > KOBOX_PCI_METADATA_MAX ||
		    (host->metadata_count && !host->metadata))
			return -EINVAL;
		if (host->metadata_count)
			memcpy(topology.metadata, host->metadata,
			       host->metadata_count * sizeof(*host->metadata));
		if (!kobox_pci_metadata_valid(&topology))
			return -EINVAL;
	}
	for (index = 0; index < host->window_count; index++) {
		const struct kobox_linux_pci_window *window = &host->windows[index];

		if (!window->length ||
		    check_add_overflow(window->start, window->length, &end) ||
		    end > U64_MAX - (PAGE_SIZE - 1))
			return -EINVAL;
		for (previous = 0; previous < index; previous++) {
			const struct kobox_linux_pci_window *other = &host->windows[previous];
			u64 other_end = other->start + other->length;

			if (window->start < other_end && other->start < end)
				return -EINVAL;
			/* Distinct sub-page BARs may share one host page. Partial
			 * aperture overlaps cannot be registered independently.
			 */
			if (round_down(window->start, PAGE_SIZE) < PAGE_ALIGN(other_end) &&
			    round_down(other->start, PAGE_SIZE) < PAGE_ALIGN(end) &&
			    (round_down(window->start, PAGE_SIZE) != round_down(other->start, PAGE_SIZE) ||
			     PAGE_ALIGN(end) != PAGE_ALIGN(other_end)))
				return -EINVAL;
		}
	}
	bridge = pci_alloc_host_bridge(sizeof(*pci));
	if (!bridge)
		return -ENOMEM;
	pci = pci_host_bridge_priv(bridge);
	pci->host = *host;
	pci->sysdata.domain = host->segment;
	pci->sysdata.node = NUMA_NO_NODE;
	raw_spin_lock_init(&pci->config_lock);
#if KOBOX_BOOT_I915
	if (opregion_exchange) {
		unsigned long shadow = devm_get_free_pages(&bridge->dev, GFP_KERNEL | GFP_DMA32, 1);
		if (!shadow || virt_to_phys((void *)shadow) > U32_MAX - 8191) {
			pci_free_host_bridge(bridge);
			return -ENOMEM;
		}
		if (!kobox_host_call(opregion_exchange((void *)shadow, 0))) {
			/* Only mailbox 1 is serviced. In particular RVDA is not an
			 * authorized guest address; the VBT comes from firmware_class. */
			put_unaligned_le32(1, (void *)(shadow + 0x58));
			put_unaligned_le32(0, (void *)(shadow + 0x100));
			pci->opregion = (void *)shadow;
		}
	}
#endif
	if (KOBOX_BOOT_POWER && KOBOX_BOOT_INPUT)
		pci->firmware_bus = pci_find_bus(host->segment, host->bus);
	if (pci->firmware_bus) {
		result = scan_firmware_slot(pci);
		if (result) {
			pci_free_host_bridge(bridge);
			return result;
		}
		bridge->bus = pci->firmware_bus;
		goto register_mmio;
	}
	for (index = 0; index < host->window_count; index++) {
		const struct kobox_linux_pci_window *window = &host->windows[index];

		pci->memory[index] = (struct resource) {
			.name = "host PCI memory", .start = window->start,
			.end = window->start + window->length - 1, .flags = IORESOURCE_MEM,
		};
		/* PCI root-bus setup coalesces adjacent windows by releasing the
		 * superseded resource. Register it first so Linux has a valid parent. */
		struct resource *conflict = request_resource_conflict(&iomem_resource, &pci->memory[index]);
		if (conflict) {
			kobox_linux_boot_diagnostic("kobox-pci: BAR window %pR conflicts with %s %pR\n",
				&pci->memory[index], conflict->name ?: "unnamed", conflict);
			result = -EBUSY;
			release_memory_windows(pci);
			pci_free_host_bridge(bridge);
			return result;
		}
		pci_add_resource(&bridge->windows, &pci->memory[index]);
	}
	pci->bus_numbers = (struct resource) {
		.name = "host PCI bus", .start = host->bus,
		.end = host->bus, .flags = IORESOURCE_BUS,
	};
	bridge->sysdata = &pci->sysdata;
	bridge->ops = &hosted_ops;
	bridge->busnr = host->bus;
	pci_add_resource(&bridge->windows, &pci->bus_numbers);
	if (list_count_nodes(&bridge->windows) != host->window_count + 1) {
		release_memory_windows(pci);
		pci_free_resource_list(&bridge->windows);
		pci_free_host_bridge(bridge);
		return -ENOMEM;
	}
	pci_lock_rescan_remove();
	result = pci_scan_root_bus_bridge(bridge);
	if (!result) {
		pci_bus_claim_resources(bridge->bus);
		/* The host grant and Linux's sized BARs must agree before a driver
		 * decides which register aperture to ioremap. */
		log_discovered_bars(bridge, host);
	}
	pci_unlock_rescan_remove();
	if (result) {
		release_memory_windows(pci);
		pci_free_host_bridge(bridge);
		return result;
	}
	register_mmio:
	for (index = 0; index < host->window_count; index++) {
		const struct kobox_linux_pci_window *window = &host->windows[index];
		u64 start = round_down(window->start, PAGE_SIZE);
		u64 length = PAGE_ALIGN(window->start + window->length) - start;

		for (previous = 0; previous < index; previous++) {
			const struct kobox_linux_pci_window *other = &host->windows[previous];

			if (round_down(other->start, PAGE_SIZE) == start &&
			    PAGE_ALIGN(other->start + other->length) == start + length)
				break;
		}
		if (previous != index)
			continue;
		result = kobox_mmio_register(&(struct kobox_mmio_host) {
			.context = host->context, .start = start,
			.length = length, .map = host->memory_map,
			.unmap = host->memory_unmap,
			.read = host->memory_read, .write = host->memory_write,
		}, &pci->mmio[pci->mmio_count]);
		if (result) {
			kobox_linux_pci_remove(bridge);
			return result;
		}
		pci->mmio_count++;
	}
	/* Discovery deliberately stops before pci_bus_add_devices(), which
	 * allows driver binding. DMA and IRQ prerequisites are not ready yet.
	 */
	*bridge_out = bridge;
	return 0;
}

#if KOBOX_BOOT_I915
int kobox_linux_i915_publish_outputs(struct pci_dev *dev)
{
	struct hosted_pci *pci = config_port(dev->bus);
	if (!pci->opregion) return 0;
	u8 *image = pci->opregion;
	kobox_linux_boot_diagnostic("i915 OpRegion DRDY=%u DIDL[0]=%#x\n",
		get_unaligned_le32(image + 0x100), get_unaligned_le32(image + 0x120));
	return kobox_host_call(opregion_exchange(image, 1));
}
#endif

int kobox_linux_pci_remove(struct pci_host_bridge *bridge)
{
	struct hosted_pci *pci;
	int result;

	if (!bridge)
		return -EINVAL;
	pci = pci_host_bridge_priv(bridge);
	/* Linux may defer a vmalloc TLB flush after iounmap. Publish that
	 * invalidation before testing whether any live alias still pins the host.
	 */
	vm_unmap_aliases();
	if (pci->mmio_count) {
		result = kobox_mmio_unregister(pci->mmio, pci->mmio_count);
		if (result)
			return result;
		pci->mmio_count = 0;
	}
	pci_lock_rescan_remove();
	if (pci->firmware_bus) {
		pci_stop_and_remove_bus_device(pci->granted_device);
		pci_bus_set_ops(pci->firmware_bus, pci->previous_ops);
		firmware_port = NULL;
		bridge->bus = NULL;
	} else {
		pci_stop_root_bus(bridge->bus);
		pci_remove_root_bus(bridge->bus);
	}
	pci_unlock_rescan_remove();
#if KOBOX_BOOT_I915
	if (pci->opregion) {
		put_unaligned_le32(0, (u8 *)pci->opregion + 0x100);
		result = kobox_host_call(opregion_exchange(pci->opregion, 1));
		if (result)
			kobox_linux_boot_diagnostic("i915 OpRegion withdraw status=%d\n", result);
	}
#endif
	release_memory_windows(pci);
	pci_free_host_bridge(bridge);
	return 0;
}

int kobox_linux_pci_retire_orphan_ioremaps(struct pci_host_bridge *bridge)
{
	struct hosted_pci *pci;
	unsigned int index;
	int result;

	if (!bridge)
		return -EINVAL;
	pci = pci_host_bridge_priv(bridge);
	for (index = 0; index < pci->mmio_count; index++) {
		result = kobox_mmio_retire_orphan_ioremaps(pci->mmio[index]);
		if (result)
			return result;
	}
	return 0;
}
