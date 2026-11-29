// SPDX-License-Identifier: GPL-2.0-only

#include "host.h"
#include "diagnostic.h"
#if KOBOX_BOOT_POWER
#include "power_tables.h"
#endif
#include "../arch/x86_64/host_call.h"
#include "../memory/port.h"
#include "../memory/reporting.h"
#include "../task/boot.h"
#include "../task/time_port.h"

#include <linux/console.h>
#include <linux/binfmts.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/printk.h>
#include <linux/sched.h>
#include <linux/sched/idle.h>
#include <linux/smp.h>
#include <linux/sprintf.h>
#include <linux/start_kernel.h>
#include <linux/string.h>
#include <linux/kobox_boot.h>
#include <linux/sched/signal.h>
#include <linux/vmalloc.h>

#if KOBOX_BOOT_I915 && defined(CONFIG_ACPI)
#include <asm/acpi.h>
#endif
#include <asm/setup.h>
#include <asm/smp.h>
#include <asm/sections.h>
#include <asm/i8259.h>
#include <asm/apic.h>
#include <asm/set_memory.h>
#include <asm/x86_init.h>
#include <asm/fpu/sched.h>
#include <asm/pci_x86.h>
#include <asm/memtype.h>

static const struct kobox_linux_boot_layout *boot_layout;
static unsigned long image_alias_probe;

bool kobox_linux_boot_text_address(unsigned long address)
{
	return kernel_text_address(address);
}

bool kobox_linux_boot_host_init(void)
{
	return boot_layout && boot_layout->kernel_main;
}

void __noreturn kobox_linux_boot_run_init(void)
{
	int status;

	if (!kobox_linux_boot_host_init() || task_pid_nr(current) != 1 ||
	    system_state != SYSTEM_RUNNING || !kernel_set_to_readonly ||
	    !rcu_inkernel_boot_has_ended())
		panic("invalid hosted PID 1 boot handoff");
	status = kobox_linux_reporting_start(&boot_layout->task.memory);
	if (status)
		panic("hosted page reporting registration failed: %d", status);
	boot_layout->kernel_main(boot_layout->kernel_argument);
	panic("hosted PID 1 entry returned");
}

/* Keep upstream init/main.c untouched. The final link redirects external
 * kernel_execve references here; only the fully initialized hosted PID 1 is
 * handed to its host service. Every other caller uses Linux's real exec path.
 */
int __real_kernel_execve(const char *filename, const char *const *argv,
			 const char *const *envp);

int __wrap_kernel_execve(const char *filename, const char *const *argv,
			 const char *const *envp)
{
	if (kobox_linux_boot_host_init() && task_pid_nr(current) == 1 &&
	    system_state == SYSTEM_RUNNING && kernel_set_to_readonly &&
	    rcu_inkernel_boot_has_ended())
		kobox_linux_boot_run_init();
	return __real_kernel_execve(filename, argv, envp);
}

void __real_prepare_namespace(void);

void __wrap_prepare_namespace(void)
{
	/* CONFIG_BLOCK makes upstream PID 1 attempt a physical root mount before
	 * kernel_execve. A hosted sandbox has only a private rootfs for its
	 * modules; the PachaOS root belongs to filed outside this Linux process.
	 * Keep the upstream path intact for non-hosted launches. */
	if (kobox_linux_boot_host_init())
		return;
	__real_prepare_namespace();
}

/* Keep upstream mm/vmalloc.c unchanged. Once its ioremap page tables are
 * complete, publish the authoritative PTEs to the host mapping backend. A
 * failed publication is returned to the normal ioremap rollback path. */
int __real_ioremap_page_range(unsigned long address, unsigned long end,
			      phys_addr_t physical, pgprot_t protection);

int __wrap_ioremap_page_range(unsigned long address, unsigned long end,
			      phys_addr_t physical, pgprot_t protection)
{
	int result = __real_ioremap_page_range(address, end, physical,
					       protection);

	if (result) {
		pr_err("kobox-mmio: ioremap page tables phys=%pa bytes=%lu status=%d\n",
		       &physical, end - address, result);
		return result;
	}
	result = kobox_linux_memory_publish(address, end);
	if (result)
		pr_err("kobox-mmio: ioremap publish phys=%pa bytes=%lu status=%d\n",
		       &physical, end - address, result);
	return result;
}

/* Upstream ioremap returns NULL without a diagnostic for these two earlier
 * failures. Keep the Linux implementation untouched, but expose the failing
 * stage so a real PCI BAR cannot masquerade as an arbitrary driver ENOMEM. */
struct vm_struct *__real_get_vm_area_caller(unsigned long size,
					    unsigned long flags, const void *caller);

struct vm_struct *__wrap_get_vm_area_caller(unsigned long size,
					    unsigned long flags, const void *caller)
{
	struct vm_struct *area = __real_get_vm_area_caller(size, flags, caller);

	if (!area && (flags & VM_IOREMAP))
		pr_err("kobox-mmio: ioremap virtual area bytes=%lu caller=%pS failed\n",
		       size, caller);
	return area;
}

