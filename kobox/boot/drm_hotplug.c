// SPDX-License-Identifier: GPL-2.0-only
#include <linux/kobject.h>
#include <linux/string.h>

int __real_kobject_uevent_env(struct kobject *, enum kobject_action, char *[]);
void kobox_linux_drm_hotplug(void);

/* Called only from this GPU sandbox's DRM module. Preserve Linux delivery
 * and also wake the native owner when DRM requests a connector reprobe. */
int __wrap_kobject_uevent_env(struct kobject *object, enum kobject_action action,
                              char *env[])
{
    int ret = __real_kobject_uevent_env(object, action, env);
    if (action == KOBJ_CHANGE && env)
        for (unsigned int i = 0; env[i]; ++i)
            if (!strcmp(env[i], "HOTPLUG=1")) {
                kobox_linux_drm_hotplug();
                break;
            }
    return ret;
}
