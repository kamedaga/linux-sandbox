// SPDX-License-Identifier: GPL-2.0-only

#include "irq_host.h"
#if KOBOX_BOOT_POWER
#include "power_tables.h"
#endif
#include "../arch/x86_64/host_call.h"
#if defined(KOBOX_BOOT_PS2) && KOBOX_BOOT_PS2
#include "ps2_port.h"
#endif

#include <linux/cpu.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/irqchip/irq-msi-lib.h>
#include <linux/list.h>
#include <linux/msi.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/rculist.h>
#include <linux/slab.h>
#include <linux/xarray.h>

struct kobox_linux_irq_port {
	struct list_head list;
	struct pci_dev *device;
	struct kobox_linux_irq_host host;
	struct irq_domain *wired, *parent;
	struct fwnode_handle *fwnode;
	struct xarray routes;
	unsigned int intx, saved_irq, saved_no_msi;
};

struct hosted_irq {
	struct kobox_linux_irq_port *port;
	struct irq_domain *domain;
	struct kobox_linux_irq_route route;
	unsigned int virq;
};

#if defined(KOBOX_NET_PERF_TRACE) && KOBOX_NET_PERF_TRACE
extern void kobox_net_perf_irq_mark(void) __attribute__((weak));
#endif
static LIST_HEAD(irq_ports);
static DEFINE_MUTEX(irq_ports_lock);

#if KOBOX_BOOT_POWER && KOBOX_BOOT_INPUT
/* ACPI owns the firmware GSI lookup. A granted PCI function already has
 * an irqdomain descriptor for that line; x86's native enable hook would
 * replace it with an IRQ in the guest IOAPIC that cannot receive events. */
static int granted_wired_irq(struct pci_dev *dev)
{
	struct kobox_linux_irq_port *port;
	int irq = -ENOENT;

	rcu_read_lock();
	list_for_each_entry_rcu(port, &irq_ports, list)
		if (port->device == dev) {
			irq = port->intx;
			break;
		}
	rcu_read_unlock();
	return irq;
}

int __real_acpi_pci_irq_enable(struct pci_dev *dev);
void __real_acpi_pci_irq_disable(struct pci_dev *dev);

int __wrap_acpi_pci_irq_enable(struct pci_dev *dev)
{
	int irq = granted_wired_irq(dev);

	if (irq < 0)
		return __real_acpi_pci_irq_enable(dev);
	return irq && dev->irq == irq ? 0 : -ENXIO;
}

void __wrap_acpi_pci_irq_disable(struct pci_dev *dev)
{
	if (granted_wired_irq(dev) < 0)
		__real_acpi_pci_irq_disable(dev);
}
#endif

static void mask(struct irq_data *data)
{
	struct hosted_irq *irq = irq_data_get_irq_chip_data(data);
	const struct kobox_linux_irq_host *host = &irq->port->host;

	if (kobox_host_call(host->mask(host->context, irq->route.hwirq, irq->route.cookie, 1)))
		panic("host IRQ mask failed\n");
}

static void unmask(struct irq_data *data)
{
	struct hosted_irq *irq = irq_data_get_irq_chip_data(data);
	const struct kobox_linux_irq_host *host = &irq->port->host;

	if (kobox_host_call(host->mask(host->context, irq->route.hwirq, irq->route.cookie, 0)))
		panic("host IRQ unmask failed\n");
}

static void ack(struct irq_data *data)
{
	struct hosted_irq *irq = irq_data_get_irq_chip_data(data);
	const struct kobox_linux_irq_host *host = &irq->port->host;

	if (kobox_host_call(host->ack(host->context, irq->route.hwirq, irq->route.cookie)))
		panic("host IRQ acknowledgement failed\n");
}

