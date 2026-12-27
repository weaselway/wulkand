/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_queue.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include "venus-protocol/vn_protocol_renderer_queue.h"

#include "util/os_file.h"

#include "vkr_context.h"
#include "vkr_physical_device.h"
#include "vkr_queue_gen.h"
#include "vkr_win32_shim.h"

#define VKR_QUEUE_MARKER_COUNT 64
#define VKR_QUEUE_MARKER_STRIDE 64 /* one cache line each */

static struct vkr_queue *
vkr_device_get_any_queue(struct vkr_device *dev)
{
   if (list_is_empty(&dev->queues))
      return NULL;

   return LIST_ENTRY(struct vkr_queue, dev->queues.next, base.track_head);
}

static bool
vkr_queue_submit_empty(struct vkr_queue *queue,
                       uint32_t wait_count,
                       const VkSemaphore *wait_semaphores,
                       const VkPipelineStageFlags *wait_stages,
                       uint32_t signal_count,
                       const VkSemaphore *signal_semaphores,
                       bool wait_for_completion)
{
   struct vkr_device *dev = queue->device;
   struct vn_device_proc_table *vk = &dev->proc_table;
   VkFence fence = VK_NULL_HANDLE;

   if (wait_for_completion) {
      const VkFenceCreateInfo fence_info = {
         .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
      };
      if (vk->CreateFence(dev->base.handle.device, &fence_info, NULL, &fence) !=
          VK_SUCCESS)
         return false;
   }

   const VkSubmitInfo submit_info = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .waitSemaphoreCount = wait_count,
      .pWaitSemaphores = wait_semaphores,
      .pWaitDstStageMask = wait_stages,
      .signalSemaphoreCount = signal_count,
      .pSignalSemaphores = signal_semaphores,
   };

   mtx_lock(&queue->vk_mutex);
   VkResult result =
      vk->QueueSubmit(queue->base.handle.queue, 1, &submit_info, fence);
   if (result == VK_SUCCESS && wait_for_completion) {
      result = vk->WaitForFences(dev->base.handle.device, 1, &fence, true, UINT64_MAX);
   }
   mtx_unlock(&queue->vk_mutex);

   if (fence != VK_NULL_HANDLE)
      vk->DestroyFence(dev->base.handle.device, fence, NULL);

   return result == VK_SUCCESS;
}

static void
vkr_queue_fini_markers(struct vkr_queue *queue)
{
   struct vn_device_proc_table *vk = &queue->device->proc_table;
   VkDevice dev = queue->device->base.handle.device;

   for (uint32_t i = 0; queue->markers && i < VKR_QUEUE_MARKER_COUNT; i++)
      vk->DestroyFence(dev, queue->markers[i].fence, NULL);
   vk->DestroyCommandPool(dev, queue->marker_pool, NULL);
   vk->DestroyBuffer(dev, queue->marker_buffer, NULL);
   vk->FreeMemory(dev, queue->marker_memory, NULL);
   free(queue->markers);
   queue->markers = NULL;
}

