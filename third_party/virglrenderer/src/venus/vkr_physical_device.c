/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_physical_device.h"

#include "venus-protocol/vn_protocol_renderer_device.h"

#include "vkr_context.h"
#include "vkr_device.h"
#include "vkr_instance.h"

void
vkr_physical_device_destroy(struct vkr_context *ctx,
                            struct vkr_physical_device *physical_dev)
{
   list_for_each_entry_safe (struct vkr_device, dev, &physical_dev->devices, base.track_head)
      vkr_device_destroy(ctx, dev, false);

   free(physical_dev->extensions);
   free(physical_dev->queue_family_properties);

   vkr_context_remove_object(ctx, &physical_dev->base);
}

static VkResult
vkr_instance_enumerate_physical_devices(struct vkr_instance *instance)
{
   if (instance->physical_device_count)
      return VK_SUCCESS;

   struct vn_instance_proc_table *vk = &instance->proc_table;
   uint32_t count;
   VkResult result =
      vk->EnumeratePhysicalDevices(instance->base.handle.instance, &count, NULL);
   if (result != VK_SUCCESS)
      return result;

   VkPhysicalDevice *handles = calloc(count, sizeof(*handles));
   struct vkr_physical_device **physical_devs = calloc(count, sizeof(*physical_devs));
   if (!handles || !physical_devs) {
      free(physical_devs);
      free(handles);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   result = vk->EnumeratePhysicalDevices(instance->base.handle.instance, &count, handles);
   if (result != VK_SUCCESS) {
      free(physical_devs);
      free(handles);
      return result;
   }

   instance->physical_device_count = count;
   instance->physical_device_handles = handles;
   instance->physical_devices = physical_devs;

   return VK_SUCCESS;
}

static struct vkr_physical_device *
vkr_instance_lookup_physical_device(struct vkr_instance *instance,
                                    VkPhysicalDevice handle)
{
   for (uint32_t i = 0; i < instance->physical_device_count; i++) {
      /* VkPhysicalDevice handles are fine to contain duplicates. Client side always
       * returns unique handles upon the first enumeration call (either physical deivces
       * or groups). The other enumeration call later can return duplicate handles based
       * on this lookup, which is fine since still matching the Vulkan driver.
       */
      if (instance->physical_device_handles[i] == handle)
         return instance->physical_devices[i];
   }
   return NULL;
}

static void
vkr_physical_device_init_id_properties(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;
   physical_dev->id_properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
   VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_props = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
      .pNext = &physical_dev->id_properties,
   };
   VkPhysicalDeviceProperties2 props2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
      .pNext = physical_dev->EXT_external_memory_host ? (void *)&host_props
                                                      : &physical_dev->id_properties,
   };
   vk->GetPhysicalDeviceProperties2(handle, &props2);
   if (host_props.minImportedHostPointerAlignment > 4096)
      vkr_log("the driver imports host memory with an alignment of %" PRIu64
              " bytes, but the pool has 4096: allocations will fail",
              (uint64_t)host_props.minImportedHostPointerAlignment);

   /* FNV-1a over the UUIDs that decide whether opaque handles are compatible */
   uint64_t hash = 0xcbf29ce484222325;
   for (int i = 0; i < VK_UUID_SIZE; i++)
      hash = (hash ^ physical_dev->id_properties.driverUUID[i]) * 0x100000001b3;
   for (int i = 0; i < VK_UUID_SIZE; i++)
      hash = (hash ^ physical_dev->id_properties.deviceUUID[i]) * 0x100000001b3;
   /* Chromium stores both halves as signed 32 bit numbers and crashes on larger ones */
   physical_dev->private_modifier =
      (0x70ull << 56 | (hash >> 16) << 8 | 1) & ~(1ull << 31);
}

