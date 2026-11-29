/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KOBOX_BOOT_DRM_FILE_H
#define KOBOX_BOOT_DRM_FILE_H

#ifdef __KERNEL__
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/types.h>
#include <linux/wait.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

struct kobox_linux_drm_file;
int kobox_linux_drm_i915_create_ext(struct kobox_linux_drm_file *, uint64_t,
    uint32_t, const void *, size_t, uint64_t *, uint32_t *);
int kobox_linux_drm_i915_execbuffer(struct kobox_linux_drm_file *, const void *, size_t, void *, size_t);
int kobox_linux_drm_i915_context(struct kobox_linux_drm_file *, uint32_t,
    const void *, size_t, const void *, size_t, uint32_t *);
int kobox_linux_drm_i915_get_aperture(struct kobox_linux_drm_file *, uint64_t *, uint64_t *);
int kobox_linux_drm_i915_context_getparam(struct kobox_linux_drm_file *, uint32_t, uint64_t, uint64_t *);
int kobox_linux_drm_i915_getparam(struct kobox_linux_drm_file *, int32_t, int32_t *);
/* Fixed scalar UAPI records only. Input and capacity are checked against the
 * shared BO shape. No-result commands accept NULL output. WAIT copies its
 * UAPI prefix after dispatch even on errors; caller encodes errno separately
 * in the typed completion. Other output changes only on success. Restarted
 * WAIT returns EINTR; admission failures never change output. */
int kobox_linux_drm_i915_bo(struct kobox_linux_drm_file *, uint32_t command,
    const void *input, size_t bytes, void *output, size_t capacity);
/* Private LE aux: count 24-byte {id:u64, length:i32, flags:u32, offset:u64}
 * items, followed by blobs in item order at eight-byte aligned offsets.
 * Positive lengths with offset zero retain Linux's NULL-pointer semantics;
 * nonpositive lengths require offset zero. bytes is the exact final extent,
 * with no trailing padding. Only item lengths and driver-owned blobs change.
 * Per-item errors are returned inside a successful ioctl, as in Linux. */
int kobox_linux_drm_i915_query(struct kobox_linux_drm_file *, uint32_t flags,
    uint32_t count, void *data, size_t bytes);
struct kobox_linux_drm_mapping;
struct dma_fence;

/* Private, typed results, never a wire layout or a userspace pointer table. */
struct kobox_linux_drm_version {
	int major, minor, patchlevel;
	size_t name_length, date_length, description_length;
	char name[128];
	char date[32];
	char description[256];
};

struct kobox_linux_drm_client {
	uint32_t authenticated;
	uint64_t process_id, user_id, magic, ioctl_count;
};

struct kobox_linux_drm_resources {
	uint32_t fb_count, crtc_count, connector_count, encoder_count;
	uint32_t min_width, max_width, min_height, max_height;
};

struct kobox_linux_drm_mode {
	uint32_t clock;
	uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
	uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
	uint32_t vrefresh, flags, type;
	char name[32];
};

struct kobox_linux_drm_property_value {
	uint32_t property_id, reserved;
	uint64_t value;
};

struct kobox_linux_drm_property_enum {
	uint64_t value;
	char name[32];
};

struct kobox_linux_drm_property {
	uint32_t flags, value_count, enum_count;
	char name[32];
};

struct kobox_linux_drm_plane {
	uint32_t plane_id, crtc_id, fb_id, possible_crtcs;
	uint32_t gamma_size, format_count;
};

struct kobox_linux_drm_plane_set {
	uint32_t plane_id, crtc_id, fb_id, flags;
	int32_t crtc_x, crtc_y;
	uint32_t crtc_width, crtc_height;
	uint32_t source_x, source_y, source_width, source_height;
};

struct kobox_linux_drm_atomic_object {
	uint32_t object_id, first_property, property_count;
};

struct kobox_linux_drm_atomic_property {
	uint32_t property_id, value_kind;
	uint64_t value;
};

struct kobox_linux_drm_connector {
	uint32_t encoder_id, connector_id, connector_type, connector_type_id;
	uint32_t connection, width_mm, height_mm, subpixel;
	uint32_t mode_count, property_count, encoder_count;
};

struct kobox_linux_drm_encoder {
	uint32_t encoder_id, encoder_type, crtc_id;
	uint32_t possible_crtcs, possible_clones;
};