void
vkr_queue_init_markers(struct vkr_queue *queue)
{
   const struct vkr_physical_device *physical_dev = queue->device->physical_device;
   const VkPhysicalDeviceMemoryProperties *mem_props = &physical_dev->memory_properties;
   const VkMemoryPropertyFlags mem_flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                           VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
   struct vn_device_proc_table *vk = &queue->device->proc_table;
   VkDevice dev = queue->device->base.handle.device;

   if (queue->flags || !(physical_dev->queue_family_properties[queue->family].queueFlags &
                         VK_QUEUE_GRAPHICS_BIT))
      return;

   queue->markers = calloc(VKR_QUEUE_MARKER_COUNT, sizeof(*queue->markers));
   if (!queue->markers)
      return;

   const VkCommandPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .queueFamilyIndex = queue->family,
   };
   const VkBufferCreateInfo buffer_info = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = VKR_QUEUE_MARKER_COUNT * VKR_QUEUE_MARKER_STRIDE,
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
   };
   if (vk->CreateCommandPool(dev, &pool_info, NULL, &queue->marker_pool) != VK_SUCCESS ||
       vk->CreateBuffer(dev, &buffer_info, NULL, &queue->marker_buffer) != VK_SUCCESS)
      goto fail;

   VkMemoryRequirements reqs;
   vk->GetBufferMemoryRequirements(dev, queue->marker_buffer, &reqs);
   uint32_t type = 0;
   while (type < mem_props->memoryTypeCount &&
          (!(reqs.memoryTypeBits & (1u << type)) ||
           (mem_props->memoryTypes[type].propertyFlags & mem_flags) != mem_flags))
      type++;
   if (type == mem_props->memoryTypeCount)
      goto fail;

   const VkMemoryAllocateInfo mem_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = reqs.size,
      .memoryTypeIndex = type,
   };
   const VkCommandBufferAllocateInfo cmd_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = queue->marker_pool,
      .commandBufferCount = VKR_QUEUE_MARKER_COUNT,
   };
   VkCommandBuffer cmds[VKR_QUEUE_MARKER_COUNT];
   char *map;
   if (vk->AllocateMemory(dev, &mem_info, NULL, &queue->marker_memory) != VK_SUCCESS ||
       vk->BindBufferMemory(dev, queue->marker_buffer, queue->marker_memory, 0) !=
          VK_SUCCESS ||
       vk->MapMemory(dev, queue->marker_memory, 0, VK_WHOLE_SIZE, 0, (void **)&map) !=
          VK_SUCCESS ||
       vk->AllocateCommandBuffers(dev, &cmd_info, cmds) != VK_SUCCESS)
      goto fail;

   for (uint32_t i = 0; i < VKR_QUEUE_MARKER_COUNT; i++) {
      struct vkr_queue_marker *marker = &queue->markers[i];
      marker->cmd = cmds[i];
      marker->done = (volatile atomic_uint *)(map + i * VKR_QUEUE_MARKER_STRIDE);

      const VkFenceCreateInfo fence_info = {
         .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
         .flags = VK_FENCE_CREATE_SIGNALED_BIT,
      };
      const VkCommandBufferBeginInfo begin_info = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      };
      if (vk->CreateFence(dev, &fence_info, NULL, &marker->fence) != VK_SUCCESS ||
          vk->BeginCommandBuffer(marker->cmd, &begin_info) != VK_SUCCESS)
         goto fail;

      /* like a fence, make all writes available before the marker is written */
      const VkMemoryBarrier before = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      };
      vk->CmdPipelineBarrier(marker->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &before, 0, NULL, 0, NULL);
      vk->CmdFillBuffer(marker->cmd, queue->marker_buffer, i * VKR_QUEUE_MARKER_STRIDE,
                        sizeof(*marker->done), 1);
      const VkMemoryBarrier after = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
      };
      vk->CmdPipelineBarrier(marker->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &after, 0, NULL, 0, NULL);
      if (vk->EndCommandBuffer(marker->cmd) != VK_SUCCESS)
         goto fail;
   }
   return;

fail:
   vkr_log("no fence markers, waiting for fences instead");
   vkr_queue_fini_markers(queue);
}

/* returns an unused marker, or NULL */
static struct vkr_queue_marker *
vkr_queue_get_marker(struct vkr_queue *queue)
{
   struct vn_device_proc_table *vk = &queue->device->proc_table;
   VkDevice dev = queue->device->base.handle.device;

   if (!queue->markers)
      return NULL;

   struct vkr_queue_marker *marker = &queue->markers[queue->next_marker];
   if (atomic_load(&marker->users) ||
       vk->GetFenceStatus(dev, marker->fence) != VK_SUCCESS ||
       vk->ResetFences(dev, 1, &marker->fence) != VK_SUCCESS)
      return NULL;

   queue->next_marker = (queue->next_marker + 1) % VKR_QUEUE_MARKER_COUNT;
   atomic_store(marker->done, 0);
   return marker;
}

/* An empty submit needs no marker of its own if it only waits for binary semaphores that
 * earlier submits to the same queue signal.
 */
static void
vkr_queue_track_wait(struct vkr_queue *queue, VkSemaphore handle)
{
   struct vkr_semaphore *sem = vkr_semaphore_from_handle(handle);
   if (!sem)
      return;
   if (sem->signal_queue != queue)
      queue->last_marker = NULL;
   sem->signal_queue = NULL;
}

static void
vkr_queue_track_signal(struct vkr_queue *queue, VkSemaphore handle)
{
   struct vkr_semaphore *sem = vkr_semaphore_from_handle(handle);
   if (sem && !sem->timeline)
      sem->signal_queue = queue;
}

static VkResult
vkr_queue_wait_marker(struct vkr_queue *queue,
                      struct vkr_queue_marker *marker,
                      uint64_t timeout)
{
   struct vn_device_proc_table *vk = &queue->device->proc_table;

#ifdef _WIN32
   /* a blocked thread wakes up about 200us late, so only block for longer GPU work */
   LARGE_INTEGER freq, start, now;
   QueryPerformanceFrequency(&freq);
   QueryPerformanceCounter(&start);
   do {
      if (atomic_load_explicit(marker->done, memory_order_acquire))
         return VK_SUCCESS;
      vkr_win32_relax(marker->done, 0);
      QueryPerformanceCounter(&now);
   } while (now.QuadPart - start.QuadPart < freq.QuadPart * 3 / 10000);
#endif

   return vk->WaitForFences(queue->device->base.handle.device, 1, &marker->fence, true,
                            timeout);
}

