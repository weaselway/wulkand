/* D3D12 textures that Vulkan draws into and the viewer opens by name. */
#ifndef WK_D3D12_H
#define WK_D3D12_H

#include <stdint.h>
#include <windows.h>
#include <vulkan/vulkan.h>

/* Returns a new ID3D12Resource, or NULL, and a handle to import it into Vulkan. */
void *wk_texture_create(const uint8_t luid[VK_LUID_SIZE], VkFormat format, uint32_t width,
                        uint32_t height, HANDLE *handle);
/* Returns a handle that makes the texture known as Local\wulkan-<res_id>, or NULL. */
HANDLE wk_texture_publish(void *texture, uint32_t res_id);
void wk_texture_unref(void *texture); /* NULL is fine */

#endif