struct kobox_linux_drm_crtc {
	uint32_t crtc_id, fb_id, x, y, gamma_size, mode_valid;
	struct kobox_linux_drm_mode mode;
};

struct kobox_linux_drm_vblank {
	uint32_t type, sequence;
	uint64_t timestamp_ns;
};

struct kobox_linux_drm_crtc_sequence {
	uint32_t active;
	uint64_t sequence, timestamp_ns;
};

struct kobox_linux_drm_rectangle {
	uint32_t x1, y1, x2, y2;
};

struct kobox_linux_drm_cursor {
	uint32_t flags, crtc_id;
	int32_t x, y;
	uint32_t width, height, handle;
	int32_t hot_x, hot_y;
};

struct kobox_linux_drm_fb2 {
	uint32_t fb_id, width, height, pixel_format, flags;
	uint32_t handles[4], pitches[4], offsets[4];
	uint64_t modifiers[4];
};

struct kobox_linux_drm_fb {
	uint32_t fb_id, width, height, pitch;
	uint32_t bits_per_pixel, depth, handle;
};

struct kobox_linux_drm_dumb_buffer {
	uint32_t height, width, bits_per_pixel, flags;
	uint32_t handle, pitch;
	uint64_t size;
};

struct kobox_linux_virtgpu_resource_create {
	uint32_t target, format, bind, width, height, depth, array_size;
	uint32_t last_level, sample_count, flags, backing_handle;
	uint32_t bo_handle, resource_handle, size, stride;
};

struct kobox_linux_virtgpu_resource_info {
	uint32_t bo_handle, resource_handle, size, blob_memory;
};

struct kobox_linux_virtgpu_transfer {
	uint32_t bo_handle, x, y, z, width, height, depth;
	uint32_t level, offset, stride, layer_stride;
};

/* Private provider/host result, not wire data. Physical page numbers are
 * consumed only by the host's PCI authority check, never by a DRM client. */
#define KOBOX_DRM_BACKING_RAM 0U
#define KOBOX_DRM_BACKING_DEVICE 1U
#define KOBOX_DRM_CACHE_WB 0U
#define KOBOX_DRM_CACHE_WC 1U
#define KOBOX_DRM_CACHE_UC 2U

struct kobox_linux_drm_map_pages {
	uint64_t length;
	uint32_t cache_policy;
	uint32_t backing_kind;
	uint64_t page_count;
};

#ifdef __KERNEL__
/* DRM and GEM are native modules, while the hosted file owner belongs to the
 * boot core. A driver-side provider keeps that dependency in the valid
 * core <- module direction. The provider owns private_mapping until release. */
struct kobox_linux_drm_mapping_operations {
	size_t size;
	int (*get_size)(struct file *file, uint32_t handle, uint64_t *size);
	int (*map)(struct file *file, uint32_t handle, uint32_t mapping_rights,
		   uint32_t cache_kind, uint64_t driver_offset, uint64_t *page_indices, size_t page_capacity,
		   struct kobox_linux_drm_map_pages *result,
		   void **private_mapping);
	int (*release)(void *private_mapping);
};

/* Private readiness observer for one hosted DRM open-file description.
 * notify runs from the DRM waitqueue wake path and therefore may only publish
 * fixed, nonblocking host state. Event payloads remain owner-task work. */
struct kobox_linux_drm_event_observer {
	wait_queue_entry_t wait;
	struct kobox_linux_drm_file *file;
	void *context;
	void (*notify)(void *context);
	bool attached;
};

struct kobox_i915_mapping_api;
/* A successful get pins the real provider module until put. */
const struct kobox_i915_mapping_api *kobox_linux_drm_i915_mapping_get(void);
void kobox_linux_drm_i915_mapping_put(void);
int kobox_linux_drm_mapping_quiesce(void);

int kobox_linux_drm_mapping_register(
	const struct kobox_linux_drm_mapping_operations *operations,
	struct module *owner);
void kobox_linux_drm_mapping_unregister(
	const struct kobox_linux_drm_mapping_operations *operations);
int kobox_linux_drm_event_attach(struct kobox_linux_drm_file *file,
				 struct kobox_linux_drm_event_observer *observer,
				 void (*notify)(void *context), void *context);
int kobox_linux_drm_event_detach(
	struct kobox_linux_drm_event_observer *observer);
#endif

/* The caller must supply the render devt discovered under its authorized
 * device. This is not an API for opening peer-supplied major/minor numbers.
 * All calls, including close, belong to the opening Linux task (no mm).
 * The internal FD must never be shared, duplicated, or passed to a client.
 */