static int affinity(struct irq_data *data, const struct cpumask *mask, bool force)
{
	struct hosted_irq *irq = irq_data_get_irq_chip_data(data);
	const struct kobox_linux_irq_host *host = &irq->port->host;
	unsigned int cpu = cpumask_first_and(mask, cpu_online_mask);
	int result;

	if (cpu >= nr_cpu_ids)
		return -EINVAL;
	result = kobox_host_call(host->affinity(host->context, irq->route.hwirq, irq->route.cookie, cpu));
	if (result)
		return result < 0 ? result : -EIO;
	irq_data_update_effective_affinity(data, cpumask_of(cpu));
	/* The host interrupt remapper keeps address/data stable on migration. */
	return IRQ_SET_MASK_OK_DONE;
}

static int retrigger(struct irq_data *data)
{
	struct hosted_irq *irq = irq_data_get_irq_chip_data(data);
	const struct kobox_linux_irq_host *host = &irq->port->host;

	if (kobox_host_call(host->retrigger(host->context, irq->route.hwirq, irq->route.cookie)))
		panic("host IRQ retrigger failed\n");
	return 1;
}

static void compose(struct irq_data *data, struct msi_msg *message)
{
	struct hosted_irq *irq = irq_data_get_irq_chip_data(data);

	*message = (struct msi_msg) {
		.address_lo = lower_32_bits(irq->route.address),
		.address_hi = upper_32_bits(irq->route.address),
		.data = irq->route.data,
	};
}

static int active(struct irq_data *data, enum irqchip_irq_state which, bool *state)
{
	struct hosted_irq *irq = irq_data_get_irq_chip_data(data);
	const struct kobox_linux_irq_host *host = &irq->port->host;
	unsigned int in_flight;
	int result;

	if (which != IRQCHIP_STATE_ACTIVE)
		return -EOPNOTSUPP;
	result = kobox_host_call(host->active(host->context, irq->route.hwirq, irq->route.cookie, &in_flight));
	if (result || in_flight > 1)
		panic("host IRQ active-state query failed\n");
	*state = in_flight;
	return 0;
}

static void release_resources(struct irq_data *data)
{
	struct hosted_irq *irq = irq_data_get_irq_chip_data(data);
	const struct kobox_linux_irq_host *host = &irq->port->host;
	unsigned long flags;

	local_irq_save(flags);
	mask(data);
	local_irq_restore(flags);
	/* Retire host deliveries before the descriptor or its handler is reused.
	 * Device-side MSI-X masking alone does not cancel a queued CPU doorbell.
	 */
	synchronize_rcu();
	local_irq_save(flags);
	if (kobox_host_call(host->quiesce(host->context, irq->route.hwirq, irq->route.cookie)))
		panic("host IRQ pending notification drain failed\n");
	local_irq_restore(flags);
}

static struct irq_chip host_chip = {
	.name = "host-route", .irq_mask = mask, .irq_unmask = unmask,
	.irq_ack = ack, .irq_set_affinity = affinity,
	.irq_retrigger = retrigger, .irq_compose_msi_msg = compose,
	.irq_get_irqchip_state = active,
	.irq_release_resources = release_resources,
};

static void release_route(struct kobox_linux_irq_port *port,
			  const struct kobox_linux_irq_route *route)
{
	unsigned long flags;

	local_irq_save(flags);
	if (kobox_host_call(port->host.release(port->host.context, route->hwirq, route->cookie)))
		panic("host IRQ invalidation failed; retaining route\n");
	local_irq_restore(flags);
}

static void free_irqs(struct irq_domain *domain, unsigned int virq,
		      unsigned int count)
{
	struct kobox_linux_irq_port *port = domain->host_data;
	unsigned int index;

	for (index = 0; index < count; index++) {
		struct irq_data *data = irq_domain_get_irq_data(domain, virq + index);
		struct hosted_irq *irq = irq_data_get_irq_chip_data(data);
		unsigned long flags;

		local_irq_save(flags);
		mask(data);
		local_irq_restore(flags);
		xa_erase(&port->routes, irq->route.hwirq);
		/* A dispatched event holds RCU through generic_handle_irq(). Wait
		 * before Linux can recycle virq, not merely before freeing metadata.
		 */
		synchronize_rcu();
		release_route(port, &irq->route);
		irq_domain_reset_irq_data(data);
		kfree(irq);
	}
}

