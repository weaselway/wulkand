// Go/no-go probe. Runs on Windows, in the desktop session.
// probe.exe <section name> <size MiB>
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define CK(x) do { VkResult r_ = (x); if (r_) { printf("FAIL %s:%d %s = %d\n", __func__, __LINE__, #x, r_); fflush(stdout); return -1; } } while (0)
static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
static VkPhysicalDevice pdev;
static VkPhysicalDeviceMemoryProperties mp;
#define I(n) ((PFN_##n)gipa(inst, #n))
struct dev { VkDevice d; VkQueue q; VkCommandPool pool; PFN_vkGetDeviceProcAddr gdpa; };
#define D(v, n) ((PFN_##n)(v)->gdpa((v)->d, #n))

static int mkdev(struct dev *v) {
   v->gdpa = I(vkGetDeviceProcAddr);
   float pr = 1;
   VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &pr};
   const char *ext[] = {"VK_EXT_external_memory_host", "VK_KHR_external_memory_win32"};
   VkDeviceCreateInfo ci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .enabledExtensionCount = 2, .ppEnabledExtensionNames = ext};
   CK(I(vkCreateDevice)(pdev, &ci, 0, &v->d));
   D(v, vkGetDeviceQueue)(v->d, 0, 0, &v->q);
   VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
   CK(D(v, vkCreateCommandPool)(v->d, &pi, 0, &v->pool));
   return 0;
}
static VkCommandBuffer begin(struct dev *v) {
   VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = v->pool, .commandBufferCount = 1};
   VkCommandBuffer cb; D(v, vkAllocateCommandBuffers)(v->d, &ai, &cb);
   VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; D(v, vkBeginCommandBuffer)(cb, &bi);
   return cb;
}
static int submit(struct dev *v, VkCommandBuffer cb) {
   D(v, vkEndCommandBuffer)(cb);
   VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
   CK(D(v, vkQueueSubmit)(v->q, 1, &si, 0)); CK(D(v, vkQueueWaitIdle)(v->q)); return 0;
}
static int pick(uint32_t bits, uint32_t want) {
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
   return -1;
}

static int test_section(struct dev *v, uint8_t *base, uint64_t off, uint64_t size) {
   VkMemoryHostPointerPropertiesEXT hp = {VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
   CK(D(v, vkGetMemoryHostPointerPropertiesEXT)(v->d, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, base + off, &hp));
   printf("section off=%llu size=%llu memoryTypeBits=%#x\n", (unsigned long long)off, (unsigned long long)size, hp.memoryTypeBits);
   for (uint32_t t = 0; t < mp.memoryTypeCount; t++) {
      if (!(hp.memoryTypeBits & (1u << t))) continue;
      VkImportMemoryHostPointerInfoEXT ip = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = base + off};
      VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ip, size, t};
      VkDeviceMemory m; VkResult r = D(v, vkAllocateMemory)(v->d, &ai, 0, &m);
      printf("  type %u flags %#x alloc=%d", t, mp.memoryTypes[t].propertyFlags, r);
      if (r) { printf("\n"); continue; }
      VkExternalMemoryBufferCreateInfo eb = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
      VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &eb, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
      VkBuffer b; CK(D(v, vkCreateBuffer)(v->d, &bi, 0, &b)); CK(D(v, vkBindBufferMemory)(v->d, b, m, 0));
      uint32_t pat = 0xC0DE0000u | t;
      VkCommandBuffer cb = begin(v); D(v, vkCmdFillBuffer)(cb, b, 0, size, pat); if (submit(v, cb)) return -1;
      uint32_t *p = (uint32_t *)(base + off); uint64_t bad = 0;
      for (uint64_t i = 0; i < size / 4; i++) bad += p[i] != pat;
      printf(" gpu-fill mismatches=%llu\n", (unsigned long long)bad);
      D(v, vkDestroyBuffer)(v->d, b, 0); D(v, vkFreeMemory)(v->d, m, 0);
   }
   return 0;
}

