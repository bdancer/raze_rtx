#pragma once

#include "hw_ihwtexture.h"
#include "tarray.h"

#include <d3d12.h>
#include <wrl/client.h>

class FTexture;
class D3D12RenderDevice;

class D3D12HardwareTexture : public IHardwareTexture
{
public:
	D3D12HardwareTexture(D3D12RenderDevice* device, int numchannels);
	~D3D12HardwareTexture() override;

	// IHardwareTexture
	void AllocateBuffer(int w, int h, int texelsize) override;
	uint8_t* MapBuffer() override;
	unsigned int CreateTexture(unsigned char* buffer, int w, int h, int texunit, bool mipmap, const char* name) override;

	// Creates the GPU resource on demand from the game texture's pixels and
	// returns the CPU SRV handle for descriptor-ring binding.
	D3D12_CPU_DESCRIPTOR_HANDLE GetSRV(FTexture* tex, int translation, int scaleflags);

	// Same, but returns the persistent SRV slot (bindless texture index for
	// the path tracer); -1 if the texture could not be created.
	int GetSrvSlot(FTexture* tex, int translation, int scaleflags);

	// Auto-derived emissive mask (white where the tile uses fullbright
	// palette entries). Built lazily on first request; -1 if the texture has
	// no fullbright pixels. M6 will let the user override these.
	int GetEmissiveSlot(FTexture* tex);

	bool HasResource() const { return mResource != nullptr; }

private:
	void CreateFromBuffer(const void* pixels, int w, int h, DXGI_FORMAT format);

	D3D12RenderDevice* mDevice;
	int mNumChannels;
	Microsoft::WRL::ComPtr<ID3D12Resource> mResource;
	int mSrvSlot = -1;

	Microsoft::WRL::ComPtr<ID3D12Resource> mEmissiveResource;
	int mEmissiveSlot = -1;
	bool mEmissiveChecked = false;

	TArray<uint8_t> mCpuBuffer;		// for the AllocateBuffer/MapBuffer path
	int mCpuBufferW = 0;
	int mCpuBufferH = 0;
};
