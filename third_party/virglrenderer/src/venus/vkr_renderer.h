/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef VKR_RENDERER_H
#define VKR_RENDERER_H

#include "config.h"

#include <stddef.h>
#include <stdint.h>

#include "virgl_resource.h"
#include "virglrenderer.h"

#define VKR_RENDERER_THREAD_SYNC (1u << 0)
#define VKR_RENDERER_ASYNC_FENCE_CB (1u << 1)

typedef void (*vkr_renderer_retire_fence_callback_type)(uint32_t ctx_id,
                                                        uint32_t ring_idx,
                                                        uint64_t fence_id);

struct vkr_renderer_callbacks {
   virgl_log_callback_type debug_logger;
   vkr_renderer_retire_fence_callback_type retire_fence;
};

size_t
vkr_get_capset(void *capset, uint32_t flags);

bool
vkr_renderer_init(uint32_t flags, const struct vkr_renderer_callbacks *cbs);

#endif /* VKR_RENDERER_H */
