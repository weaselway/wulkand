// Can Vulkan draw into a shared D3D12 texture that a D3D11 device opens by its name?
// d3dimport.exe   (Windows, desktop session)
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <d3d11_1.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define CK(x) do { auto r_ = (x); if (r_) { printf("FAIL line %d %s = %ld (%#lx)\n", __LINE__, #x, (long)r_, (unsigned long)r_); return -1; } } while (0)
static PFN_vkGetInstanceProcAddr gipa;
static PFN_vkGetDeviceProcAddr gdpa;
static VkInstance inst;
static VkPhysicalDevice pdev;
static VkDevice dev;
static VkQueue queue;
static VkCommandPool pool;
static VkPhysicalDeviceMemoryProperties mp;
#define I(n) ((PFN_##n)gipa(inst, #n))
#define D(n) ((PFN_##n)gdpa(dev, #n))

static ID3D12Device *d12;
static ID3D11Device1 *d11;
static ID3D11DeviceContext *ctx;
static const UINT W = 1283, H = 727;

static int pick(uint32_t bits, uint32_t want)
{
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
         return i;
   return -1;
}

static int test(const char *name, VkFormat vf, DXGI_FORMAT df, VkImageUsageFlags usage,
                VkImageCreateFlags flags, D3D12_RESOURCE_FLAGS rf)
{
   printf("%-28s ", name);
   VkPhysicalDeviceExternalImageFormatInfo ef = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO };
   ef.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
   VkPhysicalDeviceImageFormatInfo2 fi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &ef, vf, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, flags };
   VkExternalImageFormatProperties ep = { VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES };
   VkImageFormatProperties2 fp = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &ep };
   VkResult qr = I(vkGetPhysicalDeviceImageFormatProperties2)(pdev, &fi, &fp);
   printf("query %d features %#x ", qr, ep.externalMemoryProperties.externalMemoryFeatures);

   // the texture, as wulkan-host would make it
   D3D12_HEAP_PROPERTIES heap = {};
   heap.Type = D3D12_HEAP_TYPE_DEFAULT;
   D3D12_RESOURCE_DESC desc = {};
   desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
   desc.Width = W;
   desc.Height = H;
   desc.DepthOrArraySize = desc.MipLevels = 1;
   desc.Format = df;
   desc.SampleDesc.Count = 1;
   desc.Flags = rf;
   ID3D12Resource *res;
   CK(d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res)));
   static int serial;
   wchar_t shared_name[64];
   swprintf(shared_name, 64, L"Local\\wulkan-spike-%lu-%d", GetCurrentProcessId(), ++serial);
   HANDLE handle;
   CK(d12->CreateSharedHandle(res, nullptr, GENERIC_ALL, shared_name, &handle));

   VkExternalMemoryImageCreateInfo ei = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT };
   VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ei, flags, VK_IMAGE_TYPE_2D, vf, { W, H, 1 }, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, usage };
   VkImage img;
   CK(D(vkCreateImage)(dev, &ci, nullptr, &img));
   VkMemoryRequirements mr;
   D(vkGetImageMemoryRequirements)(dev, img, &mr);
   VkMemoryWin32HandlePropertiesKHR hp = { VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR };
   VkResult pr = D(vkGetMemoryWin32HandlePropertiesKHR)(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, handle, &hp);
   D3D12_RESOURCE_ALLOCATION_INFO ai12;
#ifdef WIDL_EXPLICIT_AGGREGATE_RETURNS
   d12->GetResourceAllocationInfo(&ai12, 0, 1, &desc);
#else
   ai12 = d12->GetResourceAllocationInfo(0, 1, &desc);
