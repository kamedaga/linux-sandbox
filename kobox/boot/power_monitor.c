// SPDX-License-Identifier: GPL-2.0-only
#include <linux/acpi.h>
#include <linux/pci.h>
#include <linux/input.h>
#include <acpi/video.h>
#include <acpi/acpi_drivers.h>
#include <linux/device.h>
#include <linux/notifier.h>
#include <linux/power_supply.h>
#include "diagnostic.h"
#include "power_monitor.h"
#include "power_tables.h"
#include <linux/workqueue.h>
#include <linux/slab.h>
#include "../../drivers/power/supply/power_supply.h"
#include "../arch/x86_64/host_call.h"

/* Bound by the power sandbox before Linux starts. */
int (*kobox_power_publish)(const char *properties, size_t bytes);

static void property(struct power_supply *psy, enum power_supply_property key,
		     const char *name, const char *event)
{
	union power_supply_propval value;
	int error = power_supply_get_property(psy, key, &value);

	if (error)
		kobox_linux_boot_diagnostic("power: %s %s %s unavailable (%d)\n",
					    event, psy->desc->name, name, error);
	else
		kobox_linux_boot_diagnostic("power: %s %s %s=%d\n",
					    event, psy->desc->name, name, value.intval);
}

static int report(struct power_supply *psy, void *event)
{
	switch (psy->desc->type) {
	case POWER_SUPPLY_TYPE_BATTERY:
		property(psy, POWER_SUPPLY_PROP_CAPACITY, "capacity", event);
		property(psy, POWER_SUPPLY_PROP_STATUS, "status", event);
		break;
	case POWER_SUPPLY_TYPE_MAINS:
		property(psy, POWER_SUPPLY_PROP_ONLINE, "online", event);
		break;
	default:
		break;
	}
	if (kobox_power_publish && (psy->desc->type == POWER_SUPPLY_TYPE_BATTERY ||
				    psy->desc->type == POWER_SUPPLY_TYPE_MAINS)) {
		struct kobj_uevent_env *env = kzalloc(sizeof(*env), GFP_KERNEL);
		if (!env)
			return -ENOMEM;
		int err = power_supply_uevent(&psy->dev, env);
		if (!err)
			err = kobox_host_call(kobox_power_publish(env->buf, env->buflen));
		kfree(env);
		if (err)
			kobox_linux_boot_diagnostic("power: sysfs publication failed (%d)\n", err);
	}
	return 0;
}

/* A discharging battery need not notify on every percentage point.
 * Sample the upstream properties separately from firmware change events. */
static void sample_power(struct work_struct *work);
static DECLARE_DELAYED_WORK(sample, sample_power);
static void sample_power(struct work_struct *work)
{
	kobox_power_report_events();
	power_supply_for_each_psy("sample", report);
	schedule_delayed_work(&sample, msecs_to_jiffies(30000));
}

static int changed(struct notifier_block *nb, unsigned long event, void *data)
{
	if (event != PSY_EVENT_PROP_CHANGED)
		return NOTIFY_DONE;
	report(data, "change");
	return NOTIFY_OK;
}

static struct notifier_block observer = { .notifier_call = changed };

/* A platform-only sandbox has no PCI host bridge to enumerate the LPC
 * parent's children. Resume the normal Linux ACPI scan at the EC that
 * the upstream EC driver already selected from the namespace. */
static int attach_ec_devices(void)
{
	acpi_handle ec = ec_get_handle();
	if (!ec || ec == ACPI_ROOT_OBJECT)
		return -ENODEV;
	acpi_scan_lock_acquire();
	struct acpi_device *adev = acpi_fetch_acpi_dev(ec);
	int result = !adev ? -ENODEV : 0;
	if (adev && !adev->flags.match_driver)
		result = acpi_bus_scan(ec);
	acpi_scan_lock_release();
	if (!result)
		wait_for_device_probe();
	return result;
}

#if IS_ENABLED(CONFIG_ACPI_VIDEO)
/* The EC executes the display's AML notifications in this namespace.
 * The PCI function and its backlight belong to the GPU sandbox. */
struct video_key_output {
	struct list_head link;
	acpi_handle handle;
};

static LIST_HEAD(video_outputs);
static struct input_dev *video_keys;