static struct vkr_queue_sync *
vkr_device_alloc_queue_sync(struct vkr_device *dev,
                            uint32_t fence_flags,
                            uint32_t ring_idx,
                            uint64_t fence_id)
{
   struct vn_device_proc_table *vk = &dev->proc_table;
   struct vkr_queue_sync *sync;

   mtx_lock(&dev->free_sync_mutex);
   if (list_is_empty(&dev->free_syncs)) {
      mtx_unlock(&dev->free_sync_mutex);

      sync = malloc(sizeof(*sync));
      if (!sync)
         return NULL;

      const VkExportFenceCreateInfo export_info = {
         .sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO,
         .handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
      };
      const struct VkFenceCreateInfo create_info = {
         .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
         .pNext = dev->physical_device->KHR_external_fence_fd ? &export_info : NULL,
      };
      VkResult result =
         vk->CreateFence(dev->base.handle.device, &create_info, NULL, &sync->fence);
      if (result != VK_SUCCESS) {
         free(sync);
         vkr_log("failed to create sync fence for fence_id %" PRIu64, fence_id);
         return NULL;
      }
   } else {
      sync = LIST_ENTRY(struct vkr_queue_sync, dev->free_syncs.next, head);
      list_del(&sync->head);
      mtx_unlock(&dev->free_sync_mutex);

      vk->ResetFences(dev->base.handle.device, 1, &sync->fence);
   }

   sync->device_lost = false;
   sync->marker = NULL;
   sync->flags = fence_flags;
   sync->ring_idx = ring_idx;
   sync->fence_id = fence_id;

   return sync;
}

static void
vkr_device_free_queue_sync(struct vkr_device *dev, struct vkr_queue_sync *sync)
{
   mtx_lock(&dev->free_sync_mutex);
   list_addtail(&sync->head, &dev->free_syncs);
   mtx_unlock(&dev->free_sync_mutex);
}

static inline void
vkr_queue_sync_retire(struct vkr_queue *queue, struct vkr_queue_sync *sync)
{
   TRACE_FUNC();
   if (sync->marker)
      atomic_fetch_sub(&sync->marker->users, 1);
   queue->context->retire_fence(queue->context->ctx_id, sync->ring_idx, sync->fence_id);
   vkr_device_free_queue_sync(queue->device, sync);
}

bool
vkr_queue_sync_submit(struct vkr_queue *queue,
                      uint32_t flags,
                      uint32_t ring_idx,
                      uint64_t fence_id)
{
   TRACE_FUNC();
   struct vkr_device *dev = queue->device;
   struct vn_device_proc_table *vk = &dev->proc_table;

   struct vkr_queue_sync *sync =
      vkr_device_alloc_queue_sync(dev, flags, ring_idx, fence_id);
   if (!sync)
      return false;

   mtx_lock(&queue->vk_mutex);
   VkResult result = VK_SUCCESS;
   sync->marker = queue->last_marker;
   if (sync->marker)
      atomic_fetch_add(&sync->marker->users, 1);
   else
      result = vk->QueueSubmit(queue->base.handle.queue, 0, NULL, sync->fence);
   mtx_unlock(&queue->vk_mutex);

   if (result == VK_ERROR_DEVICE_LOST) {
      sync->device_lost = true;
      vkr_log("sync submit hit device lost for fence_id %" PRIu64, fence_id);
   } else if (result != VK_SUCCESS) {
      vkr_device_free_queue_sync(dev, sync);
      vkr_log("sync submit failed (vk ret %d) for fence_id %" PRIu64, result, fence_id);
      return false;
   }

   mtx_lock(&queue->sync_thread.mutex);
   list_addtail(&sync->head, &queue->sync_thread.syncs);
   cnd_signal(&queue->sync_thread.cond);
   mtx_unlock(&queue->sync_thread.mutex);

   return true;
}

static void
vkr_queue_sync_thread_fini(struct vkr_queue *queue)
{
   /* vkDeviceWaitIdle has been called */
   mtx_lock(&queue->sync_thread.mutex);
   queue->sync_thread.join = true;
   cnd_signal(&queue->sync_thread.cond);
   mtx_unlock(&queue->sync_thread.mutex);

   thrd_join(queue->sync_thread.thread, NULL);

   list_for_each_entry_safe (struct vkr_queue_sync, sync, &queue->sync_thread.syncs, head)
      vkr_queue_sync_retire(queue, sync);

   mtx_destroy(&queue->sync_thread.mutex);
   cnd_destroy(&queue->sync_thread.cond);
}

