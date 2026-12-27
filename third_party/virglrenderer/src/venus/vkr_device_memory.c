/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_device_memory.h"

#include <windows.h>
#include <vulkan/vulkan_win32.h>

#include "venus-protocol/vn_protocol_renderer_transport.h"

#include "util/os_file.h"

#include "vkr_device_memory_gen.h"
#include "vkr_image.h"
#include "vkr_physical_device.h"
#include "wk_d3d12.h"

/*
 * Where memory lives:
 *
 * - HOST_VISIBLE memory is a block of the pool that is imported with
 *   VK_EXT_external_memory_host. The guest maps the same pool.
 * - Other memory is allocated by the driver. If the guest wants to export it, it is
 *   shared between VkDevices as OPAQUE_WIN32 and the guest only holds the resource id.
 * - The memory of a scanout image is a D3D12 texture, which the viewer can open.
 */

static void
vkr_strip_struct(void *chain, VkStructureType type)
{
   VkBaseInStructure *prev = vkr_find_prev_struct(chain, type);
   if (prev)
      prev->pNext = prev->pNext->pNext;
}

/* Returns the memory type to import a D3D12 texture with. */
static uint32_t
vkr_d3d12_memory_type(struct vkr_device *dev, HANDLE handle, uint32_t wanted)
{
   VkMemoryWin32HandlePropertiesKHR props = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR,
   };
   const VkResult ret = dev->GetMemoryWin32HandlePropertiesKHR(
      dev->base.handle.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, handle,
      &props);
   if (ret != VK_SUCCESS || !props.memoryTypeBits || props.memoryTypeBits & 1u << wanted)
      return wanted;
   return ffs(props.memoryTypeBits) - 1;
}

static void
vkr_dispatch_vkAllocateMemory(struct vn_dispatch_context *dispatch,
                              struct vn_command_vkAllocateMemory *args)
{
   TRACE_FUNC();
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vkr_physical_device *physical_dev = dev->physical_device;

   VkMemoryAllocateInfo *alloc_info = (VkMemoryAllocateInfo *)args->pAllocateInfo;
   if (unlikely(alloc_info->memoryTypeIndex >=
                physical_dev->memory_properties.memoryTypeCount)) {
      args->ret = VK_ERROR_UNKNOWN;
      return;
   }
   const uint32_t property_flags =
      physical_dev->memory_properties.memoryTypes[alloc_info->memoryTypeIndex]
         .propertyFlags;
   const bool host_visible = property_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;

   VkExportMemoryAllocateInfo *export_info =
      vkr_find_struct(alloc_info->pNext, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);
   const bool might_export = export_info && export_info->handleTypes;

   struct vkr_resource *res = NULL;
   const VkImportMemoryResourceInfoMESA *res_info = vkr_find_struct(
      alloc_info->pNext, VK_STRUCTURE_TYPE_IMPORT_MEMORY_RESOURCE_INFO_MESA);
   if (res_info) {
      res = vkr_context_get_resource(ctx, res_info->resourceId);
      if (!res) {
         vkr_log("failed to import resource: invalid res_id %u", res_info->resourceId);
         vkr_context_set_fatal(ctx);
         args->ret = VK_ERROR_INVALID_EXTERNAL_HANDLE;
         return;
      }
      vkr_strip_struct(alloc_info, VK_STRUCTURE_TYPE_IMPORT_MEMORY_RESOURCE_INFO_MESA);
   }

