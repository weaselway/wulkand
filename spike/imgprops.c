// Which external handle types does the Windows driver accept for linear and optimal images?
#include <stdio.h>
#include <windows.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>
int main(void)
{
   HMODULE m = LoadLibraryA("vulkan-1.dll");
   PFN_vkGetInstanceProcAddr gipa = (void *)GetProcAddress(m, "vkGetInstanceProcAddr");
   PFN_vkCreateInstance ci = (void *)gipa(NULL, "vkCreateInstance");
   VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
   VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
   VkInstance inst; ci(&ici, NULL, &inst);
   PFN_vkEnumeratePhysicalDevices epd = (void *)gipa(inst, "vkEnumeratePhysicalDevices");
   PFN_vkGetPhysicalDeviceImageFormatProperties2 q = (void *)gipa(inst, "vkGetPhysicalDeviceImageFormatProperties2");
   PFN_vkGetPhysicalDeviceFormatProperties fp = (void *)gipa(inst, "vkGetPhysicalDeviceFormatProperties");
   uint32_t n = 1; VkPhysicalDevice pd; epd(inst, &n, &pd);
   VkFormat fmts[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT };
   VkImageUsageFlags us[] = { VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0x9f };
   for (int f = 0; f < 4; f++) {
      VkFormatProperties p; fp(pd, fmts[f], &p);
      printf("format %d linear %x optimal %x\n", fmts[f], p.linearTilingFeatures, p.optimalTilingFeatures);
      for (int t = 0; t < 2; t++) for (int u = 0; u < 3; u++) for (int h = 0; h < 3; h++) for (int fl = 0; fl < 2; fl++) {
         VkExternalMemoryHandleTypeFlagBits ht[] = { 0, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
         VkPhysicalDeviceExternalImageFormatInfo e = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, .handleType = ht[h] };
         VkPhysicalDeviceImageFormatInfo2 i = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, h ? &e : NULL, fmts[f], VK_IMAGE_TYPE_2D, t ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL, us[u], fl ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0 };
         VkExternalImageFormatProperties ep = { VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES };
         VkImageFormatProperties2 o = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, h ? &ep : NULL };
         VkResult r = q(pd, &i, &o);
         printf(" %s usage %02x handle %3x mut %d: ret %d feat %x compat %x\n", t ? "LIN" : "OPT", us[u], ht[h], fl, r, ep.externalMemoryProperties.externalMemoryFeatures, ep.externalMemoryProperties.compatibleHandleTypes);
      }
   }
}