static void
vkr_physical_device_init_memory_properties(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;
   VkPhysicalDeviceMemoryProperties *props = &physical_dev->memory_properties;
   vk->GetPhysicalDeviceMemoryProperties(handle, props);

   /* HOST_VISIBLE memory is imported from the pool (see vkr_device_memory.c), which is
    * system memory. If the GPU has types for system memory that are not DEVICE_LOCAL, its
    * DEVICE_LOCAL types are in its own memory and cannot import the pool. So the guest
    * must not see those as HOST_VISIBLE.
    */
   const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
   bool system_types = false;
   for (uint32_t i = 0; i < props->memoryTypeCount; i++) {
      const VkMemoryPropertyFlags flags = props->memoryTypes[i].propertyFlags;
      system_types |= (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) &&
                      !(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   }
   for (uint32_t i = 0; system_types && i < props->memoryTypeCount; i++) {
      if (props->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
         props->memoryTypes[i].propertyFlags &= ~host;
   }
}

static bool
vkr_physical_device_has_extension(const VkExtensionProperties *exts,
                                  uint32_t count,
                                  const char *name)
{
   for (uint32_t i = 0; i < count; i++) {
      if (!strcmp(exts[i].extensionName, name))
         return true;
   }

   return false;
}

static bool
vkr_physical_device_append_extension(VkExtensionProperties *exts,
                                     uint32_t capacity,
                                     uint32_t *count,
                                     const char *name)
{
   if (*count >= capacity)
      return false;

   snprintf(exts[*count].extensionName, sizeof(exts[*count].extensionName), "%s", name);
   exts[*count].specVersion = vkr_extension_get_spec_version(name);
   (*count)++;
   return true;
}

static void
vkr_physical_device_init_extensions(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;

   VkExtensionProperties *exts;
   uint32_t count;
   VkResult result = vk->EnumerateDeviceExtensionProperties(handle, NULL, &count, NULL);
   if (result != VK_SUCCESS)
      return;

   /* 4 slots for existing Win32 external fd shims, +3 for dma-buf, modifier, foreign */
   const uint32_t extra_guest_exts = 7;
   exts = calloc(count + extra_guest_exts, sizeof(*exts));
   if (!exts)
      return;

   result = vk->EnumerateDeviceExtensionProperties(handle, NULL, &count, exts);
   if (result != VK_SUCCESS) {
      free(exts);
      return;
   }

   uint32_t advertised_count = 0;
   bool saw_host_swapchain = false;
   for (uint32_t i = 0; i < count; i++) {
      VkExtensionProperties *props = &exts[i];

      if (!strcmp(props->extensionName, "VK_KHR_swapchain"))
         saw_host_swapchain = true;

      if (!strcmp(props->extensionName, "VK_KHR_external_memory_fd"))
         physical_dev->KHR_external_memory_fd = true;
      else if (!strcmp(props->extensionName, "VK_EXT_external_memory_dma_buf"))
         physical_dev->EXT_external_memory_dma_buf = true;
      else if (!strcmp(props->extensionName, "VK_KHR_external_fence_fd"))
         physical_dev->KHR_external_fence_fd = true;
      else if (!strcmp(props->extensionName, "VK_KHR_external_semaphore_fd"))
         physical_dev->KHR_external_semaphore_fd = true;
#ifdef _WIN32
      else if (!strcmp(props->extensionName, "VK_EXT_external_memory_host"))
         physical_dev->EXT_external_memory_host = true;
      else if (!strcmp(props->extensionName, "VK_KHR_external_memory_win32"))
         physical_dev->host_external_memory_win32 = true;
      else if (!strcmp(props->extensionName, "VK_KHR_external_fence_win32"))
         physical_dev->host_external_fence_win32 = true;
      else if (!strcmp(props->extensionName, "VK_KHR_external_semaphore_win32"))
         physical_dev->host_external_semaphore_win32 = true;
#endif

      const uint32_t spec_ver = vkr_extension_get_spec_version(props->extensionName);
      if (spec_ver) {
         if (props->specVersion > spec_ver)
            props->specVersion = spec_ver;
         exts[advertised_count++] = exts[i];
      }
   }

#ifdef _WIN32
   if (physical_dev->host_external_memory_win32)
      physical_dev->KHR_external_memory_fd = true;
   if (physical_dev->host_external_fence_win32)
      physical_dev->KHR_external_fence_fd = true;
   if (physical_dev->host_external_semaphore_win32)
      physical_dev->KHR_external_semaphore_fd = true;

   if (physical_dev->host_external_memory_win32 &&
       !vkr_physical_device_has_extension(exts, advertised_count,
                                          "VK_KHR_external_memory_fd")) {
      if (!vkr_physical_device_append_extension(exts, count + extra_guest_exts,
                                                &advertised_count,
                                                "VK_KHR_external_memory_fd")) {
         free(exts);
         return;
      }
   }

   if (physical_dev->host_external_fence_win32 &&
       !vkr_physical_device_has_extension(exts, advertised_count,
                                          "VK_KHR_external_fence_fd")) {
      if (!vkr_physical_device_append_extension(exts, count + extra_guest_exts,
                                                &advertised_count,
                                                "VK_KHR_external_fence_fd")) {
         free(exts);
         return;
      }
   }

   if (physical_dev->host_external_semaphore_win32 &&
       !vkr_physical_device_has_extension(exts, advertised_count,
                                          "VK_KHR_external_semaphore_fd")) {
      if (!vkr_physical_device_append_extension(exts, count + extra_guest_exts,
                                                &advertised_count,
                                                "VK_KHR_external_semaphore_fd")) {
         free(exts);
         return;
      }
   }

   /* The Windows driver knows nothing about dma-buf and format modifiers, vkr translates
    * them (see vkr_image.c and vkr_device_memory.c).
    */
   if (!physical_dev->host_external_memory_win32 ||
       !physical_dev->EXT_external_memory_host) {
      vkr_log("the driver lacks VK_KHR_external_memory_win32 or "
              "VK_EXT_external_memory_host, wulkan needs both");
      physical_dev->extensions = exts;
      return;
   }
   static const char *const synthesized[] = {
      "VK_EXT_external_memory_dma_buf",
      "VK_EXT_image_drm_format_modifier",
      "VK_EXT_queue_family_foreign",
   };
   bool *const flags[] = {
      &physical_dev->EXT_external_memory_dma_buf_synthesized,
      &physical_dev->EXT_image_drm_format_modifier_synthesized,
      &physical_dev->EXT_queue_family_foreign_synthesized,
   };
   for (uint32_t i = 0; i < ARRAY_SIZE(synthesized); i++) {
      if (vkr_physical_device_has_extension(exts, advertised_count, synthesized[i]))
         continue;
      *flags[i] = vkr_physical_device_append_extension(
         exts, count + extra_guest_exts, &advertised_count, synthesized[i]);
   }
   physical_dev->EXT_external_memory_dma_buf = true;
#endif

   if (saw_host_swapchain &&
       !vkr_physical_device_has_extension(exts, advertised_count, "VK_KHR_swapchain")) {
      if (!vkr_physical_device_append_extension(exts, count + extra_guest_exts,
                                                &advertised_count,
                                                "VK_KHR_swapchain")) {
         free(exts);
         return;
      }
   }

   if (physical_dev->KHR_external_fence_fd) {
      const VkPhysicalDeviceExternalFenceInfo fence_info = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO,
#ifdef _WIN32
         .handleType = physical_dev->host_external_fence_win32
                          ? VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_WIN32_BIT
                          : VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
#else
         .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
#endif
      };
      VkExternalFenceProperties fence_props = {
         .sType = VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES,
      };
      vk->GetPhysicalDeviceExternalFenceProperties(handle, &fence_info, &fence_props);

      if (!(fence_props.externalFenceFeatures & VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT))
         physical_dev->KHR_external_fence_fd = false;
   }

   physical_dev->extensions = realloc(exts, sizeof(*exts) * advertised_count);
   physical_dev->extension_count = advertised_count;
}

static void
vkr_physical_device_init_properties(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;
   vk->GetPhysicalDeviceProperties(handle, &physical_dev->properties);

   VkPhysicalDeviceProperties *props = &physical_dev->properties;
   props->apiVersion = vkr_api_version_cap_minor(props->apiVersion, VKR_MAX_API_VERSION);
}

static inline void
vkr_physical_device_init_proc_table(struct vkr_physical_device *physical_dev,
                                    struct vkr_instance *instance)
{
   vn_util_init_physical_device_proc_table(
      instance->base.handle.instance, instance->get_proc_addr, &physical_dev->proc_table);
}

static void
vkr_physical_device_init_queue_family_properties(struct vkr_physical_device *physical_dev)
{
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   VkPhysicalDevice handle = physical_dev->base.handle.physical_device;

   VkQueueFamilyProperties *props;
   uint32_t count;
   vk->GetPhysicalDeviceQueueFamilyProperties(handle, &count, NULL);

   props = malloc(sizeof(*props) * count);
   if (!props)
      return;

   vk->GetPhysicalDeviceQueueFamilyProperties(handle, &count, props);

   physical_dev->queue_family_property_count = count;
   physical_dev->queue_family_properties = props;
}

static void
vkr_dispatch_vkEnumeratePhysicalDevices(struct vn_dispatch_context *dispatch,
                                        struct vn_command_vkEnumeratePhysicalDevices *args)
{
   struct vkr_context *ctx = dispatch->data;

   struct vkr_instance *instance = vkr_instance_from_handle(args->instance);
   if (instance != ctx->instance) {
      vkr_context_set_fatal(ctx);
      return;
   }

   args->ret = vkr_instance_enumerate_physical_devices(instance);
   if (args->ret != VK_SUCCESS)
      return;

   uint32_t count = instance->physical_device_count;
   if (!args->pPhysicalDevices) {
      *args->pPhysicalDeviceCount = count;
      args->ret = VK_SUCCESS;
      return;
   }

   if (count > *args->pPhysicalDeviceCount) {
      count = *args->pPhysicalDeviceCount;
      args->ret = VK_INCOMPLETE;
   } else {
      *args->pPhysicalDeviceCount = count;
      args->ret = VK_SUCCESS;
   }

   uint32_t i;
   for (i = 0; i < count; i++) {
      struct vkr_physical_device *physical_dev = instance->physical_devices[i];
      const vkr_object_id id = vkr_cs_handle_load_id(
         (const void **)&args->pPhysicalDevices[i], VK_OBJECT_TYPE_PHYSICAL_DEVICE);

      if (physical_dev) {
         if (physical_dev->base.id != id) {
            vkr_context_set_fatal(ctx);
            break;
         }
         continue;
      }

      if (!vkr_context_validate_object_id(ctx, id))
         break;

      physical_dev =
         vkr_object_alloc(sizeof(*physical_dev), VK_OBJECT_TYPE_PHYSICAL_DEVICE, id);
      if (!physical_dev) {
         args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
         break;
      }

      physical_dev->base.handle.physical_device = instance->physical_device_handles[i];

      vkr_physical_device_init_proc_table(physical_dev, instance);
      vkr_physical_device_init_properties(physical_dev);
      physical_dev->api_version =
         MIN2(physical_dev->properties.apiVersion, instance->api_version);
      vkr_physical_device_init_extensions(physical_dev);
      vkr_physical_device_init_memory_properties(physical_dev);
      vkr_physical_device_init_id_properties(physical_dev);
      vkr_physical_device_init_queue_family_properties(physical_dev);

      list_inithead(&physical_dev->devices);

      instance->physical_devices[i] = physical_dev;

      vkr_context_add_object(ctx, &physical_dev->base);
   }
   /* remove all physical devices on errors */
   if (i < count) {
      for (i = 0; i < instance->physical_device_count; i++) {
         struct vkr_physical_device *physical_dev = instance->physical_devices[i];
         if (!physical_dev)
            break;
         free(physical_dev->extensions);
         free(physical_dev->queue_family_properties);
         vkr_context_remove_object(ctx, &physical_dev->base);
         instance->physical_devices[i] = NULL;
      }
   }
}

static void
vkr_dispatch_vkEnumeratePhysicalDeviceGroups(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkEnumeratePhysicalDeviceGroups *args)
{
   struct vkr_context *ctx = dispatch->data;

   struct vkr_instance *instance = vkr_instance_from_handle(args->instance);
   if (instance != ctx->instance) {
      vkr_context_set_fatal(ctx);
      return;
   }

   args->ret = vkr_instance_enumerate_physical_devices(instance);
   if (args->ret != VK_SUCCESS)
      return;

   VkPhysicalDeviceGroupProperties *orig_props = args->pPhysicalDeviceGroupProperties;
   if (orig_props) {
      args->pPhysicalDeviceGroupProperties =
         calloc(*args->pPhysicalDeviceGroupCount, sizeof(*orig_props));
      if (!args->pPhysicalDeviceGroupProperties) {
         args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
         return;
      }

      for (uint32_t i = 0; i < *args->pPhysicalDeviceGroupCount; i++) {
         args->pPhysicalDeviceGroupProperties[i].sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GROUP_PROPERTIES;
      }
   }

   struct vn_instance_proc_table *vk = &instance->proc_table;
   vn_replace_vkEnumeratePhysicalDeviceGroups_args_handle(args);
   args->ret =
      vk->EnumeratePhysicalDeviceGroups(args->instance, args->pPhysicalDeviceGroupCount,
                                        args->pPhysicalDeviceGroupProperties);
   if (args->ret != VK_SUCCESS)
      return;

   if (!orig_props)
      return;

   /* TODO avoid requiring venus driver to call vkEnumeratePhysicalDevices first */
   /* replace VkPhysicalDevice handles by object ids */
   for (uint32_t i = 0; i < *args->pPhysicalDeviceGroupCount; i++) {
      const VkPhysicalDeviceGroupProperties *props =
         &args->pPhysicalDeviceGroupProperties[i];
      VkPhysicalDeviceGroupProperties *out = &orig_props[i];

      out->physicalDeviceCount = props->physicalDeviceCount;
      out->subsetAllocation = props->subsetAllocation;
      for (uint32_t j = 0; j < props->physicalDeviceCount; j++) {
         const struct vkr_physical_device *physical_dev =
            vkr_instance_lookup_physical_device(instance, props->physicalDevices[j]);
         if (!physical_dev) {
            vkr_log("venus driver is required to call vkEnumeratePhysicalDevices first");
            args->ret = VK_ERROR_INITIALIZATION_FAILED;
            if (orig_props)
               free(args->pPhysicalDeviceGroupProperties);
            return;
         }

         vkr_cs_handle_store_id((void **)&out->physicalDevices[j], physical_dev->base.id,
                                VK_OBJECT_TYPE_PHYSICAL_DEVICE);
      }
   }

   free(args->pPhysicalDeviceGroupProperties);
   args->pPhysicalDeviceGroupProperties = orig_props;
}

static void
vkr_dispatch_vkEnumerateDeviceExtensionProperties(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkEnumerateDeviceExtensionProperties *args)
{
   struct vkr_context *ctx = dispatch->data;

   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   if (args->pLayerName) {
      vkr_context_set_fatal(ctx);
      return;
   }

   if (!args->pProperties) {
      *args->pPropertyCount = physical_dev->extension_count;
      args->ret = VK_SUCCESS;
      return;
   }

   uint32_t count = physical_dev->extension_count;
   if (count > *args->pPropertyCount) {
      count = *args->pPropertyCount;
      args->ret = VK_INCOMPLETE;
   } else {
      *args->pPropertyCount = count;
      args->ret = VK_SUCCESS;
   }

   memcpy(args->pProperties, physical_dev->extensions,
          sizeof(*args->pProperties) * count);
}

static void
vkr_dispatch_vkGetPhysicalDeviceFeatures(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceFeatures *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceFeatures_args_handle(args);
   vk->GetPhysicalDeviceFeatures(args->physicalDevice, args->pFeatures);
}

static void
vkr_dispatch_vkGetPhysicalDeviceProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);

   *args->pProperties = physical_dev->properties;
}