   const VkMemoryDedicatedAllocateInfo *dedicated =
      vkr_find_struct(alloc_info->pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
   const struct vkr_image *scanout =
      dedicated && dedicated->image ? vkr_image_from_handle(dedicated->image) : NULL;
   if (scanout && scanout->sharing != VKR_IMAGE_SHARED_SCANOUT)
      scanout = NULL;

   struct wk_block *block = NULL;
   void *texture = NULL;
   HANDLE texture_handle = NULL;
   VkImportMemoryHostPointerInfoEXT ptr_info;
   VkImportMemoryWin32HandleInfoKHR handle_info;
   if (res ? !!res->block : host_visible) {
      block = res ? wk_block_ref(res->block) : wk_pool_alloc(alloc_info->allocationSize);
      if (!block) {
         vkr_log("the pool has no room for %" PRIu64 " bytes of device memory",
                 (uint64_t)alloc_info->allocationSize);
         args->ret = VK_ERROR_OUT_OF_DEVICE_MEMORY;
         return;
      }

      alloc_info->allocationSize = align64(alloc_info->allocationSize, 4096);
      if (!host_visible || alloc_info->allocationSize > block->size) {
         vkr_log("cannot import resource: type %u, size %" PRIu64 " of %" PRIu64,
                 alloc_info->memoryTypeIndex, (uint64_t)alloc_info->allocationSize,
                 block->size);
         wk_block_unref(block);
         args->ret = VK_ERROR_INVALID_EXTERNAL_HANDLE;
         return;
      }

      /* neither is valid together with a host pointer import */
      vkr_strip_struct(alloc_info, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);
      vkr_strip_struct(alloc_info, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
      ptr_info = (VkImportMemoryHostPointerInfoEXT){
         .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
         .pNext = alloc_info->pNext,
         .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
         .pHostPointer = block->ptr,
      };
      alloc_info->pNext = &ptr_info;
   } else if (res) {
      vkr_strip_struct(alloc_info, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);
      /* the spec requires the values of the exported memory */
      alloc_info->allocationSize = res->vulkan_info.allocation_size;
      alloc_info->memoryTypeIndex = res->vulkan_info.memory_type_index;
      handle_info = (VkImportMemoryWin32HandleInfoKHR){
         .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
         .pNext = alloc_info->pNext,
         .handleType = res->vulkan_info.d3d12
                          ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT
                          : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
         /* the driver does not take ownership */
         .handle = os_get_win32_handle_from_fd(res->u.fd),
      };
      alloc_info->pNext = &handle_info;
   } else if (might_export && scanout) {
      texture = wk_texture_create(physical_dev->id_properties.deviceLUID, scanout->format,
                                  scanout->width, scanout->height, &texture_handle);
      if (!texture) {
         args->ret = VK_ERROR_OUT_OF_DEVICE_MEMORY;
         return;
      }
      vkr_strip_struct(alloc_info, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);
      alloc_info->memoryTypeIndex =
         vkr_d3d12_memory_type(dev, texture_handle, alloc_info->memoryTypeIndex);
      handle_info = (VkImportMemoryWin32HandleInfoKHR){
         .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
         .pNext = alloc_info->pNext,
         .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT,
         .handle = texture_handle,
      };
      alloc_info->pNext = &handle_info;
   } else if (might_export) {
      export_info->handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
   }

   const uint64_t allocation_size = alloc_info->allocationSize;
   const uint32_t memory_type_index = alloc_info->memoryTypeIndex;
   struct vkr_device_memory *mem = vkr_device_memory_create_and_add(ctx, args);
   if (texture_handle)
      CloseHandle(texture_handle);
   if (!mem) {
      vkr_log("vkAllocateMemory failed (%d): %" PRIu64 " bytes, type %u, %s", args->ret,
              allocation_size, memory_type_index,
              block     ? "pool"
              : res     ? "import"
              : texture ? "texture"
                        : "driver");
      wk_block_unref(block);
      wk_texture_unref(texture);
      return;
   }

   mem->device = dev;
   mem->might_export = might_export;
   mem->property_flags = property_flags;
   mem->block = block;
   mem->texture = texture;
   mem->allocation_size = allocation_size;
   mem->memory_type_index = memory_type_index;
}

static void
vkr_dispatch_vkFreeMemory(struct vn_dispatch_context *dispatch,
                          struct vn_command_vkFreeMemory *args)
{
   TRACE_FUNC();
   struct vkr_device_memory *mem = vkr_device_memory_from_handle(args->memory);
   if (!mem)
      return;

   struct wk_block *block = mem->block;
   void *texture = mem->texture;
   vkr_device_memory_destroy_and_remove(dispatch->data, args);
   wk_block_unref(block);
   wk_texture_unref(texture);
}

static void
vkr_dispatch_vkGetDeviceMemoryCommitment(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetDeviceMemoryCommitment *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetDeviceMemoryCommitment_args_handle(args);
   vk->GetDeviceMemoryCommitment(args->device, args->memory,
                                 args->pCommittedMemoryInBytes);
}

static void
vkr_dispatch_vkGetDeviceMemoryOpaqueCaptureAddress(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetDeviceMemoryOpaqueCaptureAddress *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetDeviceMemoryOpaqueCaptureAddress_args_handle(args);
   args->ret = vk->GetDeviceMemoryOpaqueCaptureAddress(args->device, args->pInfo);
}

static void
vkr_dispatch_vkGetMemoryResourcePropertiesMESA(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetMemoryResourcePropertiesMESA *args)
{
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);

   struct vkr_resource *res = vkr_context_get_resource(ctx, args->resourceId);
   if (!res) {
      vkr_log("failed to query resource props: invalid res_id %u", args->resourceId);
      vkr_context_set_fatal(ctx);
      return;
   }

   vn_replace_vkGetMemoryResourcePropertiesMESA_args_handle(args);
   if (res->block) {
      VkMemoryHostPointerPropertiesEXT props = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
      };
      args->ret = dev->GetMemoryHostPointerPropertiesEXT(
         args->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
         res->block->ptr, &props);
      if (args->ret != VK_SUCCESS)
         return;
      args->pMemoryResourceProperties->memoryTypeBits =
         props.memoryTypeBits & vkr_physical_device_host_visible_types(dev->physical_device);
   } else {
      /* vkGetMemoryWin32HandlePropertiesKHR rejects opaque handles. They must be
       * imported with the memory type they were allocated with.
       */
      args->pMemoryResourceProperties->memoryTypeBits =
         1u << res->vulkan_info.memory_type_index;
      args->ret = VK_SUCCESS;
   }

