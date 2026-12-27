/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef VKR_PHYSICAL_DEVICE_H
#define VKR_PHYSICAL_DEVICE_H

#include "vkr_common.h"

#include "venus-protocol/vn_protocol_renderer_util.h"

/* from drm_fourcc.h, which mingw does not have */
#define DRM_FORMAT_MOD_LINEAR 0ULL
#define DRM_FORMAT_MOD_INVALID ((1ULL << 56) - 1)
/* a D3D12 texture that the viewer can open, the same as WK_FORMAT_MOD_SCANOUT in kmod */
#define DRM_FORMAT_MOD_WK_SCANOUT (0x70ULL << 56 | 2)

struct vkr_physical_device {
   struct vkr_object base;

   struct vn_physical_device_proc_table proc_table;

   VkPhysicalDeviceProperties properties;
   uint32_t api_version;

   VkExtensionProperties *extensions;
   uint32_t extension_count;

   bool KHR_external_memory_fd;
   bool EXT_external_memory_dma_buf;

   bool KHR_external_fence_fd;
   bool KHR_external_semaphore_fd;

   bool EXT_external_memory_host;
   bool host_external_memory_win32;
   bool host_external_fence_win32;
   bool host_external_semaphore_win32;

   /* True when the extension was advertised by vkr but not by the host
    * ICD. CreateDevice must NOT pass these names to the host ICD.
    */
   bool EXT_external_memory_dma_buf_synthesized;
   bool EXT_image_drm_format_modifier_synthesized;
   bool EXT_queue_family_foreign_synthesized;

   VkPhysicalDeviceMemoryProperties memory_properties;
   VkPhysicalDeviceIDProperties id_properties;

   /* DRM format modifier that stands for the optimal tiling of this driver and device */
   uint64_t private_modifier;

   VkQueueFamilyProperties *queue_family_properties;
   uint32_t queue_family_property_count;

   struct list_head devices;
};
VKR_DEFINE_OBJECT_CAST(physical_device, VK_OBJECT_TYPE_PHYSICAL_DEVICE, VkPhysicalDevice)

/* Whether to work around the bugs of Intel's Windows driver. */
static inline bool
vkr_physical_device_is_intel(const struct vkr_physical_device *physical_dev)
{
   return physical_dev->properties.vendorID == 0x8086;
}

static inline bool
vkr_format_can_scanout(VkFormat format)
{
   return format == VK_FORMAT_B8G8R8A8_UNORM ||
          format == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
}

static inline uint32_t
vkr_physical_device_host_visible_types(const struct vkr_physical_device *physical_dev)
{
   uint32_t bits = 0;
   for (uint32_t i = 0; i < physical_dev->memory_properties.memoryTypeCount; i++) {
      if (physical_dev->memory_properties.memoryTypes[i].propertyFlags &
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
         bits |= 1u << i;
   }
   return bits;
}

void
vkr_context_init_physical_device_dispatch(struct vkr_context *ctx);

void
vkr_physical_device_destroy(struct vkr_context *ctx,
                            struct vkr_physical_device *physical_dev);

#endif /* VKR_PHYSICAL_DEVICE_H */