static int allocate_irqs(struct irq_domain *domain, unsigned int virq,
			 unsigned int count, void *argument)
{
	struct kobox_linux_irq_port *port = domain->host_data;
	msi_alloc_info_t *info = argument;
	struct kobox_linux_irq_route *routes;
	enum kobox_linux_irq_mode mode = port->host.managed ? KOBOX_IRQ_MANAGED : KOBOX_IRQ_INTX;
	unsigned int index = 0, cpu, done = 0;
	unsigned long flags;
	int result;

	if (domain != port->wired) {
		if (port->host.managed)
			return -EOPNOTSUPP;
		if (!info || !info->desc || info->desc->dev != &port->device->dev)
			return -EINVAL;
		mode = info->desc->pci.msi_attrib.is_msix ? KOBOX_IRQ_MSIX : KOBOX_IRQ_MSI;
		index = info->desc->msi_index;
	}
	if (!count || (mode == KOBOX_IRQ_INTX && count != 1))
		return -EINVAL;
	routes = kcalloc(count, sizeof(*routes), GFP_KERNEL);
	if (!routes)
		return -ENOMEM;
	cpu = cpumask_first_and(irq_get_affinity_mask(virq), cpu_online_mask);
	local_irq_save(flags);
	result = kobox_host_call(port->host.allocate(port->host.context, mode, index, count, cpu, routes));
	local_irq_restore(flags);
	if (result) {
		pr_warn("kobox-irq: host route allocation mode=%u index=%u count=%u cpu=%u status=%d\n",
			mode, index, count, cpu, result);
		kfree(routes);
		return result < 0 ? result : -EIO;
	}
	pr_warn("kobox-irq: host route allocated mode=%u index=%u count=%u address=%#llx data=%#x\n",
		mode, index, count, (unsigned long long)routes[0].address,
		routes[0].data);
	for (index = 0; index < count; index++) {
		struct hosted_irq *irq;

		result = -EPROTO;
		if (!routes[index].cookie || routes[index].hwirq > ULONG_MAX)
			goto rollback;
		if (mode == KOBOX_IRQ_MSI &&
		    (routes[index].address != routes[0].address ||
		     (routes[0].data & (count - 1)) ||
		     routes[index].data != routes[0].data + index))
			goto rollback;
		irq = kzalloc(sizeof(*irq), GFP_KERNEL);
		if (!irq) {
			result = -ENOMEM;
			goto rollback;
		}
		irq->port = port;
		irq->domain = domain;
		irq->route = routes[index];
		irq->virq = virq + index;
		result = xa_insert(&port->routes, routes[index].hwirq, irq, GFP_KERNEL);
		if (result) {
			kfree(irq);
			goto rollback;
		}
		irq_domain_set_info(domain, irq->virq, irq->route.hwirq, &host_chip, irq,
			domain == port->wired ? handle_level_irq : handle_edge_irq, NULL, NULL);
		irq_data_update_effective_affinity(irq_domain_get_irq_data(domain, irq->virq),
						   cpumask_of(cpu));
		done++;
	}
	kfree(routes);
	return 0;
rollback:
	pr_warn("kobox-irq: route publication failed mode=%u index=%u count=%u published=%u status=%d\n",
		mode, index, count, done, result);
	if (done)
		free_irqs(domain, virq, done);
	for (index = done; index < count; index++)
		release_route(port, &routes[index]);
	kfree(routes);
	return result;
}

static const struct irq_domain_ops domain_ops = {
	.alloc = allocate_irqs, .free = free_irqs,
};

static bool init_msi_info(struct device *device, struct irq_domain *domain,
			  struct irq_domain *parent, struct msi_domain_info *info)
{
	if (!msi_lib_init_dev_msi_info(device, domain, parent, info))
		return false;
	info->handler = handle_edge_irq;
	info->handler_name = "edge";
	info->chip->irq_retrigger = irq_chip_retrigger_hierarchy;
	info->chip->irq_release_resources = irq_chip_release_resources_parent;
	return true;
}