   VkMemoryResourceAllocationSizePropertiesMESA *alloc_size_props =
      vkr_find_struct(args->pMemoryResourceProperties->pNext,
                      VK_STRUCTURE_TYPE_MEMORY_RESOURCE_ALLOCATION_SIZE_PROPERTIES_MESA);
   if (alloc_size_props)
      alloc_size_props->allocationSize = res->size;
}

void
vkr_context_init_device_memory_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkAllocateMemory = vkr_dispatch_vkAllocateMemory;
   dispatch->dispatch_vkFreeMemory = vkr_dispatch_vkFreeMemory;
   dispatch->dispatch_vkMapMemory = NULL;
   dispatch->dispatch_vkUnmapMemory = NULL;
   dispatch->dispatch_vkFlushMappedMemoryRanges = NULL;
   dispatch->dispatch_vkInvalidateMappedMemoryRanges = NULL;
   dispatch->dispatch_vkGetDeviceMemoryCommitment =
      vkr_dispatch_vkGetDeviceMemoryCommitment;
   dispatch->dispatch_vkGetDeviceMemoryOpaqueCaptureAddress =
      vkr_dispatch_vkGetDeviceMemoryOpaqueCaptureAddress;

   dispatch->dispatch_vkGetMemoryResourcePropertiesMESA =
      vkr_dispatch_vkGetMemoryResourcePropertiesMESA;
}

bool
vkr_device_memory_export_blob(struct vkr_device_memory *mem,
                              uint64_t blob_size,
                              uint32_t blob_flags,
                              uint32_t res_id,
                              struct virgl_context_blob *out_blob)
{
   TRACE_FUNC();

   /* a memory can only be exported once; we don't want two resources to point
    * to the same storage.
    */
   if (mem->exported) {
      vkr_log("mem has been exported");
      return false;
   }

   if (mem->block) {
      if (blob_size > mem->block->size) {
         vkr_log("mem size %" PRIu64 " < blob_size %" PRIu64, mem->block->size, blob_size);
         return false;
      }
      *out_blob = (struct virgl_context_blob){
         .type = VIRGL_RESOURCE_FD_SHM,
         .u.fd = -1,
         .map_info = VIRGL_RENDERER_MAP_CACHE_CACHED,
         .block = wk_block_ref(mem->block),
      };
      mem->exported = true;
      return true;
   }

   if (!mem->might_export || (blob_flags & VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE)) {
      vkr_log("mem is not %s", mem->might_export ? "mappable" : "exportable");
      return false;
   }

   HANDLE handle = NULL;
   if (mem->texture) {
      handle = wk_texture_publish(mem->texture, res_id);
      if (!handle)
         return false;
   }
   const VkMemoryGetWin32HandleInfoKHR info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR,
      .memory = mem->base.handle.device_memory,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
   };
   VkResult ret = handle ? VK_SUCCESS
                         : mem->device->GetMemoryWin32HandleKHR(
                              mem->device->base.handle.device, &info, &handle);
   if (ret != VK_SUCCESS) {
      vkr_log("mem win32 handle export failed (vk ret %d)", ret);
      return false;
   }
   const int fd = os_wrap_win32_handle(handle);
   if (fd < 0) {
      CloseHandle(handle);
      return false;
   }

   *out_blob = (struct virgl_context_blob){
      .type = VIRGL_RESOURCE_FD_OPAQUE,
      .u.fd = fd,
      .map_info = VIRGL_RENDERER_MAP_CACHE_NONE,
      .vulkan_info = {
         .d3d12 = mem->texture != NULL,
         .allocation_size = mem->allocation_size,
         .memory_type_index = mem->memory_type_index,
      },
   };
   mem->exported = true;
   return true;
}