#endif
   printf("types img %#x handle %d:%#x size vk %llu d3d %llu ", mr.memoryTypeBits, pr, hp.memoryTypeBits,
          (unsigned long long)mr.size, (unsigned long long)ai12.SizeInBytes);
   VkMemoryDedicatedAllocateInfo di = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, img };
   VkImportMemoryWin32HandleInfoKHR ii = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &di, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, handle };
   const uint32_t bits = pr || !hp.memoryTypeBits ? mr.memoryTypeBits : mr.memoryTypeBits & hp.memoryTypeBits;
   VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ii, mr.size, (uint32_t)pick(bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
   VkDeviceMemory mem;
   CK(D(vkAllocateMemory)(dev, &ai, nullptr, &mem));
   CK(D(vkBindImageMemory)(dev, img, mem, 0));

   // a pattern, uploaded by Vulkan; then the left half is cleared by a render pass clear
   VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, (VkDeviceSize)W * H * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
   VkBuffer buf;
   CK(D(vkCreateBuffer)(dev, &bi, nullptr, &buf));
   VkMemoryRequirements br;
   D(vkGetBufferMemoryRequirements)(dev, buf, &br);
   VkMemoryAllocateInfo ba = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, br.size, (uint32_t)pick(br.memoryTypeBits, 6) };
   VkDeviceMemory bm;
   uint32_t *p;
   CK(D(vkAllocateMemory)(dev, &ba, nullptr, &bm));
   CK(D(vkBindBufferMemory)(dev, buf, bm, 0));
   CK(D(vkMapMemory)(dev, bm, 0, VK_WHOLE_SIZE, 0, (void **)&p));
   for (uint32_t i = 0; i < W * H; i++)
      p[i] = i * 2654435761u;

   VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
   VkCommandBuffer cb;
   CK(D(vkAllocateCommandBuffers)(dev, &ca, &cb));
   VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
   CK(D(vkBeginCommandBuffer)(cb, &cbi));
   VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
   D(vkCmdPipelineBarrier)(cb, 0x10000, 0x10000, 0, 0, nullptr, 0, nullptr, 1, &b);
   VkBufferImageCopy c = { 0, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, {}, { W, H, 1 } };
   D(vkCmdCopyBufferToImage)(cb, buf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);

   VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, img, VK_IMAGE_VIEW_TYPE_2D, vf, {}, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
   VkImageView view;
   CK(D(vkCreateImageView)(dev, &vi, nullptr, &view));
   b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
   b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
   b.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
   D(vkCmdPipelineBarrier)(cb, 0x10000, 0x10000, 0, 0, nullptr, 0, nullptr, 1, &b);
   VkRenderingAttachmentInfo at = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, nullptr, view, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
   at.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; // compressed clears are what a driver could hide from others
   at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   at.clearValue.color.float32[0] = 1;
   at.clearValue.color.float32[3] = 1;
   VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, { { 0, 0 }, { W / 2, H } }, 1, 0, 1, &at };
   D(vkCmdBeginRendering)(cb, &ri);
   D(vkCmdEndRendering)(cb);
   b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
   b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
   b.srcQueueFamilyIndex = 0;
   b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
   D(vkCmdPipelineBarrier)(cb, 0x10000, 0x10000, 0, 0, nullptr, 0, nullptr, 1, &b);
   CK(D(vkEndCommandBuffer)(cb));
   VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb };
   CK(D(vkQueueSubmit)(queue, 1, &si, VK_NULL_HANDLE));
   CK(D(vkQueueWaitIdle)(queue));

   // the viewer's side
   ID3D11Texture2D *tex, *staging;
   CK(d11->OpenSharedResourceByName(shared_name, DXGI_SHARED_RESOURCE_READ, IID_PPV_ARGS(&tex)));
   ID3D11ShaderResourceView *srv;
   CK(d11->CreateShaderResourceView(tex, nullptr, &srv));
   D3D11_TEXTURE2D_DESC td;
   tex->GetDesc(&td);
   td.Usage = D3D11_USAGE_STAGING;
   td.BindFlags = td.MiscFlags = 0;
   td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   CK(d11->CreateTexture2D(&td, nullptr, &staging));
   ctx->CopyResource(staging, tex);
   D3D11_MAPPED_SUBRESOURCE map;
   CK(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map));
   const uint32_t red = df == DXGI_FORMAT_R10G10B10A2_UNORM ? 0xc00003ffu : 0xffff0000u;
   uint32_t bad_copy = 0, bad_clear = 0;
   for (uint32_t y = 0; y < H; y++)
      for (uint32_t x = 0; x < W; x++) {
         const uint32_t v = ((uint32_t *)((char *)map.pData + y * map.RowPitch))[x];
         if (x < W / 2)
            bad_clear += v != red;
         else
            bad_copy += v != p[y * W + x];
      }
   ctx->Unmap(staging, 0);
   printf("wrong: copy %u clear %u\n", bad_copy, bad_clear);
   return 0;
}

