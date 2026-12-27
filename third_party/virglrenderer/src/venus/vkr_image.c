/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_image.h"

#include "vkr_image_gen.h"
#include "vkr_device.h"
#include "vkr_physical_device.h"

bool
vkr_image_fix_create_info(const struct vkr_physical_device *physical_dev,
                          const VkImageCreateInfo *create_info,
                          struct vkr_image_shim *out)
{
   VkImageCreateInfo *info = (VkImageCreateInfo *)create_info;
   *out = (struct vkr_image_shim){ .modifier = DRM_FORMAT_MOD_INVALID };

   VkBaseInStructure *prev = (VkBaseInStructure *)info;
   while (prev->pNext) {
      if (prev->pNext->sType ==
          VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT) {
         const VkImageDrmFormatModifierListCreateInfoEXT *list = (const void *)prev->pNext;
         for (uint32_t i = 0; i < list->drmFormatModifierCount; i++) {
            const uint64_t modifier = list->pDrmFormatModifiers[i];
            if (modifier == physical_dev->private_modifier ||
                (modifier == DRM_FORMAT_MOD_WK_SCANOUT &&
                 out->modifier != physical_dev->private_modifier) ||
                (modifier == DRM_FORMAT_MOD_LINEAR &&
                 out->modifier == DRM_FORMAT_MOD_INVALID))
               out->modifier = modifier;
         }
      } else if (prev->pNext->sType ==
                 VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT) {
         const VkImageDrmFormatModifierExplicitCreateInfoEXT *explicit =
            (const void *)prev->pNext;
         out->modifier = explicit->drmFormatModifier;
         if (explicit->drmFormatModifierPlaneCount == 1)
            out->explicit_layout = explicit->pPlaneLayouts;
      } else {
         prev = (VkBaseInStructure *)prev->pNext;
         continue;
      }
      prev->pNext = prev->pNext->pNext;
   }

   const bool scanout = out->modifier == DRM_FORMAT_MOD_WK_SCANOUT;
   if (info->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
      if (out->modifier == DRM_FORMAT_MOD_LINEAR)
         info->tiling = VK_IMAGE_TILING_LINEAR;
      else if (scanout ? vkr_format_can_scanout(info->format)
                       : out->modifier == physical_dev->private_modifier)
         info->tiling = VK_IMAGE_TILING_OPTIMAL;
      else
         return false;
   }

   VkExternalMemoryImageCreateInfo *ext = vkr_find_struct(
      info->pNext, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
   if (ext && ext->handleTypes) {
      const bool linear = info->tiling == VK_IMAGE_TILING_LINEAR;
      out->sharing = linear    ? VKR_IMAGE_SHARED_LINEAR
                     : scanout ? VKR_IMAGE_SHARED_SCANOUT
                               : VKR_IMAGE_SHARED_OPTIMAL;
      ext->handleTypes = linear    ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT
                         : scanout ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT
                                   : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
   }

   return true;
}

/* Shared linear images must use the pool, shared optimal images must not. */
static void
vkr_image_fix_memory_types(struct vkr_device *dev,
                           enum vkr_image_sharing sharing,
                           uint32_t *type_bits)
{
   uint32_t mask = vkr_physical_device_host_visible_types(dev->physical_device);
   if (sharing != VKR_IMAGE_SHARED_LINEAR)
      mask = ~mask;
   if (sharing != VKR_IMAGE_PRIVATE && (*type_bits & mask))
      *type_bits &= mask;
}

static void
vkr_dispatch_vkCreateImage(struct vn_dispatch_context *dispatch,
                           struct vn_command_vkCreateImage *args)
{
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);

   struct vkr_image_shim shim;
   if (!vkr_image_fix_create_info(dev->physical_device, args->pCreateInfo, &shim)) {
      vkr_log("vkCreateImage: no supported format modifier");
      args->ret = VK_ERROR_FORMAT_NOT_SUPPORTED;
      return;
   }

