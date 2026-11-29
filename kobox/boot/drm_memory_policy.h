/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KOBOX_BOOT_DRM_MEMORY_POLICY_H
#define KOBOX_BOOT_DRM_MEMORY_POLICY_H

/*
 * The hosted GPU core has a finite RAM pool and no killable Linux userspace
 * tasks. Keep room for command completion, GEM destruction and display work;
 * entering the Linux OOM killer can otherwise terminate the entire core.
 * These are admission reserves, not preallocated or permanently pinned RAM.
 */
static inline unsigned long long kobox_drm_memory_required(unsigned long long requested_bytes,
                                                           int render_client)
{
	const unsigned long long overhead = ((render_client ? 32ull : 16ull) << 20) + 65536;
	/* Partial pages need full backing. A zero-sized virtio resource needs one. */
	unsigned long long pages = requested_bytes ? (requested_bytes - 1) / 4096 + 1 : 1;
	if (pages > (~0ull - overhead) / (4096 + 64))
		return 0;
	return overhead + pages * (4096 + 64);
}

static inline int kobox_drm_memory_admit(unsigned long long free_bytes,
                                         unsigned long long requested_bytes,
                                         int render_client)
{
	unsigned long long required = kobox_drm_memory_required(requested_bytes, render_client);
	return required && free_bytes >= required;
}

#endif