int __real_memtype_kernel_map_sync(u64 base, unsigned long size,
				  enum page_cache_mode pcm);

int __wrap_memtype_kernel_map_sync(u64 base, unsigned long size,
				  enum page_cache_mode pcm)
{
	int result = __real_memtype_kernel_map_sync(base, size, pcm);

	if (result)
		pr_err("kobox-mmio: ioremap memory type phys=%pa bytes=%lu status=%d\n",
		       &base, size, result);
	return result;
}

static void protect_image(unsigned long begin, unsigned long end,
			  unsigned int protection)
{
	unsigned long offset = begin - (unsigned long)_text;
	int status;

	if (!boot_layout || begin >= end || begin & ~PAGE_MASK ||
	    end & ~PAGE_MASK || offset >= (unsigned long)(__bss_stop - _text) ||
	    end - begin > (unsigned long)(__bss_stop - _text) - offset)
		panic("invalid hosted image protection range");
	/* Keep the machine PTEs authoritative for later full TLB publication;
	 * otherwise a module CPA flush could re-enable writes to core rodata.
	 */
	kobox_linux_memory_image_permissions(offset, end - begin,
		!protection || (protection & KOBOX_IMAGE_WRITE));
	status = boot_layout->image_protect(boot_layout->image, offset,
					  end - begin, protection);
	if (status)
		panic("hosted image protection failed: %d", status);
}

void free_init_pages(const char *what, unsigned long begin, unsigned long end)
{
	unsigned long address;
	void *alias;

	if (begin == end)
		return;
	/* Revoke the executable/image alias before buddy can reuse these PFNs.
	 * Linux still poisons, releases and accounts every actual reserved page.
	 */
	alias = kobox_linux_boot_text_alias((void *)begin, end - begin);
	for (address = (unsigned long)alias;
	     address < (unsigned long)alias + end - begin; address += PAGE_SIZE)
		if (!PageReserved(virt_to_page((void *)address)))
			panic("hosted init page was not reserved");
	protect_image(begin, end, 0);
	free_reserved_area(alias, (char *)alias + end - begin,
			   POISON_FREE_INITMEM, what);
}

void mark_rodata_ro(void)
{
	extern char __start_ro_after_init[], __end_ro_after_init[];

	if (system_state != SYSTEM_FREEING_INITMEM || kernel_set_to_readonly)
		panic("hosted image publication outside boot end");
	protect_image((unsigned long)_stext, PAGE_ALIGN((unsigned long)_etext),
		      KOBOX_IMAGE_READ | KOBOX_IMAGE_EXECUTE);
	protect_image((unsigned long)__start_rodata,
		      PAGE_ALIGN((unsigned long)__end_rodata), KOBOX_IMAGE_READ);
	protect_image((unsigned long)__start_ro_after_init,
		      (unsigned long)__end_ro_after_init, KOBOX_IMAGE_READ);
	/* Fixed-image headers, address tables and writable data retain their own
	 * PT_LOAD mappings. Native PMD-gap reclamation cannot describe those host
	 * mappings.
	 */
	kernel_set_to_readonly = 1;
}

void *kobox_linux_boot_text_alias(void *where, unsigned long size)
{
	const struct kobox_linux_memory_layout *memory;
	unsigned long offset = (unsigned long)where - (unsigned long)_text;
	unsigned long image_size = __bss_stop - _text;

	if (!boot_layout || !size || offset >= image_size ||
	    size > image_size - offset)
		__builtin_trap();
	memory = &boot_layout->task.memory;
	return (char *)memory->direct_map + memory->kernel_image_physical_base +
		offset;
}

static bool image_is_shared(void)
{
	unsigned long *alias = kobox_linux_boot_text_alias(&image_alias_probe,
							 sizeof(image_alias_probe));
	bool shared;

	WRITE_ONCE(*alias, 0x6b6f626f78UL);
	shared = READ_ONCE(image_alias_probe) == 0x6b6f626f78UL;
	WRITE_ONCE(*alias, 0);
	return shared;
}

static void host_console_write(struct console *console, const char *text,
			       unsigned int length)
{
	boot_layout->console_write(boot_layout->console_context, text, length);
}

static struct console host_console = {
	.name = "kobox",
	.write = host_console_write,
	.flags = CON_BOOT | CON_PRINTBUFFER,
	.index = -1,
};

void kobox_linux_boot_diagnostic(const char *format, ...)
{
	char text[512];
	va_list arguments;
	int length;

	/* The fixed core may have PRINTK disabled. Failure diagnostics still
	 * use the existing text-only host boundary, without allocation or a
	 * persistent console-registration change.
	 */
	va_start(arguments, format);
	length = vscnprintf(text, sizeof(text), format, arguments);
	va_end(arguments);
	kobox_host_call((boot_layout->console_write(boot_layout->console_context,
						   text, length), 0));
}