#ifdef __KERNEL__
int kobox_linux_drm_open(dev_t device, uint32_t node_type,
			 struct kobox_linux_drm_file **out);
/* Verify real open-file descriptions and DRM private state are independent;
 * expose no native identity values to the adapter or wire. */
int kobox_linux_drm_distinct(struct kobox_linux_drm_file *left,
			    struct kobox_linux_drm_file *right);
#endif
int kobox_linux_drm_version(struct kobox_linux_drm_file *file,
			    const size_t capacity[3],
			    struct kobox_linux_drm_version *out);
int kobox_linux_drm_get_cap(struct kobox_linux_drm_file *file, uint64_t capability,
			    uint64_t *value);
int kobox_linux_drm_amdgpu_info(struct kobox_linux_drm_file *file,
				uint32_t query, const uint32_t *selectors,
				void *output, size_t size);
int kobox_linux_drm_amdgpu_simple(struct kobox_linux_drm_file *file,
				 uint32_t command_id, const void *request,
				 size_t request_size, uint64_t deadline_ns,
				 void *record, size_t record_capacity,
				 uint32_t *record_id, size_t *record_size);
int kobox_linux_drm_gem_size(struct kobox_linux_drm_file *file,
			     uint32_t handle, uint64_t *size);
int kobox_linux_drm_amdgpu_mmap_validate(struct kobox_linux_drm_file *file,
					 uint32_t handle);
struct kb2_amdgpu_cs_part;
int kobox_linux_drm_amdgpu_cs(struct kobox_linux_drm_file *file,
			     uint32_t context_id, uint32_t bo_list_handle,
			     const struct kb2_amdgpu_cs_part *parts, size_t count,
			     const void *data, size_t bytes, uint64_t *sequence);
/* Optional AMDGPU inspection only: query the upstream on-die sensor through
 * the render file owned by the Linux launch task. Not a peer-facing ioctl.
 */
int kobox_linux_drm_amdgpu_temperature(struct kobox_linux_drm_file *file,
					  uint32_t *millidegrees);
int kobox_linux_drm_amdgpu_average_power(struct kobox_linux_drm_file *file,
					    uint32_t *watts);
int kobox_linux_drm_set_client_cap(struct kobox_linux_drm_file *file,
				    uint64_t capability, uint64_t value);
int kobox_linux_drm_master(struct kobox_linux_drm_file *file, bool acquire);
int kobox_linux_drm_get_magic(struct kobox_linux_drm_file *file, uint32_t *magic);
int kobox_linux_drm_get_client(struct kobox_linux_drm_file *file, int32_t index,
			      struct kobox_linux_drm_client *client);
int kobox_linux_drm_auth_magic(struct kobox_linux_drm_file *file, uint32_t magic);
int kobox_linux_drm_wait_vblank(struct kobox_linux_drm_file *file,
		uint32_t type, uint32_t sequence, uint64_t event_token,
		struct kobox_linux_drm_vblank *out);
int kobox_linux_drm_crtc_get_sequence(struct kobox_linux_drm_file *file,
		uint32_t crtc_id, struct kobox_linux_drm_crtc_sequence *out);
int kobox_linux_drm_crtc_queue_sequence(struct kobox_linux_drm_file *file,
		uint32_t crtc_id, uint32_t flags, uint64_t sequence,
		uint64_t event_token, uint64_t *actual_sequence);
int kobox_linux_drm_gamma(struct kobox_linux_drm_file *file, bool set,
		uint32_t crtc_id, uint32_t count, uint16_t *red,
		uint16_t *green, uint16_t *blue);
int kobox_linux_drm_resources(struct kobox_linux_drm_file *file,
		uint32_t *fbs, size_t fb_capacity,
		uint32_t *crtcs, size_t crtc_capacity,
		uint32_t *connectors, size_t connector_capacity,
		uint32_t *encoders, size_t encoder_capacity,
		struct kobox_linux_drm_resources *out);
int kobox_linux_drm_connector(struct kobox_linux_drm_file *file,
		uint32_t connector_id,
		struct kobox_linux_drm_mode *modes, size_t mode_capacity,
		struct kobox_linux_drm_property_value *properties,
		size_t property_capacity,
		uint32_t *encoders, size_t encoder_capacity,
		struct kobox_linux_drm_connector *out);