static const struct msi_parent_ops parent_ops = {
	.supported_flags = MSI_GENERIC_FLAGS_MASK | MSI_FLAG_MULTI_PCI_MSI | MSI_FLAG_PCI_MSIX,
	.required_flags = MSI_FLAG_USE_DEF_DOM_OPS | MSI_FLAG_USE_DEF_CHIP_OPS |
			  MSI_FLAG_PCI_MSI_STARTUP_PARENT,
	.chip_flags = MSI_CHIP_FLAG_SET_ACK,
	.bus_select_token = DOMAIN_BUS_NEXUS,
	.bus_select_mask = MATCH_PCI_MSI,
	.prefix = "host-",
	.init_dev_msi_info = init_msi_info,
};

void kobox_linux_irq_dispatch(unsigned int cpu)
{
	struct kobox_linux_irq_port *port;

	if (!in_hardirq() || !irqs_disabled() || cpu != raw_smp_processor_id())
		panic("host device IRQ outside its CPU execution domain\n");
#if KOBOX_BOOT_POWER
	if (cpu == 0)
		kobox_power_sci_dispatch();
#endif
#if defined(KOBOX_BOOT_PS2) && KOBOX_BOOT_PS2
	if (cpu == 0)
		(void)kobox_linux_ps2_irq_dispatch();
#endif
	rcu_read_lock();
	list_for_each_entry_rcu(port, &irq_ports, list) {
		unsigned int budget;

		for (budget = 0; budget < 64; budget++) {
			struct kobox_linux_irq_event event;
			struct hosted_irq *irq;
			int result = kobox_host_call(port->host.next(port->host.context, cpu, &event));

			if (result == -EAGAIN)
				break;
			if (result)
				panic("host IRQ receive failed\n");
#if defined(KOBOX_NET_PERF_TRACE) && KOBOX_NET_PERF_TRACE
   if(kobox_net_perf_irq_mark)kobox_net_perf_irq_mark();
#endif
			irq = xa_load(&port->routes, event.hwirq);
			if (irq && irq->route.cookie == event.cookie &&
			    generic_handle_domain_irq(irq->domain, event.hwirq) &&
			    kobox_host_call(port->host.ack(port->host.context, event.hwirq, event.cookie)))
				panic("host IRQ retirement acknowledgement failed\n");
		}
		if (budget == 64)
			kobox_linux_task_device_irq_raise(cpu);
	}
	rcu_read_unlock();
}

int kobox_linux_irq_attach(struct pci_dev *device,
			   const struct kobox_linux_irq_host *host,
			   struct kobox_linux_irq_port **out)
{
	struct kobox_linux_irq_port *port;
	int result = -ENOMEM;

