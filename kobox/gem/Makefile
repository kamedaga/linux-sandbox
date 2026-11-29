# SPDX-License-Identifier: GPL-2.0-only
obj-m += lifetime_test.o
obj-m += resource_test.o
obj-m += dma_consumer_test.o
obj-m += drm_mapping.o

# Native AMDGPU mapping uses unmodified driver-private BO definitions.
ifneq ($(CONFIG_DRM_AMDGPU),)
amd_headers := $(srctree)/drivers/gpu/drm/amd
CFLAGS_drm_mapping.o += $(addprefix -I$(amd_headers)/,include/asic_reg include amdgpu pm/inc acp/include display display/include display/modules/inc display/dc display/amdgpu_dm amdkfd)
endif