static void
vkr_dispatch_vkGetPhysicalDeviceQueueFamilyProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceQueueFamilyProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceQueueFamilyProperties_args_handle(args);
   vk->GetPhysicalDeviceQueueFamilyProperties(args->physicalDevice,
                                              args->pQueueFamilyPropertyCount,
                                              args->pQueueFamilyProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceMemoryProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceMemoryProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   *args->pMemoryProperties = physical_dev->memory_properties;
}

/*
 * No rendering in the 10 bit format with blue first. Scanout textures are
 * D3D12's, which has only the one with red first, and Mesa's EGL lists a config
 * of that only if the other order is missing. Compositors take their formats
 * from those configs, and would stay at 8 bit.
 */
static VkFormatFeatureFlags
vkr_hidden_features(VkFormat format)
{
   return format == VK_FORMAT_A2R10G10B10_UNORM_PACK32
             ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                  VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT
             : 0;
}

static void
vkr_dispatch_vkGetPhysicalDeviceFormatProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceFormatProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceFormatProperties_args_handle(args);
   vk->GetPhysicalDeviceFormatProperties(args->physicalDevice, args->format,
                                         args->pFormatProperties);
   args->pFormatProperties->linearTilingFeatures &= ~vkr_hidden_features(args->format);
   args->pFormatProperties->optimalTilingFeatures &= ~vkr_hidden_features(args->format);
}