	if (!out)
		return -EINVAL;
	*out = NULL;
	if (!device || device->driver || device->dev.driver ||
	    device->msi_enabled || device->msix_enabled || dev_get_msi_domain(&device->dev) ||
	    !host || host->size != sizeof(*host) || !host->context || !host->allocate ||
	    !host->release || !host->mask || !host->ack || !host->quiesce ||
	    !host->active || !host->affinity ||
	    !host->retrigger || !host->next)
		return -EINVAL;
	port = kzalloc(sizeof(*port), GFP_KERNEL);
	if (!port)
		return -ENOMEM;
	port->device = pci_dev_get(device);
	port->host = *host;
	port->saved_irq = device->irq;
	port->saved_no_msi = device->no_msi;
	xa_init(&port->routes);
	port->fwnode = irq_domain_alloc_named_fwnode(dev_name(&device->dev));
	if (!port->fwnode)
		goto out;
	port->wired = irq_domain_create_hierarchy(NULL, 0, 0, port->fwnode, &domain_ops, port);
	port->parent = msi_create_parent_irq_domain(&(struct irq_domain_info) {
		.fwnode = port->fwnode, .ops = &domain_ops, .host_data = port,
	}, &parent_ops);
	if (!port->wired || !port->parent)
		goto out;
	result = irq_domain_alloc_irqs(port->wired, 1, NUMA_NO_NODE, NULL);
	/* A host may grant message interrupts without an INTx route. Preserve
	 * that boundary: no invented wired IRQ and no successful INTx fallback.
	 */
	if (result == -EOPNOTSUPP && !host->managed) {
		irq_domain_remove(port->wired);
		port->wired = NULL;
		result = 0;
	} else if (result < 0) {
		goto out;
	}
	port->intx = result;
	device->irq = port->intx;
	/* カーネルが管理するMSI-X表にはLinuxから書き込めない。
	 * ドライバには割当て済みの単一IRQを渡し、二重設定を防ぐ。 */
	if (host->managed)
		device->no_msi = 1;
	dev_set_msi_domain(&device->dev, port->parent);
	/* Real devices may advertise MSI differently from the synthetic IRQ
	 * gate. Record the Linux-visible capabilities and routing prerequisite
	 * before driver probe, so ENOSPC is not mistaken for a host route failure. */
	pr_warn("kobox-irq: attach msi_cap=%u msix_cap=%u msi_vecs=%d msix_vecs=%d no_msi=%u bus_flags=%#x intx=%u parent=%u\n",
		device->msi_cap, device->msix_cap,
		pci_msi_vec_count(device), pci_msix_vec_count(device),
		device->no_msi, device->bus->bus_flags, port->intx,
		port->parent != NULL);
	mutex_lock(&irq_ports_lock);
	list_add_tail_rcu(&port->list, &irq_ports);
	mutex_unlock(&irq_ports_lock);
	*out = port;
	return 0;
out:
	if (port->parent)
		irq_domain_remove(port->parent);
	if (port->wired)
		irq_domain_remove(port->wired);
	irq_domain_free_fwnode(port->fwnode);
	xa_destroy(&port->routes);
	pci_dev_put(port->device);
	kfree(port);
	return result;
}

int kobox_linux_irq_detach(struct kobox_linux_irq_port *port)
{
	u16 msi_control = 0;
	int msi_read_status = -EINVAL;

	if (!port)
		return -EINVAL;
	if (port->device->msi_cap)
		msi_read_status = pci_read_config_word(port->device,
			port->device->msi_cap + PCI_MSI_FLAGS, &msi_control);
	/* The bounded live log may have evicted the attach record by the time a
	 * large driver finishes probing. Repeat the Linux-visible prerequisites
	 * at detach so a failed MSI request can be distinguished from a failed
	 * host route allocation without retaining device-specific state. */
	pr_warn("kobox-irq: detach msi_cap=%u msi_control=%#x msi_read=%d msix_cap=%u msi_vecs=%d msix_vecs=%d no_msi=%u bus_flags=%#x intx=%u routes_empty=%u parent_maps=%u\n",
		port->device->msi_cap, msi_control, msi_read_status,
		port->device->msix_cap,
		pci_msi_vec_count(port->device), pci_msix_vec_count(port->device),
		port->device->no_msi, port->device->bus->bus_flags, port->intx,
		xa_empty(&port->routes), port->parent->mapcount);
	if (port->device->msi_enabled || port->device->msix_enabled ||
	    port->parent->mapcount || (port->intx && irq_has_action(port->intx)))
		return -EBUSY;
	if (port->intx)
		irq_domain_free_irqs(port->intx, 1);
	mutex_lock(&irq_ports_lock);
	list_del_rcu(&port->list);
	mutex_unlock(&irq_ports_lock);
	synchronize_rcu();
	if (port->device->dev.msi.data)
		msi_remove_device_irq_domain(&port->device->dev, MSI_DEFAULT_DOMAIN);
	dev_set_msi_domain(&port->device->dev, NULL);
	port->device->irq = port->saved_irq;
	if (port->host.managed)
		port->device->no_msi = port->saved_no_msi;
	irq_domain_remove(port->parent);
	if (port->wired)
		irq_domain_remove(port->wired);
	irq_domain_free_fwnode(port->fwnode);
	xa_destroy(&port->routes);
	pci_dev_put(port->device);
	kfree(port);
	return 0;
}
