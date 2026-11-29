// SPDX-License-Identifier: GPL-2.0-only
#include <linux/ctype.h>
#include <linux/errno.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/sysfs.h>
#include "fs_backlight.h"
#include "../arch/x86_64/host_call.h"

/* The storage namespace presents regular kernfs files. The GPU owner
 * executes every numeric access against its registered Linux backlight. */
static DEFINE_MUTEX(registration_lock);
static struct kobject *devices, *panel;
static struct kobox_fs_backlight_ops owner;

static ssize_t level_show(struct kobject *obj, struct kobj_attribute *attr, char *buf);
static ssize_t level_store(struct kobject *obj, struct kobj_attribute *attr,
			   const char *buf, size_t count);

static struct kobj_attribute brightness = __ATTR(brightness, 0644, level_show, level_store);
static struct kobj_attribute actual = __ATTR(actual_brightness, 0444, level_show, NULL);
static struct kobj_attribute maximum = __ATTR(max_brightness, 0444, level_show, NULL);

static ssize_t level_show(struct kobject *obj, struct kobj_attribute *attr, char *buf)
{
	unsigned int id = attr == &brightness ? 0 : attr == &actual ? 1 : 2;
	int value = kobox_host_call(owner.level(owner.context, id, false, 0));

	return value < 0 ? value : sysfs_emit(buf, "%d\n", value);
}

static ssize_t level_store(struct kobject *obj, struct kobj_attribute *attr,
			   const char *buf, size_t count)
{
	unsigned int value;
	int error = kstrtouint(buf, 0, &value);

	if (!error)
		error = kobox_host_call(owner.level(owner.context, 0, true, value));
	return error < 0 ? error : (ssize_t)count;
}

static ssize_t type_show(struct kobject *obj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "raw\n");
}
static struct kobj_attribute type_attr = __ATTR(type, 0444, type_show, NULL);
static struct attribute *attrs[] = {
	&brightness.attr, &actual.attr, &maximum.attr, &type_attr.attr, NULL
};
static const struct attribute_group group = { .attrs = attrs };

int kobox_fs_backlight_init(void)
{
	devices = kobject_create_and_add("kobox_backlights", kernel_kobj);
	return devices ? 0 : -ENOMEM;
}

int kobox_linux_fs_backlight_attach(const char *name, const struct kobox_fs_backlight_ops *ops)
{
	int error = 0;
	size_t length;

	if (!name || !ops || !ops->level)
		return -EINVAL;
	length = strnlen(name, 64);
	if (!length || length == 64)
		return -EINVAL;
	for (size_t i = 0; i < length; ++i)
		if (!isalnum(name[i]) && name[i] != '_' && name[i] != '-')
			return -EINVAL;
	mutex_lock(&registration_lock);
	if (!devices || panel) {
		error = devices ? -EBUSY : -ENODEV;
		goto out;
	}
	panel = kobject_create_and_add(name, devices);
	if (!panel) {
		error = -ENOMEM;
		goto out;
	}
	owner = *ops;
	error = sysfs_create_group(panel, &group);
	if (error) {
		kobject_put(panel);
		panel = NULL;
		memset(&owner, 0, sizeof(owner));
	}
out:
	mutex_unlock(&registration_lock);
	return error;
}

void kobox_linux_fs_backlight_detach(void)
{
	mutex_lock(&registration_lock);
	if (panel) {
		/* kernfs drains active methods before their callback context goes away. */
		sysfs_remove_group(panel, &group);
		kobject_put(panel);
		panel = NULL;
		memset(&owner, 0, sizeof(owner));
	}
	mutex_unlock(&registration_lock);
}

void kobox_fs_backlight_exit(void)
{
	kobox_linux_fs_backlight_detach();
	kobject_put(devices);
	devices = NULL;
}