static void
vkr_dispatch_vkGetPhysicalDeviceImageFormatProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceImageFormatProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceImageFormatProperties_args_handle(args);
   args->ret = vk->GetPhysicalDeviceImageFormatProperties(
      args->physicalDevice, args->format, args->type, args->tiling, args->usage,
      args->flags, args->pImageFormatProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceSparseImageFormatProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceSparseImageFormatProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceSparseImageFormatProperties_args_handle(args);
   vk->GetPhysicalDeviceSparseImageFormatProperties(
      args->physicalDevice, args->format, args->type, args->samples, args->usage,
      args->tiling, args->pPropertyCount, args->pProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceFeatures2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceFeatures2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceFeatures2_args_handle(args);
   vk->GetPhysicalDeviceFeatures2(args->physicalDevice, args->pFeatures);

#ifdef _WIN32
   /* Intel's Windows driver ignores vkCmdSetDepthClipNegativeOneToOneEXT (seen with
    * 32.0.101.8991). The same flag in the pipeline works. Without
    * this feature Zink uses the pipeline flag.
    */
   VkPhysicalDeviceExtendedDynamicState3FeaturesEXT *eds3 = vkr_find_struct(
      args->pFeatures->pNext,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT);
   if (eds3 && vkr_physical_device_is_intel(physical_dev))
      eds3->extendedDynamicState3DepthClipNegativeOneToOne = VK_FALSE;
#endif
}

static void
vkr_dispatch_vkGetPhysicalDeviceProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceProperties2_args_handle(args);
   vk->GetPhysicalDeviceProperties2(args->physicalDevice, args->pProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceQueueFamilyProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceQueueFamilyProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceQueueFamilyProperties2_args_handle(args);
   vk->GetPhysicalDeviceQueueFamilyProperties2(args->physicalDevice,
                                               args->pQueueFamilyPropertyCount,
                                               args->pQueueFamilyProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceMemoryProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceMemoryProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   if (args->pMemoryProperties->pNext == NULL) {
      /* The client is querying only VkPhysicalDeviceMemoryProperties, which is
       * invariant. Return the cached properties.
       */
      args->pMemoryProperties->memoryProperties = physical_dev->memory_properties;
   } else {
      vn_replace_vkGetPhysicalDeviceMemoryProperties2_args_handle(args);
      vk->GetPhysicalDeviceMemoryProperties2(args->physicalDevice,
                                             args->pMemoryProperties);
      args->pMemoryProperties->memoryProperties = physical_dev->memory_properties;
   }
}

/* The driver was asked about the Win32 or host pointer handle type. Either way the guest
 * can import and export the memory as dma-buf.
 */
static void
vkr_fix_external_memory_properties(VkExternalMemoryProperties *props)
{
   props->externalMemoryFeatures |= VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT |
                                    VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT;
   props->exportFromImportedHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
   props->compatibleHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
}

static bool
vkr_is_modifier_list(const VkBaseOutStructure *s)
{
   return s->sType == VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT ||
          s->sType == VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT;
}

/* The private modifier means optimal tiling, LINEAR means linear tiling, and WK_SCANOUT
 * a D3D12 texture, also with optimal tiling.
 */
static void
vkr_fill_modifier_list(const struct vkr_physical_device *physical_dev,
                       VkFormat format,
                       VkFormatFeatureFlags2 optimal,
                       VkFormatFeatureFlags2 linear,
                       VkBaseOutStructure *s)
{
   const VkFormatFeatureFlags2 scanout =
      optimal & (VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
                 VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                 VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
                 VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT |
                 VK_FORMAT_FEATURE_2_BLIT_SRC_BIT | VK_FORMAT_FEATURE_2_BLIT_DST_BIT |
                 VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT);
   VkDrmFormatModifierProperties2EXT props[3];
   uint32_t count = 0;
   /* only color formats with one plane */
   if (format <= VK_FORMAT_E5B9G9R9_UFLOAT_PACK32) {
      if (optimal)
         props[count++] = (VkDrmFormatModifierProperties2EXT){
            physical_dev->private_modifier, 1, optimal
         };
      if (scanout && vkr_format_can_scanout(format))
         props[count++] = (VkDrmFormatModifierProperties2EXT){
            DRM_FORMAT_MOD_WK_SCANOUT, 1, scanout
         };
      if (linear)
         props[count++] =
            (VkDrmFormatModifierProperties2EXT){ DRM_FORMAT_MOD_LINEAR, 1, linear };
   }

   if (s->sType == VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT) {
      VkDrmFormatModifierPropertiesList2EXT *list = (void *)s;
      if (list->pDrmFormatModifierProperties) {
         count = MIN2(count, list->drmFormatModifierCount);
         memcpy(list->pDrmFormatModifierProperties, props, count * sizeof(props[0]));
      }
      list->drmFormatModifierCount = count;
   } else {
      VkDrmFormatModifierPropertiesListEXT *list = (void *)s;
      if (list->pDrmFormatModifierProperties) {
         count = MIN2(count, list->drmFormatModifierCount);
         for (uint32_t i = 0; i < count; i++) {
            list->pDrmFormatModifierProperties[i] = (VkDrmFormatModifierPropertiesEXT){
               props[i].drmFormatModifier, 1,
               (VkFormatFeatureFlags)props[i].drmFormatModifierTilingFeatures
            };
         }
      }
      list->drmFormatModifierCount = count;
   }
}

static void
vkr_dispatch_vkGetPhysicalDeviceFormatProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceFormatProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   /* hide the modifier lists from the driver, but keep the order of the chain because
    * the reply encoder depends on it
    */
   struct {
      VkBaseOutStructure *prev, *list;
   } removed[2];
   uint32_t removed_count = 0;
   VkBaseOutStructure *iter = (VkBaseOutStructure *)args->pFormatProperties;
   while (iter->pNext) {
      if (vkr_is_modifier_list(iter->pNext) && removed_count < ARRAY_SIZE(removed)) {
         removed[removed_count].prev = iter;
         removed[removed_count++].list = iter->pNext;
         iter->pNext = iter->pNext->pNext;
      } else {
         iter = iter->pNext;
      }
   }

   vn_replace_vkGetPhysicalDeviceFormatProperties2_args_handle(args);
   vk->GetPhysicalDeviceFormatProperties2(args->physicalDevice, args->format,
                                          args->pFormatProperties);

   VkFormatProperties *props = &args->pFormatProperties->formatProperties;
   VkFormatProperties3 *props3 =
      vkr_find_struct(args->pFormatProperties->pNext, VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3);
   const VkFormatFeatureFlags2 hidden = vkr_hidden_features(args->format);
   props->linearTilingFeatures &= ~hidden;
   props->optimalTilingFeatures &= ~hidden;
   if (props3) {
      props3->linearTilingFeatures &= ~hidden;
      props3->optimalTilingFeatures &= ~hidden;
   }
   while (removed_count--) {
      VkBaseOutStructure *list = removed[removed_count].list;
      list->pNext = removed[removed_count].prev->pNext;
      removed[removed_count].prev->pNext = list;
      vkr_fill_modifier_list(
         physical_dev, args->format,
         props3 ? props3->optimalTilingFeatures : props->optimalTilingFeatures,
         props3 ? props3->linearTilingFeatures : props->linearTilingFeatures, list);
   }
}

static void
vkr_dispatch_vkGetPhysicalDeviceImageFormatProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceImageFormatProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;
   VkPhysicalDeviceImageFormatInfo2 *info =
      (VkPhysicalDeviceImageFormatInfo2 *)args->pImageFormatInfo;

   bool scanout = false;
   VkBaseInStructure *prev = vkr_find_prev_struct(
      info, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT);
   if (prev) {
      const VkPhysicalDeviceImageDrmFormatModifierInfoEXT *mod = (const void *)prev->pNext;
      prev->pNext = prev->pNext->pNext;
      scanout = mod->drmFormatModifier == DRM_FORMAT_MOD_WK_SCANOUT;
      if (info->format > VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 ||
          (scanout ? !vkr_format_can_scanout(info->format) ||
                        (info->usage & VK_IMAGE_USAGE_STORAGE_BIT)
                   : mod->drmFormatModifier != DRM_FORMAT_MOD_LINEAR &&
                        mod->drmFormatModifier != physical_dev->private_modifier)) {
         args->ret = VK_ERROR_FORMAT_NOT_SUPPORTED;
         return;
      }
      info->tiling = mod->drmFormatModifier == DRM_FORMAT_MOD_LINEAR
                        ? VK_IMAGE_TILING_LINEAR
                        : VK_IMAGE_TILING_OPTIMAL;
   }

   VkPhysicalDeviceExternalImageFormatInfo *ext = vkr_find_struct(
      info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
   if (ext && ext->handleType)
      ext->handleType = info->tiling == VK_IMAGE_TILING_LINEAR
                           ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT
                        : scanout ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT
                                  : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;

   vn_replace_vkGetPhysicalDeviceImageFormatProperties2_args_handle(args);
   args->ret = vk->GetPhysicalDeviceImageFormatProperties2(
      args->physicalDevice, args->pImageFormatInfo, args->pImageFormatProperties);

   VkExternalImageFormatProperties *ext_props =
      vkr_find_struct(args->pImageFormatProperties->pNext,
                      VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES);
   if (args->ret == VK_SUCCESS && ext && ext->handleType && ext_props)
      vkr_fix_external_memory_properties(&ext_props->externalMemoryProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceSparseImageFormatProperties2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceSparseImageFormatProperties2 *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceSparseImageFormatProperties2_args_handle(args);
   vk->GetPhysicalDeviceSparseImageFormatProperties2(
      args->physicalDevice, args->pFormatInfo, args->pPropertyCount, args->pProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceExternalBufferProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceExternalBufferProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   ((VkPhysicalDeviceExternalBufferInfo *)args->pExternalBufferInfo)->handleType =
      VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
   vn_replace_vkGetPhysicalDeviceExternalBufferProperties_args_handle(args);
   vk->GetPhysicalDeviceExternalBufferProperties(
      args->physicalDevice, args->pExternalBufferInfo, args->pExternalBufferProperties);
   vkr_fix_external_memory_properties(
      &args->pExternalBufferProperties->externalMemoryProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceExternalSemaphoreProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceExternalSemaphoreProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

#ifdef _WIN32
   if (physical_dev->host_external_semaphore_win32 &&
       args->pExternalSemaphoreInfo->handleType ==
          VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT) {
      const VkPhysicalDeviceExternalSemaphoreInfo host_info = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
         .pNext = args->pExternalSemaphoreInfo->pNext,
         .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
      };
      VkExternalSemaphoreProperties host_props = {
         .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES,
      };

      vn_replace_vkGetPhysicalDeviceExternalSemaphoreProperties_args_handle(args);
      vk->GetPhysicalDeviceExternalSemaphoreProperties(args->physicalDevice,
                                                       &host_info, &host_props);

      *args->pExternalSemaphoreProperties = host_props;
      args->pExternalSemaphoreProperties->exportFromImportedHandleTypes =
         host_props.exportFromImportedHandleTypes
            ? VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT
            : 0;
      args->pExternalSemaphoreProperties->compatibleHandleTypes =
         host_props.compatibleHandleTypes
            ? VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT
            : 0;
      return;
   }
#endif

   vn_replace_vkGetPhysicalDeviceExternalSemaphoreProperties_args_handle(args);
   vk->GetPhysicalDeviceExternalSemaphoreProperties(args->physicalDevice,
                                                    args->pExternalSemaphoreInfo,
                                                    args->pExternalSemaphoreProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceExternalFenceProperties(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetPhysicalDeviceExternalFenceProperties *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

#ifdef _WIN32
   if (physical_dev->host_external_fence_win32 &&
       args->pExternalFenceInfo->handleType == VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT) {
      const VkPhysicalDeviceExternalFenceInfo host_info = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO,
         .pNext = args->pExternalFenceInfo->pNext,
         .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
      };
      VkExternalFenceProperties host_props = {
         .sType = VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES,
      };

      vn_replace_vkGetPhysicalDeviceExternalFenceProperties_args_handle(args);
      vk->GetPhysicalDeviceExternalFenceProperties(args->physicalDevice,
                                                   &host_info, &host_props);

      *args->pExternalFenceProperties = host_props;
      args->pExternalFenceProperties->exportFromImportedHandleTypes =
         host_props.exportFromImportedHandleTypes
            ? VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT
            : 0;
      args->pExternalFenceProperties->compatibleHandleTypes =
         host_props.compatibleHandleTypes
            ? VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT
            : 0;
      return;
   }
#endif

   vn_replace_vkGetPhysicalDeviceExternalFenceProperties_args_handle(args);
   vk->GetPhysicalDeviceExternalFenceProperties(
      args->physicalDevice, args->pExternalFenceInfo, args->pExternalFenceProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR_args_handle(args);
   args->ret = vk->GetPhysicalDeviceCalibrateableTimeDomainsKHR(
      args->physicalDevice, args->pTimeDomainCount, args->pTimeDomains);
}

static void
vkr_dispatch_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR_args_handle(args);
   args->ret = vk->GetPhysicalDeviceCooperativeMatrixPropertiesKHR(
      args->physicalDevice, args->pPropertyCount, args->pProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceFragmentShadingRatesKHR(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceFragmentShadingRatesKHR *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceFragmentShadingRatesKHR_args_handle(args);
   args->ret = vk->GetPhysicalDeviceFragmentShadingRatesKHR(
      args->physicalDevice, args->pFragmentShadingRateCount, args->pFragmentShadingRates);
}

static void
vkr_dispatch_vkGetPhysicalDeviceMultisamplePropertiesEXT(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceMultisamplePropertiesEXT *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceMultisamplePropertiesEXT_args_handle(args);
   vk->GetPhysicalDeviceMultisamplePropertiesEXT(args->physicalDevice, args->samples,
                                                 args->pMultisampleProperties);
}

static void
vkr_dispatch_vkGetPhysicalDeviceDescriptorSizeEXT(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetPhysicalDeviceDescriptorSizeEXT *args)
{
   struct vkr_physical_device *physical_dev =
      vkr_physical_device_from_handle(args->physicalDevice);
   struct vn_physical_device_proc_table *vk = &physical_dev->proc_table;

   vn_replace_vkGetPhysicalDeviceDescriptorSizeEXT_args_handle(args);
   args->ret =
      vk->GetPhysicalDeviceDescriptorSizeEXT(args->physicalDevice, args->descriptorType);
}

void
vkr_context_init_physical_device_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkEnumeratePhysicalDevices =
      vkr_dispatch_vkEnumeratePhysicalDevices;
   dispatch->dispatch_vkEnumeratePhysicalDeviceGroups =
      vkr_dispatch_vkEnumeratePhysicalDeviceGroups;
   dispatch->dispatch_vkEnumerateDeviceExtensionProperties =
      vkr_dispatch_vkEnumerateDeviceExtensionProperties;
   dispatch->dispatch_vkEnumerateDeviceLayerProperties = NULL;

   dispatch->dispatch_vkGetPhysicalDeviceFeatures =
      vkr_dispatch_vkGetPhysicalDeviceFeatures;
   dispatch->dispatch_vkGetPhysicalDeviceProperties =
      vkr_dispatch_vkGetPhysicalDeviceProperties;
   dispatch->dispatch_vkGetPhysicalDeviceQueueFamilyProperties =
      vkr_dispatch_vkGetPhysicalDeviceQueueFamilyProperties;
   dispatch->dispatch_vkGetPhysicalDeviceMemoryProperties =
      vkr_dispatch_vkGetPhysicalDeviceMemoryProperties;
   dispatch->dispatch_vkGetPhysicalDeviceFormatProperties =
      vkr_dispatch_vkGetPhysicalDeviceFormatProperties;
   dispatch->dispatch_vkGetPhysicalDeviceImageFormatProperties =
      vkr_dispatch_vkGetPhysicalDeviceImageFormatProperties;
   dispatch->dispatch_vkGetPhysicalDeviceSparseImageFormatProperties =
      vkr_dispatch_vkGetPhysicalDeviceSparseImageFormatProperties;
   dispatch->dispatch_vkGetPhysicalDeviceFeatures2 =
      vkr_dispatch_vkGetPhysicalDeviceFeatures2;
   dispatch->dispatch_vkGetPhysicalDeviceProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceQueueFamilyProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceQueueFamilyProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceMemoryProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceMemoryProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceFormatProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceFormatProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceImageFormatProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceImageFormatProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceSparseImageFormatProperties2 =
      vkr_dispatch_vkGetPhysicalDeviceSparseImageFormatProperties2;
   dispatch->dispatch_vkGetPhysicalDeviceExternalBufferProperties =
      vkr_dispatch_vkGetPhysicalDeviceExternalBufferProperties;
   dispatch->dispatch_vkGetMemoryFdKHR = NULL;
   dispatch->dispatch_vkGetMemoryFdPropertiesKHR = NULL;
   dispatch->dispatch_vkGetPhysicalDeviceExternalSemaphoreProperties =
      vkr_dispatch_vkGetPhysicalDeviceExternalSemaphoreProperties;
   dispatch->dispatch_vkGetPhysicalDeviceExternalFenceProperties =
      vkr_dispatch_vkGetPhysicalDeviceExternalFenceProperties;
   dispatch->dispatch_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR =
      vkr_dispatch_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR;

   /* VK_KHR_cooperative_matrix */
   dispatch->dispatch_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR =
      vkr_dispatch_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR;

   /* VK_KHR_fragment_shading_rate */
   dispatch->dispatch_vkGetPhysicalDeviceFragmentShadingRatesKHR =
      vkr_dispatch_vkGetPhysicalDeviceFragmentShadingRatesKHR;

   /* VK_EXT_sample_locations */
   dispatch->dispatch_vkGetPhysicalDeviceMultisamplePropertiesEXT =
      vkr_dispatch_vkGetPhysicalDeviceMultisamplePropertiesEXT;

   /* VK_EXT_descriptor_heap */
   dispatch->dispatch_vkGetPhysicalDeviceDescriptorSizeEXT =
      vkr_dispatch_vkGetPhysicalDeviceDescriptorSizeEXT;
}