int kobox_linux_drm_encoder(struct kobox_linux_drm_file *file,
		uint32_t encoder_id, struct kobox_linux_drm_encoder *out);
int kobox_linux_drm_get_crtc(struct kobox_linux_drm_file *file,
		uint32_t crtc_id, struct kobox_linux_drm_crtc *out);
int kobox_linux_drm_set_crtc(struct kobox_linux_drm_file *file,
		uint32_t crtc_id, uint32_t fb_id, uint32_t x, uint32_t y,
		const uint32_t *connectors, size_t connector_count,
		const struct kobox_linux_drm_mode *mode);
int kobox_linux_drm_page_flip(struct kobox_linux_drm_file *file,
		uint32_t crtc_id, uint32_t fb_id, uint32_t flags,
		uint32_t sequence, uint64_t event_token);
int kobox_linux_drm_set_plane(struct kobox_linux_drm_file *file,
		const struct kobox_linux_drm_plane_set *plane);
int kobox_linux_drm_cursor(struct kobox_linux_drm_file *file,
		const struct kobox_linux_drm_cursor *cursor);
int kobox_linux_drm_dirty_fb(struct kobox_linux_drm_file *file,
		uint32_t fb_id, uint32_t flags, uint32_t color,
		const struct kobox_linux_drm_rectangle *rectangles,
		size_t rectangle_count);
int kobox_linux_drm_add_fb(struct kobox_linux_drm_file *file,
		struct kobox_linux_drm_fb *framebuffer);
int kobox_linux_drm_close_fb(struct kobox_linux_drm_file *file,
		uint32_t fb_id);
int kobox_linux_drm_remove_fb(struct kobox_linux_drm_file *file,
		uint32_t fb_id);
int kobox_linux_drm_destroy_dumb(struct kobox_linux_drm_file *file,
		uint32_t handle);
int kobox_linux_drm_set_property(struct kobox_linux_drm_file *file,
		uint32_t connector_id, uint32_t property_id, uint64_t value);
int kobox_linux_drm_get_fb(struct kobox_linux_drm_file *file,
		uint32_t fb_id, struct kobox_linux_drm_fb *out);
int kobox_linux_drm_get_fb2(struct kobox_linux_drm_file *file,
		uint32_t fb_id, struct kobox_linux_drm_fb2 *out);
int kobox_linux_drm_add_fb2(struct kobox_linux_drm_file *file,
		struct kobox_linux_drm_fb2 *framebuffer);
int kobox_linux_drm_object_properties(struct kobox_linux_drm_file *file,
		uint32_t object_id, uint32_t object_type,
		struct kobox_linux_drm_property_value *properties,
		size_t property_capacity, uint32_t *property_count);
int kobox_linux_drm_plane_resources(struct kobox_linux_drm_file *file,
		uint32_t *planes, size_t capacity, uint32_t *count);
int kobox_linux_drm_plane(struct kobox_linux_drm_file *file,
		uint32_t plane_id, uint32_t *formats, size_t capacity,
		struct kobox_linux_drm_plane *out);
int kobox_linux_drm_property(struct kobox_linux_drm_file *file,
		uint32_t property_id, uint64_t *values, size_t value_capacity,
		struct kobox_linux_drm_property_enum *enums, size_t enum_capacity,
		struct kobox_linux_drm_property *out);
int kobox_linux_drm_property_blob(struct kobox_linux_drm_file *file,
		uint32_t blob_id, void *data, size_t capacity, uint32_t *required);
int kobox_linux_drm_create_property_blob(struct kobox_linux_drm_file *file,
		const void *data, size_t bytes, uint32_t *blob_id);
int kobox_linux_drm_destroy_property_blob(struct kobox_linux_drm_file *file,
		uint32_t blob_id);
int kobox_linux_drm_atomic(struct kobox_linux_drm_file *file,
		uint32_t flags, const struct kobox_linux_drm_atomic_object *objects,
		size_t object_count,
		const struct kobox_linux_drm_atomic_property *properties,
		size_t property_count, uint64_t event_token);
int kobox_linux_drm_create_dumb(struct kobox_linux_drm_file *file,
		struct kobox_linux_drm_dumb_buffer *buffer);
int kobox_linux_drm_poll_events(struct kobox_linux_drm_file *file,
				uint32_t requested, uint32_t *ready);
int kobox_linux_drm_read_events(struct kobox_linux_drm_file *file,
				void *output, size_t capacity, size_t *bytes);