static void video_notify(acpi_handle handle, u32 event, void *context)
{
	struct input_dev *input = context;
	unsigned int code;

	switch (event) {
	case ACPI_VIDEO_NOTIFY_INC_BRIGHTNESS:
		code = KEY_BRIGHTNESSUP;
		break;
	case ACPI_VIDEO_NOTIFY_DEC_BRIGHTNESS:
		code = KEY_BRIGHTNESSDOWN;
		break;
	default:
		return;
	}
	input_report_key(input, code, 1);
	input_sync(input);
	input_report_key(input, code, 0);
	input_sync(input);
}

static acpi_status attach_video_output(acpi_handle handle, u32 depth,
				       void *context, void **result)
{
	struct video_key_output *output;
	acpi_status status;

	unsigned long long address;
	/* Evaluating _ADR initializes firmware output selectors on some panels. */
	acpi_evaluate_integer(handle, "_ADR", NULL, &address);
	if (!acpi_has_method(handle, "_BCL"))
		return AE_OK;
	output = kzalloc(sizeof(*output), GFP_KERNEL);
	if (!output)
		return AE_NO_MEMORY;
	status = acpi_install_notify_handler(handle, ACPI_DEVICE_NOTIFY, video_notify, context);
	if (ACPI_FAILURE(status)) {
		kfree(output);
		return status;
	}
	output->handle = handle;
	list_add(&output->link, &video_outputs);
	return AE_OK;
}

static void stop_video_keys(void)
{
	struct video_key_output *output, *next;

	list_for_each_entry_safe(output, next, &video_outputs, link) {
		acpi_remove_notify_handler(output->handle, ACPI_DEVICE_NOTIFY, video_notify);
		list_del(&output->link);
		kfree(output);
	}
	if (video_keys) {
		input_unregister_device(video_keys);
		video_keys = NULL;
	}
}

static void start_video_keys(void)
{
	struct acpi_device *bus;
	acpi_status status;
	int error;

	for_each_acpi_dev_match(bus, ACPI_VIDEO_HID, NULL, -1) {
		struct pci_dev *pci = acpi_get_pci_dev(bus->handle);
		bool separate_owner = !pci && !bus->dev.driver;

		pci_dev_put(pci);
		if (!separate_owner)
			continue;
		if (!video_keys) {
			video_keys = input_allocate_device();
			if (!video_keys)
				goto release_bus;
			video_keys->name = "ACPI Video Brightness Keys";
			video_keys->id.bustype = BUS_HOST;
			video_keys->dev.parent = &bus->dev;
			input_set_capability(video_keys, EV_KEY, KEY_BRIGHTNESSUP);
			input_set_capability(video_keys, EV_KEY, KEY_BRIGHTNESSDOWN);
			error = input_register_device(video_keys);
			if (error) {
				input_free_device(video_keys);
				video_keys = NULL;
				goto release_bus;
			}
		}
		status = acpi_evaluate_object(bus->handle, "_DOD", NULL, NULL);
		if (ACPI_FAILURE(status))
			kobox_linux_boot_diagnostic("power: video _DOD %s\n", acpi_format_exception(status));
		status = acpi_walk_namespace(ACPI_TYPE_DEVICE, bus->handle, 1,
				attach_video_output, NULL, video_keys, NULL);
		if (ACPI_FAILURE(status)) {
			kobox_linux_boot_diagnostic("power: video notification attach failed %s\n",
						    acpi_format_exception(status));
			stop_video_keys();
			goto release_bus;
		}
	}
	if (list_empty(&video_outputs))
		stop_video_keys();
	return;

release_bus:
	acpi_dev_put(bus);
}
#endif

int kobox_linux_power_monitor_start(void)
{
	int error = power_supply_reg_notifier(&observer);

	if (error)
		return error;
	error = attach_ec_devices();
	if (error) {
		kobox_linux_boot_diagnostic("power: EC device enumeration failed (%d)\n", error);
		power_supply_unreg_notifier(&observer);
		return error;
	}
	/* Subscribe before enumeration so a concurrently registered supply
	 * is also observed through the driver's deferred change event. */
	error = power_supply_for_each_psy("initial", report);
	if (error)
		power_supply_unreg_notifier(&observer);
	else {
#if IS_ENABLED(CONFIG_ACPI_VIDEO)
		start_video_keys();
#endif
		schedule_delayed_work(&sample, msecs_to_jiffies(30000));
	}
	return error;
}

void kobox_linux_power_monitor_stop(void)
{
#if IS_ENABLED(CONFIG_ACPI_VIDEO)
	stop_video_keys();
#endif
	cancel_delayed_work_sync(&sample);
	power_supply_unreg_notifier(&observer);
}