void
vkr_queue_destroy(struct vkr_context *ctx, struct vkr_queue *queue)
{
   vkr_queue_sync_thread_fini(queue);

   list_del(&queue->base.track_head);

   vkr_queue_fini_markers(queue);
   mtx_destroy(&queue->vk_mutex);

   if (queue->ring_idx > 0)
      ctx->sync_queues[queue->ring_idx] = NULL;

   if (queue->base.id)
      vkr_context_remove_object(ctx, &queue->base);
   else
      free(queue);
}

static int
vkr_queue_thread(void *arg)
{
   struct vkr_queue *queue = arg;
   struct vkr_context *ctx = queue->context;
   struct vkr_device *dev = queue->device;
   struct vn_device_proc_table *vk = &dev->proc_table;
   const uint64_t ns_per_sec = 1000000000llu;
   char thread_name[16];

   snprintf(thread_name, ARRAY_SIZE(thread_name), "vkr-queue-%d", ctx->ctx_id);
   u_thread_setname(thread_name);

   mtx_lock(&queue->sync_thread.mutex);
   while (true) {
      while (list_is_empty(&queue->sync_thread.syncs) && !queue->sync_thread.join)
         cnd_wait(&queue->sync_thread.cond, &queue->sync_thread.mutex);

      if (queue->sync_thread.join)
         break;

      struct vkr_queue_sync *sync =
         list_first_entry(&queue->sync_thread.syncs, struct vkr_queue_sync, head);

      mtx_unlock(&queue->sync_thread.mutex);

      VkResult result;
      if (sync->device_lost) {
         result = VK_ERROR_DEVICE_LOST;
      } else if (sync->marker) {
         result = vkr_queue_wait_marker(queue, sync->marker, ns_per_sec * 3);
      } else {
         result = vk->WaitForFences(dev->base.handle.device, 1, &sync->fence, true,
                                    ns_per_sec * 3);
      }

      mtx_lock(&queue->sync_thread.mutex);

      if (result == VK_TIMEOUT)
         continue;

      list_del(&sync->head);

      vkr_queue_sync_retire(queue, sync);
   }
   mtx_unlock(&queue->sync_thread.mutex);

   return 0;
}

static int
vkr_queue_sync_thread_init(struct vkr_queue *queue)
{
   STATIC_ASSERT(thrd_success == 0);

   int ret = mtx_init(&queue->sync_thread.mutex, mtx_plain);
   if (ret != thrd_success)
      return ret;

   ret = cnd_init(&queue->sync_thread.cond);
   if (ret != thrd_success)
      goto fail_cnd_init;

   list_inithead(&queue->sync_thread.syncs);

   ret = thrd_create(&queue->sync_thread.thread, vkr_queue_thread, queue);
   if (ret != thrd_success)
      goto fail_thrd_create;

   return 0;

fail_thrd_create:
   mtx_destroy(&queue->sync_thread.mutex);
fail_cnd_init:
   cnd_destroy(&queue->sync_thread.cond);
   return ret;
}

struct vkr_queue *
vkr_queue_create(struct vkr_context *ctx,
                 struct vkr_device *dev,
                 VkDeviceQueueCreateFlags flags,
                 uint32_t family,
                 uint32_t index,
                 VkQueue handle)
{
   /* id is set to 0 until vkr_queue_assign_object_id */
   struct vkr_queue *queue = vkr_object_alloc(sizeof(*queue), VK_OBJECT_TYPE_QUEUE, 0);
   if (!queue)
      return NULL;

   queue->base.handle.queue = handle;

   queue->context = ctx;
   queue->device = dev;
   queue->flags = flags;
   queue->family = family;
   queue->index = index;

   if (mtx_init(&queue->vk_mutex, mtx_plain)) {
      free(queue);
      return NULL;
   }

   if (vkr_queue_sync_thread_init(queue)) {
      mtx_destroy(&queue->vk_mutex);
      free(queue);
      return NULL;
   }

   list_inithead(&queue->base.track_head);

   return queue;
}