int kobox_linux_drm_gem_close(struct kobox_linux_drm_file *file,
				      uint32_t handle);
int kobox_linux_drm_prime_export(struct kobox_linux_drm_file *file,
				 uint32_t handle, uint32_t flags, int *dma_fd);
int kobox_linux_drm_prime_import(struct kobox_linux_drm_file *file,
				 int dma_fd, uint32_t *handle);
/* Linux FD values stay inside the owner core and its service ledger.
 * Never serialize them or accept native client FD numbers here. */
int kobox_linux_drm_syncobj_export_file(struct kobox_linux_drm_file *, uint32_t, int *);
int kobox_linux_drm_syncobj_import_file(struct kobox_linux_drm_file *, uint32_t, int);
int kobox_linux_drm_dmabuf_export_file(int, uint32_t, int *);
int kobox_linux_drm_dmabuf_import_file(int, uint32_t, int);
int kobox_linux_drm_syncobj_create(struct kobox_linux_drm_file *file,
					 uint32_t flags, uint32_t *handle);
int kobox_linux_drm_syncobj_destroy(struct kobox_linux_drm_file *file,
					  uint32_t handle);
int kobox_linux_drm_syncobj_wait(struct kobox_linux_drm_file *file,
				       const void *handle_bytes, size_t handle_count,
				       int64_t timeout_nsec, uint32_t flags,
				       uint64_t fence_deadline_ns,
				       uint32_t *first_signaled);
int kobox_linux_drm_syncobj_array(struct kobox_linux_drm_file *file,
					const void *handle_bytes, size_t handle_count,
					bool signal);
int kobox_linux_drm_virtgpu_getparam(struct kobox_linux_drm_file *file,
				     uint64_t parameter, uint64_t *value);
int kobox_linux_drm_virtgpu_get_caps(struct kobox_linux_drm_file *file,
				     uint32_t capset_id,
				     uint32_t capset_version,
				     void *output, size_t capacity);
int kobox_linux_drm_virtgpu_context_init(struct kobox_linux_drm_file *file,
					 uint32_t parameter_mask,
					 uint32_t capset_id,
					 uint32_t ring_count,
					 uint64_t poll_ring_mask,
					 const void *debug_name,
					 size_t debug_name_size);
int kobox_linux_drm_virtgpu_execbuffer(struct kobox_linux_drm_file *file,
				       uint32_t flags, uint32_t ring_index,
				       const void *command, size_t command_size,
				       const void *handle_bytes, size_t handle_count,
				       const void *input_syncobjs, size_t input_count,
				       const void *output_syncobjs, size_t output_count,
				       struct dma_fence **completion);
int kobox_linux_drm_virtgpu_resource_create(
	struct kobox_linux_drm_file *file,
	struct kobox_linux_virtgpu_resource_create *resource);
int kobox_linux_drm_virtgpu_resource_info(
	struct kobox_linux_drm_file *file,
	struct kobox_linux_virtgpu_resource_info *resource);
int kobox_linux_drm_virtgpu_transfer(struct kobox_linux_drm_file *file,
				     bool from_host,
				     const struct kobox_linux_virtgpu_transfer *transfer);
int kobox_linux_drm_virtgpu_wait(struct kobox_linux_drm_file *file,
				 uint32_t handle, uint32_t flags);
/* Resolve the real DRM fake offset and retain a pinned shmem GEM object.
 * page_indices are guest physical page numbers copied into private adapter
 * staging. The returned owner is released only by the Linux owner task. */
int kobox_linux_drm_i915_map_pages(struct kobox_linux_drm_file *file,
			      uint32_t handle, uint32_t mapping_rights, uint32_t cache_kind,
			      uint64_t *page_indices, size_t page_capacity,
			      struct kobox_linux_drm_map_pages *result,
			      struct kobox_linux_drm_mapping **owner);
int kobox_linux_drm_map_pages(struct kobox_linux_drm_file *file,
			      uint32_t handle, uint32_t mapping_rights,
			      uint64_t *page_indices, size_t page_capacity,
			      struct kobox_linux_drm_map_pages *result,
			      struct kobox_linux_drm_mapping **owner);
int kobox_linux_drm_mapping_release(
	struct kobox_linux_drm_mapping **mapping);
/* Successful ownership consumption clears *file, even if flush fails.
 * A rejected owner/FD identity leaves ownership intact and blocks unload.
 */
int kobox_linux_drm_close(struct kobox_linux_drm_file **file);

#endif