   const VkExtent3D extent = args->pCreateInfo->extent;
   const VkFormat format = args->pCreateInfo->format;
   struct vkr_image *img = vkr_image_create_and_add(ctx, args);
   if (!img)
      return;
   img->sharing = shim.sharing;
   img->modifier = shim.modifier;
   img->format = format;
   img->width = extent.width;
   img->height = extent.height;

   /* Importers pass the layout of the exporter. The driver chooses the layout of linear
    * images on its own, so the only thing to do here is to check that it is the same.
    */
   if (shim.explicit_layout && shim.modifier == DRM_FORMAT_MOD_LINEAR) {
      struct vn_device_proc_table *vk = &dev->proc_table;
      const VkImageSubresource sub = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT };
      VkSubresourceLayout layout;
      vk->GetImageSubresourceLayout(dev->base.handle.device, img->base.handle.image, &sub,
                                    &layout);
      if (layout.offset != shim.explicit_layout->offset ||
          layout.rowPitch != shim.explicit_layout->rowPitch) {
         vkr_log("vkCreateImage: linear layout differs, offset %" PRIu64 "/%" PRIu64
                 " pitch %" PRIu64 "/%" PRIu64,
                 (uint64_t)layout.offset, (uint64_t)shim.explicit_layout->offset,
                 (uint64_t)layout.rowPitch, (uint64_t)shim.explicit_layout->rowPitch);
         vk->DestroyImage(dev->base.handle.device, img->base.handle.image, NULL);
         vkr_device_remove_object(ctx, dev, &img->base);
         args->ret = VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT;
      }
   }
}

static void
vkr_dispatch_vkDestroyImage(struct vn_dispatch_context *dispatch,
                            struct vn_command_vkDestroyImage *args)
{
   vkr_image_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetImageMemoryRequirements(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageMemoryRequirements *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   const enum vkr_image_sharing sharing = vkr_image_from_handle(args->image)->sharing;
   vn_replace_vkGetImageMemoryRequirements_args_handle(args);
   vk->GetImageMemoryRequirements(args->device, args->image, args->pMemoryRequirements);
   vkr_image_fix_memory_types(dev, sharing, &args->pMemoryRequirements->memoryTypeBits);
}

static void
vkr_dispatch_vkGetImageMemoryRequirements2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageMemoryRequirements2 *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   const enum vkr_image_sharing sharing =
      vkr_image_from_handle(args->pInfo->image)->sharing;
   vn_replace_vkGetImageMemoryRequirements2_args_handle(args);
   vk->GetImageMemoryRequirements2(args->device, args->pInfo, args->pMemoryRequirements);
   vkr_image_fix_memory_types(
      dev, sharing, &args->pMemoryRequirements->memoryRequirements.memoryTypeBits);
}

static void
vkr_dispatch_vkGetImageSparseMemoryRequirements(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageSparseMemoryRequirements *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetImageSparseMemoryRequirements_args_handle(args);
   vk->GetImageSparseMemoryRequirements(args->device, args->image,
                                        args->pSparseMemoryRequirementCount,
                                        args->pSparseMemoryRequirements);
}

static void
vkr_dispatch_vkGetImageSparseMemoryRequirements2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageSparseMemoryRequirements2 *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetImageSparseMemoryRequirements2_args_handle(args);
   vk->GetImageSparseMemoryRequirements2(args->device, args->pInfo,
                                         args->pSparseMemoryRequirementCount,
                                         args->pSparseMemoryRequirements);
}

static void
vkr_dispatch_vkBindImageMemory(UNUSED struct vn_dispatch_context *dispatch,
                               struct vn_command_vkBindImageMemory *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkBindImageMemory_args_handle(args);
   args->ret =
      vk->BindImageMemory(args->device, args->image, args->memory, args->memoryOffset);
}