static bool MUST_CHECK
vkr_queue_assign_ring_idx(struct vkr_context *ctx,
                          struct vkr_queue *queue,
                          const VkDeviceQueueTimelineInfoMESA *timeline_info)
{
   if (unlikely(!timeline_info)) {
      vkr_log("missing VkDeviceQueueTimelineInfoMESA");
      return false;
   }

   const uint32_t ring_idx = timeline_info->ringIdx;
   if (unlikely(!ring_idx || ring_idx >= ARRAY_SIZE(ctx->sync_queues))) {
      vkr_log("invalid ring_idx %u", ring_idx);
      return false;
   }

   if (unlikely(ctx->sync_queues[ring_idx])) {
      vkr_log("sync_queue is already bound to ring_idx %u", ring_idx);
      return false;
   }

   queue->ring_idx = ring_idx;
   ctx->sync_queues[ring_idx] = queue;
   return true;
}

static void
vkr_queue_assign_object_id(struct vkr_context *ctx,
                           struct vkr_queue *queue,
                           vkr_object_id id)
{
   if (queue->base.id) {
      if (queue->base.id != id)
         vkr_context_set_fatal(ctx);
      return;
   }
   if (!vkr_context_validate_object_id(ctx, id))
      return;

   queue->base.id = id;

   vkr_context_add_object(ctx, &queue->base);
}

static struct vkr_queue *
vkr_device_lookup_queue(struct vkr_device *dev,
                        VkDeviceQueueCreateFlags flags,
                        uint32_t family,
                        uint32_t index)
{
   list_for_each_entry (struct vkr_queue, queue, &dev->queues, base.track_head) {
      if (queue->flags == flags && queue->family == family && queue->index == index)
         return queue;
   }

   return NULL;
}

static void
vkr_dispatch_vkGetDeviceQueue2(struct vn_dispatch_context *dispatch,
                               struct vn_command_vkGetDeviceQueue2 *args)
{
   struct vkr_context *ctx = dispatch->data;

   struct vkr_device *dev = vkr_device_from_handle(args->device);

   struct vkr_queue *queue = vkr_device_lookup_queue(dev, args->pQueueInfo->flags,
                                                     args->pQueueInfo->queueFamilyIndex,
                                                     args->pQueueInfo->queueIndex);
   if (!queue) {
      vkr_context_set_fatal(ctx);
      return;
   }

   /* Venus driver implementation is required to retrieve device queue only once to avoid
    * overriding vkr_queue object id assignment.
    */
   if (queue->base.id) {
      vkr_log("invalid to reinitialize vkr_queue");
      vkr_context_set_fatal(ctx);
      return;
   }

   const VkDeviceQueueTimelineInfoMESA *timeline_info = vkr_find_struct(
      args->pQueueInfo->pNext, VK_STRUCTURE_TYPE_DEVICE_QUEUE_TIMELINE_INFO_MESA);
   if (!vkr_queue_assign_ring_idx(ctx, queue, timeline_info)) {
      vkr_context_set_fatal(ctx);
      return;
   }

   const vkr_object_id id =
      vkr_cs_handle_load_id((const void **)args->pQueue, VK_OBJECT_TYPE_QUEUE);
   vkr_queue_assign_object_id(ctx, queue, id);
}

static void
vkr_dispatch_vkGetDeviceQueue(struct vn_dispatch_context *dispatch,
                              UNUSED struct vn_command_vkGetDeviceQueue *args)
{
   /* Must use vkGetDeviceQueue2 for proper device queue initialization. */
   struct vkr_context *ctx = dispatch->data;
   vkr_context_set_fatal(ctx);
   return;
}

static void
vkr_dispatch_vkQueueSubmit(UNUSED struct vn_dispatch_context *dispatch,
                           struct vn_command_vkQueueSubmit *args)
{
   TRACE_FUNC();
   struct vkr_queue *queue = vkr_queue_from_handle(args->queue);
   struct vn_device_proc_table *vk = &queue->device->proc_table;

   mtx_lock(&queue->vk_mutex);
   for (uint32_t i = 0; i < args->submitCount; i++) {
      const VkSubmitInfo *submit = &args->pSubmits[i];
      if (submit->commandBufferCount)
         queue->last_marker = NULL;
      for (uint32_t j = 0; j < submit->waitSemaphoreCount; j++)
         vkr_queue_track_wait(queue, submit->pWaitSemaphores[j]);
      for (uint32_t j = 0; j < submit->signalSemaphoreCount; j++)
         vkr_queue_track_signal(queue, submit->pSignalSemaphores[j]);
   }

   vn_replace_vkQueueSubmit_args_handle(args);

