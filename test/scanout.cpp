// Opens a scanout texture of wulkan-host.exe by name with D3D11, as a viewer does,
// and writes it as a PPM file. usage: scanout.exe <resource id> <file>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <d3d11_1.h>

int main(int argc, char **argv)
{
	if (argc < 3)
		return 1;
	ID3D11Device *base;
	ID3D11DeviceContext *ctx;
	HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
	                               D3D11_SDK_VERSION, &base, nullptr, &ctx);
	ID3D11Device1 *dev;
	if (FAILED(hr) || FAILED(hr = base->QueryInterface(IID_PPV_ARGS(&dev))))
		return printf("no device: 0x%lx\n", hr), 1;
	wchar_t name[64];
	swprintf(name, 64, L"Local\\wulkan-%d", atoi(argv[1]));
	ID3D11Texture2D *tex, *copy;
	hr = dev->OpenSharedResourceByName(name, DXGI_SHARED_RESOURCE_READ, IID_PPV_ARGS(&tex));
	if (FAILED(hr))
		return printf("cannot open %ls: 0x%lx\n", name, hr), 1;
	D3D11_TEXTURE2D_DESC d;
	tex->GetDesc(&d);
	printf("%ux%u format %d\n", d.Width, d.Height, d.Format);
	d.Usage = D3D11_USAGE_STAGING;
	d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	d.BindFlags = d.MiscFlags = 0;
	if (FAILED(hr = dev->CreateTexture2D(&d, nullptr, &copy)))
		return printf("no staging texture: 0x%lx\n", hr), 1;
	ctx->CopyResource(copy, tex);
	D3D11_MAPPED_SUBRESOURCE map;
	if (FAILED(hr = ctx->Map(copy, 0, D3D11_MAP_READ, 0, &map)))
		return printf("cannot map: 0x%lx\n", hr), 1;
	FILE *f = fopen(argv[2], "wb");
	fprintf(f, "P6 %u %u 255\n", d.Width, d.Height);
	std::vector<unsigned char> row(d.Width * 3);
	for (UINT y = 0; y < d.Height; y++) {
		const UINT *p = (const UINT *)((char *)map.pData + y * map.RowPitch);
		for (UINT x = 0; x < d.Width; x++) {
			bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
			row[x * 3] = bgra ? p[x] >> 16 : p[x] >> 2;
			row[x * 3 + 1] = bgra ? p[x] >> 8 : p[x] >> 12;
			row[x * 3 + 2] = bgra ? p[x] : p[x] >> 22;
		}
		fwrite(row.data(), 1, row.size(), f);
	}
	fclose(f);
	return 0;
}