int main()
{
   setvbuf(stdout, nullptr, _IONBF, 0);
   gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(LoadLibraryA("vulkan-1.dll"), "vkGetInstanceProcAddr");
   VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
   app.apiVersion = VK_API_VERSION_1_3;
   VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app };
   CK(((PFN_vkCreateInstance)gipa(nullptr, "vkCreateInstance"))(&ici, nullptr, &inst));
   uint32_t n = 1;
   I(vkEnumeratePhysicalDevices)(inst, &n, &pdev);
   I(vkGetPhysicalDeviceMemoryProperties)(pdev, &mp);
   VkPhysicalDeviceIDProperties id = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
   VkPhysicalDeviceProperties2 pp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id };
   I(vkGetPhysicalDeviceProperties2)(pdev, &pp);
   LUID luid;
   memcpy(&luid, id.deviceLUID, sizeof(luid));
   printf("%s luid valid %d %08lx\n", pp.properties.deviceName, id.deviceLUIDValid, luid.LowPart);
   gdpa = I(vkGetDeviceProcAddr);
   float pr = 1;
   VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &pr };
   const char *ext[] = { "VK_KHR_external_memory_win32" };
   VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
   f13.dynamicRendering = VK_TRUE;
   VkDeviceCreateInfo ci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13, 0, 1, &qi, 0, nullptr, 1, ext };
   CK(I(vkCreateDevice)(pdev, &ci, nullptr, &dev));
   D(vkGetDeviceQueue)(dev, 0, 0, &queue);
   VkCommandPoolCreateInfo pi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
   CK(D(vkCreateCommandPool)(dev, &pi, nullptr, &pool));

   IDXGIFactory4 *factory;
   IDXGIAdapter *adapter;
   CK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
   CK(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)));
   CK(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)));
   ID3D11Device *base;
   CK(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &base, nullptr, &ctx));
   CK(base->QueryInterface(IID_PPV_ARGS(&d11)));

   const D3D12_RESOURCE_FLAGS rt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
   const D3D12_RESOURCE_FLAGS sim = rt | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
   const VkFormat B = VK_FORMAT_B8G8R8A8_UNORM, T = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
   const VkImageCreateFlags M = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
   test("bgra8", B, DXGI_FORMAT_B8G8R8A8_UNORM, 0x17, 0, rt);
   test("bgra8 simultaneous", B, DXGI_FORMAT_B8G8R8A8_UNORM, 0x17, 0, sim);
   test("bgra8 mutable", B, DXGI_FORMAT_B8G8R8A8_UNORM, 0x17, M, rt);
   test("bgra8 mutable input att.", B, DXGI_FORMAT_B8G8R8A8_UNORM, 0x97, M, rt);
   test("bgra8 mutable simult.", B, DXGI_FORMAT_B8G8R8A8_UNORM, 0x97, M, sim);
   test("rgb10a2", T, DXGI_FORMAT_R10G10B10A2_UNORM, 0x17, 0, rt);
   test("rgb10a2 mutable input att.", T, DXGI_FORMAT_R10G10B10A2_UNORM, 0x97, M, rt);
   test("rgb10a2 mutable simult.", T, DXGI_FORMAT_R10G10B10A2_UNORM, 0x97, M, sim);
}