   VkSubmitInfo *last =
      args->submitCount ? (VkSubmitInfo *)&args->pSubmits[args->submitCount - 1] : NULL;
   struct vkr_queue_marker *marker = NULL;
   VkCommandBuffer cmds[8];
   if (last && !last->pNext && !args->fence && last->commandBufferCount &&
       last->commandBufferCount < ARRAY_SIZE(cmds))
      marker = vkr_queue_get_marker(queue);
   if (marker) {
      memcpy(cmds, last->pCommandBuffers, last->commandBufferCount * sizeof(*cmds));
      cmds[last->commandBufferCount++] = marker->cmd;
      last->pCommandBuffers = cmds;
   }
   args->ret = vk->QueueSubmit(args->queue, args->submitCount, args->pSubmits,
                               marker ? marker->fence : args->fence);
   if (marker && args->ret == VK_SUCCESS)
      queue->last_marker = marker;
   mtx_unlock(&queue->vk_mutex);
}

static void
vkr_dispatch_vkQueueBindSparse(UNUSED struct vn_dispatch_context *dispatch,
                               struct vn_command_vkQueueBindSparse *args)
{
   TRACE_FUNC();
   struct vkr_queue *queue = vkr_queue_from_handle(args->queue);
   struct vn_device_proc_table *vk = &queue->device->proc_table;

   vn_replace_vkQueueBindSparse_args_handle(args);

   mtx_lock(&queue->vk_mutex);
   queue->last_marker = NULL;
   args->ret =
      vk->QueueBindSparse(args->queue, args->bindInfoCount, args->pBindInfo, args->fence);
   mtx_unlock(&queue->vk_mutex);
}

static void
vkr_dispatch_vkQueueWaitIdle(struct vn_dispatch_context *dispatch,
                             UNUSED struct vn_command_vkQueueWaitIdle *args)
{
   struct vkr_context *ctx = dispatch->data;
   /* no blocking call */
   vkr_context_set_fatal(ctx);
}

static void
vkr_dispatch_vkQueueSubmit2(UNUSED struct vn_dispatch_context *dispatch,
                            struct vn_command_vkQueueSubmit2 *args)
{
   TRACE_FUNC();
   struct vkr_queue *queue = vkr_queue_from_handle(args->queue);
   struct vn_device_proc_table *vk = &queue->device->proc_table;

   mtx_lock(&queue->vk_mutex);
   for (uint32_t i = 0; i < args->submitCount; i++) {
      const VkSubmitInfo2 *submit = &args->pSubmits[i];
      if (submit->commandBufferInfoCount)
         queue->last_marker = NULL;
      for (uint32_t j = 0; j < submit->waitSemaphoreInfoCount; j++)
         vkr_queue_track_wait(queue, submit->pWaitSemaphoreInfos[j].semaphore);
      for (uint32_t j = 0; j < submit->signalSemaphoreInfoCount; j++)
         vkr_queue_track_signal(queue, submit->pSignalSemaphoreInfos[j].semaphore);
   }

   vn_replace_vkQueueSubmit2_args_handle(args);

   args->ret =
      vk->QueueSubmit2(args->queue, args->submitCount, args->pSubmits, args->fence);
   mtx_unlock(&queue->vk_mutex);
}

static void
vkr_dispatch_vkCreateFence(struct vn_dispatch_context *dispatch,
                           struct vn_command_vkCreateFence *args)
{
   vkr_fence_create_and_add(dispatch->data, args);
}

static void
vkr_dispatch_vkDestroyFence(struct vn_dispatch_context *dispatch,
                            struct vn_command_vkDestroyFence *args)
{
   vkr_fence_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkResetFences(UNUSED struct vn_dispatch_context *dispatch,
                           struct vn_command_vkResetFences *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkResetFences_args_handle(args);
   args->ret = vk->ResetFences(args->device, args->fenceCount, args->pFences);
}

static void
vkr_dispatch_vkGetFenceStatus(UNUSED struct vn_dispatch_context *dispatch,
                              struct vn_command_vkGetFenceStatus *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetFenceStatus_args_handle(args);
   args->ret = vk->GetFenceStatus(args->device, args->fence);
}

static void
vkr_dispatch_vkWaitForFences(UNUSED struct vn_dispatch_context *dispatch,
                             struct vn_command_vkWaitForFences *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkWaitForFences_args_handle(args);
   args->ret = vk->WaitForFences(args->device, args->fenceCount, args->pFences,
                                 args->waitAll, args->timeout);
}

static void
vkr_dispatch_vkResetFenceResourceMESA(struct vn_dispatch_context *dispatch,
                                      struct vn_command_vkResetFenceResourceMESA *args)
{
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);