static void
vkr_dispatch_vkBindImageMemory2(UNUSED struct vn_dispatch_context *dispatch,
                                struct vn_command_vkBindImageMemory2 *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkBindImageMemory2_args_handle(args);
   args->ret = vk->BindImageMemory2(args->device, args->bindInfoCount, args->pBindInfos);
}

/* The layout of an optimal image is a formality: nobody can interpret the pixels. The
 * guest needs a plausible pitch because dma-buf protocols carry one.
 */
static bool
vkr_image_has_private_layout(const struct vkr_device *dev, const struct vkr_image *img)
{
   return img->modifier == dev->physical_device->private_modifier ||
          img->modifier == DRM_FORMAT_MOD_WK_SCANOUT;
}

static void
vkr_image_get_private_layout(struct vkr_device *dev,
                             struct vkr_image *img,
                             VkSubresourceLayout *out)
{
   VkMemoryRequirements reqs;
   dev->proc_table.GetImageMemoryRequirements(dev->base.handle.device,
                                              img->base.handle.image, &reqs);
   *out = (VkSubresourceLayout){
      .size = reqs.size,
      .rowPitch = (reqs.size / img->height) & ~(VkDeviceSize)15,
   };
}

static void
vkr_dispatch_vkGetImageSubresourceLayout(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageSubresourceLayout *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;
   struct vkr_image *img = vkr_image_from_handle(args->image);

   VkImageSubresource sub = *args->pSubresource;
   if (vkr_image_has_private_layout(dev, img)) {
      vkr_image_get_private_layout(dev, img, args->pLayout);
      return;
   }
   if (img->modifier == DRM_FORMAT_MOD_LINEAR)
      sub.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
   args->pSubresource = &sub;

   vn_replace_vkGetImageSubresourceLayout_args_handle(args);
   vk->GetImageSubresourceLayout(args->device, args->image, args->pSubresource,
                                 args->pLayout);
}

static void
vkr_dispatch_vkGetImageSubresourceLayout2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageSubresourceLayout2 *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;
   struct vkr_image *img = vkr_image_from_handle(args->image);

   VkImageSubresource2 sub = *args->pSubresource;
   if (vkr_image_has_private_layout(dev, img)) {
      vkr_image_get_private_layout(dev, img, &args->pLayout->subresourceLayout);
      return;
   }
   if (img->modifier == DRM_FORMAT_MOD_LINEAR)
      sub.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
   args->pSubresource = &sub;

   vn_replace_vkGetImageSubresourceLayout2_args_handle(args);
   vk->GetImageSubresourceLayout2(args->device, args->image, args->pSubresource,
                                  args->pLayout);
}

static void
vkr_dispatch_vkGetDeviceImageSubresourceLayout(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetDeviceImageSubresourceLayout *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetDeviceImageSubresourceLayout_args_handle(args);
   vk->GetDeviceImageSubresourceLayout(args->device, args->pInfo, args->pLayout);
}

static void
vkr_dispatch_vkGetImageDrmFormatModifierPropertiesEXT(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageDrmFormatModifierPropertiesEXT *args)
{
   args->pProperties->drmFormatModifier = vkr_image_from_handle(args->image)->modifier;
   args->ret = VK_SUCCESS;
}

static void
vkr_dispatch_vkCreateImageView(struct vn_dispatch_context *dispatch,
                               struct vn_command_vkCreateImageView *args)
{
   vkr_image_view_create_and_add(dispatch->data, args);
}

