#define COBJMACROS
#include "wk_d3d12.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdio.h>

static HRESULT
create_device(LUID luid, ID3D12Device **device)
{
   IDXGIFactory4 *factory;
   HRESULT hr = CreateDXGIFactory2(0, &IID_IDXGIFactory4, (void **)&factory);
   if (FAILED(hr))
      return hr;
   IDXGIAdapter *adapter;
   hr = IDXGIFactory4_EnumAdapterByLuid(factory, luid, &IID_IDXGIAdapter, (void **)&adapter);
   IDXGIFactory4_Release(factory);
   if (FAILED(hr))
      return hr;
   hr = D3D12CreateDevice((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device,
                          (void **)device);
   IDXGIAdapter_Release(adapter);
   return hr;
}

/* Returns a reference. One device per adapter is kept until the process ends or the GPU is
 * reset. After a reset D3D12 makes no new device while anything of the old one is left, so
 * this also needs the guest to free its old textures.
 */
static ID3D12Device *
get_device(LUID luid)
{
   static SRWLOCK lock = SRWLOCK_INIT;
   static struct {
      LUID luid;
      ID3D12Device *device;
   } cache[8];
   ID3D12Device *device = NULL;

   AcquireSRWLockExclusive(&lock);
   for (int i = 0; i < 8; i++) {
      if (cache[i].device && FAILED(ID3D12Device_GetDeviceRemovedReason(cache[i].device))) {
         ID3D12Device_Release(cache[i].device);
         cache[i].device = NULL;
      }
   }
   for (int i = 0; i < 8 && !device; i++) {
      if (!cache[i].device) {
         const HRESULT hr = create_device(luid, &cache[i].device);
         if (FAILED(hr)) {
            cache[i].device = NULL;
            fprintf(stderr, "cannot create a D3D12 device: %#lx\n", (unsigned long)hr);
            break;
         }
         cache[i].luid = luid;
      }
      if (!memcmp(&cache[i].luid, &luid, sizeof(luid)))
         device = cache[i].device;
   }
   if (device)
      ID3D12Device_AddRef(device);
   ReleaseSRWLockExclusive(&lock);
   return device;
}

void *
wk_texture_create(const uint8_t luid_bytes[VK_LUID_SIZE], VkFormat format, uint32_t width,
                  uint32_t height, HANDLE *handle)
{
   LUID luid;
   memcpy(&luid, luid_bytes, sizeof(luid));
   ID3D12Device *device = get_device(luid);
   if (!device)
      return NULL;

   const D3D12_HEAP_PROPERTIES heap = { .Type = D3D12_HEAP_TYPE_DEFAULT };
   const D3D12_RESOURCE_DESC desc = {
      .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
      .Width = width,
      .Height = height,
      .DepthOrArraySize = 1,
      .MipLevels = 1,
      .Format = format == VK_FORMAT_B8G8R8A8_UNORM ? DXGI_FORMAT_B8G8R8A8_UNORM
                                                   : DXGI_FORMAT_R10G10B10A2_UNORM,
      .SampleDesc.Count = 1,
      /* the viewer may still read a frame while a compositor samples it */
      .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
               D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
   };
   ID3D12Resource *texture;
   HRESULT hr = ID3D12Device_CreateCommittedResource(
      device, &heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, NULL,
      &IID_ID3D12Resource, (void **)&texture);
   if (FAILED(hr)) {
      fprintf(stderr, "cannot create a %ux%u texture: %#lx\n", width, height,
              (unsigned long)hr);
      ID3D12Device_Release(device);
      return NULL;
   }
   hr = ID3D12Device_CreateSharedHandle(device, (ID3D12DeviceChild *)texture, NULL,
                                        GENERIC_ALL, NULL, handle);
   ID3D12Device_Release(device);
   if (FAILED(hr)) {
      fprintf(stderr, "cannot share a texture: %#lx\n", (unsigned long)hr);
      ID3D12Resource_Release(texture);
      return NULL;
   }
   return texture;
}

HANDLE
wk_texture_publish(void *texture, uint32_t res_id)
{
   ID3D12Device *device;
   if (FAILED(ID3D12Resource_GetDevice((ID3D12Resource *)texture, &IID_ID3D12Device,
                                       (void **)&device)))
      return NULL;
   wchar_t name[64];
   swprintf(name, 64, L"Local\\wulkan-%u", res_id);
   HANDLE handle = NULL;
   const HRESULT hr = ID3D12Device_CreateSharedHandle(
      device, (ID3D12DeviceChild *)texture, NULL, GENERIC_ALL, name, &handle);
   ID3D12Device_Release(device);
   if (FAILED(hr))
      fprintf(stderr, "cannot publish texture %u: %#lx\n", res_id, (unsigned long)hr);
   return SUCCEEDED(hr) ? handle : NULL;
}

void
wk_texture_unref(void *texture)
{
   if (texture)
      ID3D12Resource_Release((ID3D12Resource *)texture);
}

#ifdef WK_D3D12_TEST
#undef NDEBUG
#include <assert.h>
int
main(void)
{
   IDXGIFactory4 *factory;
   IDXGIAdapter *adapter;
   DXGI_ADAPTER_DESC desc;
   assert(!CreateDXGIFactory2(0, &IID_IDXGIFactory4, (void **)&factory));
   assert(!IDXGIFactory4_EnumAdapters(factory, 0, &adapter));
   assert(!IDXGIAdapter_GetDesc(adapter, &desc));
   uint8_t luid[VK_LUID_SIZE];
   memcpy(luid, &desc.AdapterLuid, sizeof(luid));

   HANDLE handle;
   void *texture = wk_texture_create(luid, VK_FORMAT_B8G8R8A8_UNORM, 64, 64, &handle);
   assert(texture);
   CloseHandle(handle);

   /* the same as a GPU reset */
   ID3D12Device5 *device;
   assert(!ID3D12Resource_GetDevice((ID3D12Resource *)texture, &IID_ID3D12Device5,
                                    (void **)&device));
   ID3D12Device5_RemoveDevice(device);
   ID3D12Device5_Release(device);
   assert(!wk_texture_create(luid, VK_FORMAT_B8G8R8A8_UNORM, 64, 64, &handle));
   wk_texture_unref(texture);

   texture = wk_texture_create(luid, VK_FORMAT_B8G8R8A8_UNORM, 64, 64, &handle);
   assert(texture);
   puts("ok");
   return 0;
}
#endif