   vn_replace_vkResetFenceResourceMESA_args_handle(args);

#ifdef _WIN32
   /* On Linux this exports a sync_fd then closes it — sync_fd has COPY
    * transference, so the export consumes the fence payload (i.e. resets
    * the fence). On Windows the host export type is OPAQUE_WIN32 which has
    * REFERENCE transference, so the export+close dance does NOT reset the
    * fence and is pure overhead — a vkGetFenceWin32HandleKHR kernel call,
    * an fd-table insert, and a CloseHandle, per WSI present (Mesa's
    * vn_GetFenceFdKHR calls this via vn_async_*). Just call vkResetFences
    * directly: that matches the Linux net effect (fence reset) at a tiny
    * fraction of the cost. */
   struct vn_device_proc_table *vk = &dev->proc_table;
   const VkFence fence = args->fence;
   VkResult result = vk->ResetFences(dev->base.handle.device, 1, &fence);
   if (result != VK_SUCCESS) {
      vkr_context_set_fatal(ctx);
   }
   return;
#else
   int fd = -1;

   const VkFenceGetFdInfoKHR info = {
      .sType = VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR,
      .fence = args->fence,
      .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
   };
   VkResult result =
      vkr_device_get_fence_fd(dev, info.fence, info.handleType, &fd);
   if (result != VK_SUCCESS) {
      vkr_context_set_fatal(ctx);
      return;
   }

   if (fd >= 0)
      os_close_fd(fd);
#endif
}

static void
vkr_dispatch_vkCreateSemaphore(struct vn_dispatch_context *dispatch,
                               struct vn_command_vkCreateSemaphore *args)
{
   const VkSemaphoreTypeCreateInfo *type_info = vkr_find_struct(
      args->pCreateInfo->pNext, VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
   struct vkr_semaphore *sem = vkr_semaphore_create_and_add(dispatch->data, args);
   if (sem)
      sem->timeline = type_info && type_info->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE;
}

static void
vkr_dispatch_vkDestroySemaphore(struct vn_dispatch_context *dispatch,
                                struct vn_command_vkDestroySemaphore *args)
{
   vkr_semaphore_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetSemaphoreCounterValue(UNUSED struct vn_dispatch_context *dispatch,
                                        struct vn_command_vkGetSemaphoreCounterValue *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetSemaphoreCounterValue_args_handle(args);
   args->ret = vk->GetSemaphoreCounterValue(args->device, args->semaphore, args->pValue);
}

static void
vkr_dispatch_vkWaitSemaphores(UNUSED struct vn_dispatch_context *dispatch,
                              struct vn_command_vkWaitSemaphores *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkWaitSemaphores_args_handle(args);
   args->ret = vk->WaitSemaphores(args->device, args->pWaitInfo, args->timeout);
}

static void
vkr_dispatch_vkSignalSemaphore(UNUSED struct vn_dispatch_context *dispatch,
                               struct vn_command_vkSignalSemaphore *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkSignalSemaphore_args_handle(args);
   args->ret = vk->SignalSemaphore(args->device, args->pSignalInfo);
}

static void
vkr_dispatch_vkWaitSemaphoreResourceMESA(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkWaitSemaphoreResourceMESA *args)
{
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);

   vn_replace_vkWaitSemaphoreResourceMESA_args_handle(args);

#ifdef _WIN32
   /* Mesa's vn_GetSemaphoreFdKHR calls this via vn_async_* — fire-and-forget
    * from the guest's perspective. Linux honors that by exporting a sync_fd
    * (non-blocking) and immediately closing it; the GPU consumes the
    * semaphore signal asynchronously. Match that: submit an empty waiter
    * without blocking on completion. The dispatcher must not stall here —
    * with the previous wait_for_completion=true, the entire context's
    * command pipeline blocked for a GPU frame on every WSI present. */
   struct vkr_queue *queue = vkr_device_get_any_queue(dev);
   const VkSemaphore semaphore = args->semaphore;
   const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
   if (!queue || !vkr_queue_submit_empty(queue, 1, &semaphore, &wait_stage, 0, NULL,
                                         false)) {
      vkr_context_set_fatal(ctx);
   }
   return;
#else
   int fd = -1;

   const VkSemaphoreGetFdInfoKHR info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
      .semaphore = args->semaphore,
      .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
   };
   VkResult result =
      vkr_device_get_semaphore_fd(dev, info.semaphore, info.handleType, &fd);
   if (result != VK_SUCCESS) {
      vkr_context_set_fatal(ctx);
      return;
   }

   if (fd >= 0)
      os_close_fd(fd);
#endif
}

static void
vkr_dispatch_vkImportSemaphoreResourceMESA(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkImportSemaphoreResourceMESA *args)
{
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);

   vn_replace_vkImportSemaphoreResourceMESA_args_handle(args);

   const VkImportSemaphoreResourceInfoMESA *res_info = args->pImportSemaphoreResourceInfo;

   /* resourceId 0 is for importing a signaled payload to sync_fd fence */
   assert(!res_info->resourceId);