struct img { VkImage i; VkDeviceMemory m; VkDeviceSize size; uint32_t type; };
static int mkimg(struct dev *v, struct img *o, VkFormat f, uint32_t w, uint32_t h, VkImageUsageFlags u, VkImageCreateFlags fl, VkImageTiling til, HANDLE imp, struct img *src) {
   VkExternalMemoryImageCreateInfo ei = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
   VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ei, fl, VK_IMAGE_TYPE_2D, f, {w, h, 1}, 1, 1, 1, til, u};
   CK(D(v, vkCreateImage)(v->d, &ci, 0, &o->i));
   VkMemoryRequirements mr; D(v, vkGetImageMemoryRequirements)(v->d, o->i, &mr);
   o->size = mr.size; o->type = imp ? src->type : (uint32_t)pick(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   if (imp && mr.size != src->size) printf("  note: size differs export=%llu import=%llu\n", (unsigned long long)src->size, (unsigned long long)mr.size);
   VkMemoryDedicatedAllocateInfo di = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = o->i};
   VkExportMemoryAllocateInfo xi = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &di, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
   VkImportMemoryWin32HandleInfoKHR ii = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &di, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT, imp};
   VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, imp ? (void *)&ii : (void *)&xi, imp ? src->size : mr.size, o->type};
   CK(D(v, vkAllocateMemory)(v->d, &ai, 0, &o->m)); CK(D(v, vkBindImageMemory)(v->d, o->i, o->m, 0)); return 0;
}
static int mkbuf(struct dev *v, VkBuffer *b, uint32_t **p, uint64_t size) {
   VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = 3};
   CK(D(v, vkCreateBuffer)(v->d, &bi, 0, b)); VkMemoryRequirements mr; D(v, vkGetBufferMemoryRequirements)(v->d, *b, &mr);
   VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, pick(mr.memoryTypeBits, 6)}; VkDeviceMemory m;
   CK(D(v, vkAllocateMemory)(v->d, &ai, 0, &m)); CK(D(v, vkBindBufferMemory)(v->d, *b, m, 0)); CK(D(v, vkMapMemory)(v->d, m, 0, size, 0, (void **)p)); return 0;
}
static void barrier(struct dev *v, VkCommandBuffer cb, VkImage i, VkImageLayout a, VkImageLayout b, uint32_t qs, uint32_t qd) {
   VkImageMemoryBarrier x = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, 0, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, a, b, qs, qd, i, {1, 0, 1, 0, 1}};
   D(v, vkCmdPipelineBarrier)(cb, 0x10000, 0x10000, 0, 0, 0, 0, 0, 1, &x);
}
static int test_share(struct dev *a, struct dev *b, const char *name, VkFormat fa, VkImageUsageFlags ua, VkImageCreateFlags fla, VkFormat fb, VkImageUsageFlags ub, VkImageCreateFlags flb, VkImageTiling til, int dst_layout) {
   uint32_t w = 1283, h = 727; uint64_t sz = (uint64_t)w * h * 4; struct img ia, ib; VkBuffer ba, bb; uint32_t *pa, *pb;
   if (mkimg(a, &ia, fa, w, h, ua, fla, til, 0, 0)) return -1;
   VkMemoryGetWin32HandleInfoKHR gi = {VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR, 0, ia.m, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
   HANDLE hd; CK(D(a, vkGetMemoryWin32HandleKHR)(a->d, &gi, &hd));
   if (mkimg(b, &ib, fb, w, h, ub, flb, til, hd, &ia) || mkbuf(a, &ba, &pa, sz) || mkbuf(b, &bb, &pb, sz)) return -1;
   for (uint32_t i = 0; i < w * h; i++) pa[i] = i * 2654435761u;
   VkBufferImageCopy c = {0, 0, 0, {1, 0, 0, 1}, {0}, {w, h, 1}};
   VkImageLayout share = VK_IMAGE_LAYOUT_GENERAL;
   VkCommandBuffer cb = begin(a);
   barrier(a, cb, ia.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, -1, -1);
   D(a, vkCmdCopyBufferToImage)(cb, ba, ia.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
   barrier(a, cb, ia.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, share, 0, dst_layout ? VK_QUEUE_FAMILY_EXTERNAL : 0);
   if (submit(a, cb)) return -1;
   cb = begin(b);
   barrier(b, cb, ib.i, share, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_layout ? VK_QUEUE_FAMILY_EXTERNAL : 0, 0);
   D(b, vkCmdCopyImageToBuffer)(cb, ib.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bb, 1, &c);
   VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
   D(b, vkCmdPipelineBarrier)(cb, 0x1000, 0x4000, 0, 1, &mb, 0, 0, 0, 0);
   if (submit(b, cb)) return -1;
   uint32_t bad = 0; for (uint32_t i = 0; i < w * h; i++) bad += pa[i] != pb[i];
   printf("share %-34s size=%llu memtype=%u mismatches=%u/%u", name, (unsigned long long)ia.size, ia.type, bad, w * h);
   if (bad) printf("  first in=%08x out=%08x", pa[1], pb[1]);
   printf("\n"); fflush(stdout); return 0;
}

int main(int argc, char **argv) {
   setvbuf(stdout, 0, _IONBF, 0);
   gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(LoadLibraryA("vulkan-1.dll"), "vkGetInstanceProcAddr");
   VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
   VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   CK(((PFN_vkCreateInstance)gipa(0, "vkCreateInstance"))(&ici, 0, &inst));
   uint32_t n = 1; I(vkEnumeratePhysicalDevices)(inst, &n, &pdev);
   VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
   VkPhysicalDeviceProperties2 pp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &hp}; I(vkGetPhysicalDeviceProperties2)(pdev, &pp);
   I(vkGetPhysicalDeviceMemoryProperties)(pdev, &mp);
   printf("device %s api %u.%u minImportedHostPointerAlignment=%llu\n", pp.properties.deviceName, VK_API_VERSION_MAJOR(pp.properties.apiVersion), VK_API_VERSION_MINOR(pp.properties.apiVersion), (unsigned long long)hp.minImportedHostPointerAlignment);
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++) printf("memtype %u flags %#x heap %u\n", i, mp.memoryTypes[i].propertyFlags, mp.memoryTypes[i].heapIndex);
   struct dev a, b; if (mkdev(&a) || mkdev(&b)) return 1;

   if (argc > 2) {
      uint64_t sz = strtoull(argv[2], 0, 0) << 20;
      HANDLE s = OpenFileMappingA(FILE_MAP_ALL_ACCESS, 0, argv[1]);
      printf("OpenFileMapping(%s) = %p err %lu\n", argv[1], s, s ? 0 : GetLastError());
      uint8_t *p = s ? MapViewOfFile(s, FILE_MAP_ALL_ACCESS, 0, 0, 0) : 0;
      if (p) { printf("guest wrote: %.4s .. %.4s\n", p, p + sz - 4);
         test_section(&a, p, 0, sz / 2); test_section(&a, p, sz / 2 + 4096 * 3, 4096 * 5); test_section(&a, p, sz - 4096, 4096);
         memcpy(p, "HOST", 4); }
   }
   VkFormat B = VK_FORMAT_B8G8R8A8_UNORM, R = VK_FORMAT_R8G8B8A8_UNORM, S = VK_FORMAT_B8G8R8A8_SRGB; VkImageCreateFlags M = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
   VkImageTiling O = VK_IMAGE_TILING_OPTIMAL, L = VK_IMAGE_TILING_LINEAR;
   test_share(&a, &b, "optimal same", B, 0x17, 0, B, 0x17, 0, O, 0);
   test_share(&a, &b, "optimal same extfamily", B, 0x17, 0, B, 0x17, 0, O, 1);
   test_share(&a, &b, "optimal usage rt->sampled", B, 0x13, 0, B, 0x5, 0, O, 0);
   test_share(&a, &b, "optimal usage rt->sampled ext", B, 0x13, 0, B, 0x5, 0, O, 1);
   test_share(&a, &b, "optimal +storage -> sampled", B, 0x1b, 0, B, 0x5, 0, O, 0);
   test_share(&a, &b, "optimal mutable -> plain", B, 0x17, M, B, 0x17, 0, O, 0);
   test_share(&a, &b, "optimal B8G8R8A8 -> R8G8B8A8", B, 0x17, 0, R, 0x17, 0, O, 0);
   test_share(&a, &b, "optimal UNORM -> SRGB", B, 0x17, 0, S, 0x17, 0, O, 0);
   test_share(&a, &b, "linear same", B, 0x17, 0, B, 0x17, 0, L, 0);
   test_share(&a, &b, "10bit optimal same", VK_FORMAT_A2B10G10R10_UNORM_PACK32, 0x17, 0, VK_FORMAT_A2B10G10R10_UNORM_PACK32, 0x17, 0, O, 0);
   printf("done\n"); return 0;
}