void __init trap_init(void)
{
	int status;

	if (!boot_layout || !irqs_disabled() || raw_smp_processor_id())
		__builtin_trap();
	/* The host owns IDT/GDT/TSS and native exception stacks. Its synchronous
	 * faults enter the Linux exception-table and WARN/BUG paths via this port.
	 */
	status = boot_layout->exceptions_install(kobox_linux_exception_dispatch);
	if (status)
		panic("hosted exception registration failed: %d", status);
}

void __init init_IRQ(void)
{
	if (!irqs_disabled() || raw_smp_processor_id() || nr_legacy_irqs())
		__builtin_trap();
	/* Reuse Linux's vector reservation and CPU-online accounting. Host CPU
	 * notifications already supply the interrupt entry; no IDT/PIC is ours.
	 */
	lapic_assign_system_vectors();
}

void __init setup_arch(char **command_line)
{
	int status;

	if (!boot_layout || !irqs_disabled())
		__builtin_trap();
	/* The hosted platform has no legacy PIC to probe or program. */
	legacy_pic = &null_legacy_pic;
	apic_is_disabled = true;
	/* PCI resources enter through the host bridge, never BIOS, ECAM or
	 * machine-global configuration ports. No such access is granted here.
	 */
	pci_probe = PCI_PROBE_NOEARLY;
	status = kobox_linux_memory_setup_arch();
	if (status)
		panic("hosted RAM setup failed: %d", status);
	if (strscpy(boot_command_line, boot_layout->command_line,
		    COMMAND_LINE_SIZE) < 0)
		panic("hosted command line exceeds COMMAND_LINE_SIZE");
	*command_line = boot_command_line;
	register_console(&host_console);
#if KOBOX_BOOT_POWER
	status = kobox_power_acpi_init(boot_layout);
	if (status)
		panic("hosted ACPI table initialization failed: %d", status);
#endif
}

static void __init host_prepare_boot_cpu(void)
{
	kobox_linux_memory_set_cpu(0);
}

static void __init host_prepare_cpus(unsigned int max_cpus)
{
	int status;

	if (max_cpus != KOBOX_LINUX_MEMORY_LOGICAL_CPUS)
		panic("hosted boot requires two logical CPUs");
	status = kobox_linux_task_prepare_cpus();
	if (status)
		panic("hosted CPU topology setup failed: %d", status);
}

static void __init host_cpus_done(unsigned int max_cpus)
{
	if (num_online_cpus() != KOBOX_LINUX_MEMORY_LOGICAL_CPUS)
		panic("hosted CPUHP bringup incomplete");
}

static void __noreturn host_secondary_entry(void)
{
	unsigned int cpu = raw_smp_processor_id();

	local_irq_disable();
	preempt_count_set(PREEMPT_DISABLED);
	fpu__init_cpu();
	mmgrab(&init_mm);
	current->active_mm = &init_mm;
	cpuhp_ap_sync_alive();
	/* Linux executes its own CPUHP starting callbacks on this CPU. */
	notify_cpu_starting(cpu);
	set_cpu_online(cpu, true);
	kobox_task_clock_init();
	local_irq_enable();
	cpu_startup_entry(CPUHP_AP_ONLINE_IDLE);
}

static void __init host_install_secondary_entry(void)
{
	int status = kobox_linux_task_install_secondary_entry(host_secondary_entry);

	if (status)
		panic("hosted AP trampoline registration failed: %d", status);
}

void arch_cpu_idle_exit(void)
{
	kobox_linux_task_idle_exit();
}

void __init time_init(void)
{
	int status = kobox_linux_task_register_clocksource();

	if (status)
		panic("hosted clocksource registration failed: %d", status);
	kobox_task_clock_init();
}

__attribute__((visibility("default")))
int kobox_linux_boot_start(const struct kobox_linux_boot_layout *layout,
			   struct kobox_linux_task_report *report)
{
	int status;

	if (boot_layout || !layout || layout->size != sizeof(*layout) ||
	    !layout->exceptions_install || !layout->command_line ||
	    !layout->console_write || !layout->kernel_main ||
	    !layout->image_protect || !layout->image)
		return -EINVAL;
	status = kobox_linux_resource_port_install(layout->resources);
	if (status)
		return status;
	status = kobox_linux_task_bind_boot(&layout->task, report);
	if (status)
		return status;
	boot_layout = layout;
	if (!image_is_shared())
		return -EINVAL;
	smp_ops.smp_prepare_boot_cpu = host_prepare_boot_cpu;
	smp_ops.smp_prepare_cpus = host_prepare_cpus;
	smp_ops.smp_cpus_done = host_cpus_done;
	smp_ops.kick_ap_alive = kobox_linux_task_kick_cpu;
	x86_platform.realmode_init = host_install_secondary_entry;
#if KOBOX_BOOT_I915 && defined(CONFIG_ACPI)
	/* The EC sandbox owns ACPICA and SCI. i915 uses the PCI OpRegion. */
	disable_acpi();
#endif
	start_kernel();
}