#ifdef _WIN32
   struct vkr_queue *queue = vkr_device_get_any_queue(dev);
   const VkSemaphore semaphore = res_info->semaphore;
   if (!queue || !vkr_queue_submit_empty(queue, 0, NULL, NULL, 1, &semaphore, false))
      vkr_context_set_fatal(ctx);
#else
   const VkImportSemaphoreFdInfoKHR import_info = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
      .semaphore = res_info->semaphore,
      .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
      .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
      .fd = -1,
   };
   if (vkr_device_import_semaphore_fd(dev, &import_info) != VK_SUCCESS)
      vkr_context_set_fatal(ctx);
#endif
}

static void
vkr_dispatch_vkCreateEvent(struct vn_dispatch_context *dispatch,
                           struct vn_command_vkCreateEvent *args)
{
   vkr_event_create_and_add(dispatch->data, args);
}

static void
vkr_dispatch_vkDestroyEvent(struct vn_dispatch_context *dispatch,
                            struct vn_command_vkDestroyEvent *args)
{
   vkr_event_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetEventStatus(UNUSED struct vn_dispatch_context *dispatch,
                              struct vn_command_vkGetEventStatus *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetEventStatus_args_handle(args);
   args->ret = vk->GetEventStatus(args->device, args->event);
}

static void
vkr_dispatch_vkSetEvent(UNUSED struct vn_dispatch_context *dispatch,
                        struct vn_command_vkSetEvent *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkSetEvent_args_handle(args);
   args->ret = vk->SetEvent(args->device, args->event);
}

static void
vkr_dispatch_vkResetEvent(UNUSED struct vn_dispatch_context *dispatch,
                          struct vn_command_vkResetEvent *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkResetEvent_args_handle(args);
   args->ret = vk->ResetEvent(args->device, args->event);
}

void
vkr_context_init_queue_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkGetDeviceQueue = vkr_dispatch_vkGetDeviceQueue;
   dispatch->dispatch_vkGetDeviceQueue2 = vkr_dispatch_vkGetDeviceQueue2;
   dispatch->dispatch_vkQueueSubmit = vkr_dispatch_vkQueueSubmit;
   dispatch->dispatch_vkQueueBindSparse = vkr_dispatch_vkQueueBindSparse;
   dispatch->dispatch_vkQueueWaitIdle = vkr_dispatch_vkQueueWaitIdle;

   /* VK_KHR_synchronization2 */
   dispatch->dispatch_vkQueueSubmit2 = vkr_dispatch_vkQueueSubmit2;
}

void
vkr_context_init_fence_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateFence = vkr_dispatch_vkCreateFence;
   dispatch->dispatch_vkDestroyFence = vkr_dispatch_vkDestroyFence;
   dispatch->dispatch_vkResetFences = vkr_dispatch_vkResetFences;
   dispatch->dispatch_vkGetFenceStatus = vkr_dispatch_vkGetFenceStatus;
   dispatch->dispatch_vkWaitForFences = vkr_dispatch_vkWaitForFences;

   dispatch->dispatch_vkResetFenceResourceMESA = vkr_dispatch_vkResetFenceResourceMESA;
}

void
vkr_context_init_semaphore_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateSemaphore = vkr_dispatch_vkCreateSemaphore;
   dispatch->dispatch_vkDestroySemaphore = vkr_dispatch_vkDestroySemaphore;
   dispatch->dispatch_vkGetSemaphoreCounterValue =
      vkr_dispatch_vkGetSemaphoreCounterValue;
   dispatch->dispatch_vkWaitSemaphores = vkr_dispatch_vkWaitSemaphores;
   dispatch->dispatch_vkSignalSemaphore = vkr_dispatch_vkSignalSemaphore;

   dispatch->dispatch_vkWaitSemaphoreResourceMESA =
      vkr_dispatch_vkWaitSemaphoreResourceMESA;
   dispatch->dispatch_vkImportSemaphoreResourceMESA =
      vkr_dispatch_vkImportSemaphoreResourceMESA;
}

void
vkr_context_init_event_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateEvent = vkr_dispatch_vkCreateEvent;
   dispatch->dispatch_vkDestroyEvent = vkr_dispatch_vkDestroyEvent;
   dispatch->dispatch_vkGetEventStatus = vkr_dispatch_vkGetEventStatus;
   dispatch->dispatch_vkSetEvent = vkr_dispatch_vkSetEvent;
   dispatch->dispatch_vkResetEvent = vkr_dispatch_vkResetEvent;
}