static void
vkr_dispatch_vkDestroyImageView(struct vn_dispatch_context *dispatch,
                                struct vn_command_vkDestroyImageView *args)
{
   vkr_image_view_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkCreateSampler(struct vn_dispatch_context *dispatch,
                             struct vn_command_vkCreateSampler *args)
{
   vkr_sampler_create_and_add(dispatch->data, args);
}

static void
vkr_dispatch_vkDestroySampler(struct vn_dispatch_context *dispatch,
                              struct vn_command_vkDestroySampler *args)
{
   vkr_sampler_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkCreateSamplerYcbcrConversion(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkCreateSamplerYcbcrConversion *args)
{
   vkr_sampler_ycbcr_conversion_create_and_add(dispatch->data, args);
}

static void
vkr_dispatch_vkDestroySamplerYcbcrConversion(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkDestroySamplerYcbcrConversion *args)
{
   vkr_sampler_ycbcr_conversion_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetDeviceImageMemoryRequirements(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetDeviceImageMemoryRequirements *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   struct vkr_image_shim shim;
   vkr_image_fix_create_info(dev->physical_device, args->pInfo->pCreateInfo, &shim);
   vn_replace_vkGetDeviceImageMemoryRequirements_args_handle(args);
   vk->GetDeviceImageMemoryRequirements(args->device, args->pInfo,
                                        args->pMemoryRequirements);
   vkr_image_fix_memory_types(
      dev, shim.sharing, &args->pMemoryRequirements->memoryRequirements.memoryTypeBits);
}

static void
vkr_dispatch_vkGetDeviceImageSparseMemoryRequirements(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetDeviceImageSparseMemoryRequirements *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetDeviceImageSparseMemoryRequirements_args_handle(args);
   vk->GetDeviceImageSparseMemoryRequirements(args->device, args->pInfo,
                                              args->pSparseMemoryRequirementCount,
                                              args->pSparseMemoryRequirements);
}

void
vkr_context_init_image_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateImage = vkr_dispatch_vkCreateImage;
   dispatch->dispatch_vkDestroyImage = vkr_dispatch_vkDestroyImage;
   dispatch->dispatch_vkGetImageMemoryRequirements =
      vkr_dispatch_vkGetImageMemoryRequirements;
   dispatch->dispatch_vkGetImageMemoryRequirements2 =
      vkr_dispatch_vkGetImageMemoryRequirements2;
   dispatch->dispatch_vkGetImageSparseMemoryRequirements =
      vkr_dispatch_vkGetImageSparseMemoryRequirements;
   dispatch->dispatch_vkGetImageSparseMemoryRequirements2 =
      vkr_dispatch_vkGetImageSparseMemoryRequirements2;
   dispatch->dispatch_vkBindImageMemory = vkr_dispatch_vkBindImageMemory;
   dispatch->dispatch_vkBindImageMemory2 = vkr_dispatch_vkBindImageMemory2;
   dispatch->dispatch_vkGetImageSubresourceLayout =
      vkr_dispatch_vkGetImageSubresourceLayout;
   dispatch->dispatch_vkGetImageSubresourceLayout2 =
      vkr_dispatch_vkGetImageSubresourceLayout2;
   dispatch->dispatch_vkGetDeviceImageSubresourceLayout =
      vkr_dispatch_vkGetDeviceImageSubresourceLayout;

   dispatch->dispatch_vkGetImageDrmFormatModifierPropertiesEXT =
      vkr_dispatch_vkGetImageDrmFormatModifierPropertiesEXT;
   dispatch->dispatch_vkGetDeviceImageMemoryRequirements =
      vkr_dispatch_vkGetDeviceImageMemoryRequirements;
   dispatch->dispatch_vkGetDeviceImageSparseMemoryRequirements =
      vkr_dispatch_vkGetDeviceImageSparseMemoryRequirements;
}

void
vkr_context_init_image_view_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateImageView = vkr_dispatch_vkCreateImageView;
   dispatch->dispatch_vkDestroyImageView = vkr_dispatch_vkDestroyImageView;
}

void
vkr_context_init_sampler_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateSampler = vkr_dispatch_vkCreateSampler;
   dispatch->dispatch_vkDestroySampler = vkr_dispatch_vkDestroySampler;
}

void
vkr_context_init_sampler_ycbcr_conversion_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateSamplerYcbcrConversion =
      vkr_dispatch_vkCreateSamplerYcbcrConversion;
   dispatch->dispatch_vkDestroySamplerYcbcrConversion =
      vkr_dispatch_vkDestroySamplerYcbcrConversion;
}
