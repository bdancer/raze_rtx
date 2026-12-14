
#include "d3d12_hwtexture.h"
#include "d3d12_renderdevice.h"

#include "textures.h"
#include "hw_material.h"
#include "palutil.h"
#include "c_cvars.h"
#include "printf.h"

// Applies to SPRITES only (see D3D12RenderState::CaptureSceneDraw):
// explosions, fire and burning debris must light the scene as soon as they
// spawn. World geometry is never auto-detected - the same test marks any
// bright texel as an emitter, which turned whole walls and building facades
// into area lights - so those are chosen in the editor.
// 0 = nothing auto-detected, 1 = sprites only, 2 = sprites and world geometry
CVAR(Int, d3d12_rt_auto_emissive, 2, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
// How far above a texture's own median a texel must be to count as a light on
// it, and the largest share of the texture the bright part may cover before
// the texture is treated as merely bright rather than emissive.
CVAR(Float, d3d12_rt_emissive_contrast, 0.30f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Float, d3d12_rt_emissive_maxfrac, 0.35f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Float, d3d12_rt_emissive_lum, 0.72f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)	// luminance threshold for the photometric fallback

D3D12HardwareTexture::D3D12HardwareTexture(D3D12RenderDevice* device, int numchannels) :
	mDevice(device), mNumChannels(numchannels)
{
}

D3D12HardwareTexture::~D3D12HardwareTexture()
{
	auto device = D3D12RenderDevice::Instance();
	if (device)
	{
		if (mResource)
			device->DeferRelease(mResource);
		if (mSrvSlot >= 0)
			device->FreeSrvSlot(mSrvSlot);
	}
}

void D3D12HardwareTexture::AllocateBuffer(int w, int h, int texelsize)
{
	mCpuBuffer.Resize(w * h * texelsize);
	mCpuBufferW = w;
	mCpuBufferH = h;
	bufferpitch = w;
}

uint8_t* D3D12HardwareTexture::MapBuffer()
{
	return mCpuBuffer.Data();
}

unsigned int D3D12HardwareTexture::CreateTexture(unsigned char* buffer, int w, int h, int texunit, bool mipmap, const char* name)
{
	if (!buffer && mCpuBuffer.Size() > 0)
		buffer = mCpuBuffer.Data();
	if (!buffer)
		return 0;
	CreateFromBuffer(buffer, w, h, mNumChannels == 1 ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM);
	return 0;
}

void D3D12HardwareTexture::CreateFromBuffer(const void* pixels, int w, int h, DXGI_FORMAT format)
{
	if (mResource)
	{
		mDevice->DeferRelease(mResource);
		mResource.Reset();
	}
	mResource = mDevice->UploadTexture2D(w, h, format, pixels);

	if (mSrvSlot < 0)
		mSrvSlot = mDevice->AllocSrvSlot();

	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.Format = format;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	mDevice->GetDevice()->CreateShaderResourceView(mResource.Get(), &srv, mDevice->SrvCpuHandle(mSrvSlot));
	mDevice->MirrorSrvToGpuHeap(mSrvSlot);
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12HardwareTexture::GetSRV(FTexture* tex, int translation, int scaleflags)
{
	if (!mResource)
	{
		// Indexed (palette lookup) rendering is not supported yet; strip the
		// flag so CreateTexBuffer bakes palette and translation into BGRA8.
		scaleflags &= ~CTF_Indexed;

		if (tex && !tex->isHardwareCanvas())
		{
			FTextureBuffer texbuffer = tex->CreateTexBuffer(translation, scaleflags | CTF_ProcessData);
			CreateFromBuffer(texbuffer.mBuffer, texbuffer.mWidth, texbuffer.mHeight, DXGI_FORMAT_B8G8R8A8_UNORM);
		}
		else if (tex)
		{
			// Camera/canvas texture: black placeholder until the RT scene renderer exists.
			int w = tex->GetWidth();
			int h = tex->GetHeight();
			TArray<uint8_t> black;
			black.Resize(w * h * 4);
			memset(black.Data(), 0, black.Size());
			CreateFromBuffer(black.Data(), w, h, DXGI_FORMAT_B8G8R8A8_UNORM);
		}
	}
	if (mSrvSlot >= 0)
		return mDevice->SrvCpuHandle(mSrvSlot);
	return mDevice->GetWhiteSRV();
}

int D3D12HardwareTexture::GetSrvSlot(FTexture* tex, int translation, int scaleflags)
{
	GetSRV(tex, translation, scaleflags);
	return mSrvSlot;
}

int D3D12HardwareTexture::GetEmissiveSlot(FTexture* tex)
{
	if (mEmissiveChecked || !tex) return mEmissiveSlot;
	mEmissiveChecked = true;

	if (!d3d12_rt_auto_emissive || !GPalette.HasGlobalBrightmap || tex->isHardwareCanvas())
		return mEmissiveSlot;

	// Fullbright palette entries are those that GenerateGlobalBrightmapFromColormap
	// mapped to white: they don't darken with shade, i.e. they glow.
	FTextureBuffer ibuf = tex->CreateTexBuffer(0, CTF_Indexed);
	if (!ibuf.mBuffer || ibuf.mWidth <= 0 || ibuf.mHeight <= 0)
		return mEmissiveSlot;

	const uint8_t* remap = GPalette.GlobalBrightmap.Remap;
	const int white = GPalette.WhiteIndex;
	const int numPixels = ibuf.mWidth * ibuf.mHeight;

	TArray<uint32_t> mask;
	mask.Resize(numPixels);
	int numBright = 0;
	for (int i = 0; i < numPixels; i++)
	{
		bool bright = remap[ibuf.mBuffer[i]] == white;
		mask[i] = bright ? 0xFFFFFFFFu : 0u;
		numBright += bright;
	}

	if (numBright < 4)
	{
		// Photometric fallback for true-color art (e.g. World Tour hightiles):
		// palette matching never hits exact fullbright indices, so treat the
		// brightest texels as emitters with a graded mask. The M6 editor will
		// override these auto defaults per material.
		FTextureBuffer cbuf = tex->CreateTexBuffer(0, CTF_ProcessData);
		if (!cbuf.mBuffer || cbuf.mWidth <= 0 || cbuf.mHeight <= 0)
			return mEmissiveSlot;

		const int n = cbuf.mWidth * cbuf.mHeight;
		mask.Resize(n);

		// A light is a BRIGHT PATCH ON A DARKER TEXTURE, not simply a bright
		// texture. Thresholding on absolute luminance alone cannot tell a lamp
		// from a pale concrete wall, which is how entire building facades
		// became area lights. Two extra conditions fix that:
		//
		//   - the threshold is lifted to sit above this texture's own median,
		//     so a uniformly bright surface has nothing standing out on it;
		//   - if the bright part covers most of the texture it is the surface
		//     itself, not a light on it, and the texture is rejected.
		TArray<float> lum;
		lum.Resize(n);
		for (int i = 0; i < n; i++)
		{
			const uint8_t* p = cbuf.mBuffer + i * 4;	// BGRA
			lum[i] = (0.0722f * p[0] + 0.7152f * p[1] + 0.2126f * p[2]) * (1.0f / 255.0f);
		}
		TArray<float> sorted(lum);
		std::nth_element(sorted.begin(), sorted.begin() + n / 2, sorted.end());
		const float median = sorted[n / 2];
		const float threshold = (std::max)((float)d3d12_rt_emissive_lum, median + d3d12_rt_emissive_contrast);

		int numStrong = 0;
		for (int i = 0; i < n; i++)
		{
			const uint8_t* p = cbuf.mBuffer + i * 4;
			float t = (lum[i] - threshold) / (0.98f - threshold);
			t = t < 0 ? 0 : (t > 1 ? 1 : t);
			t = t * t * (3.0f - 2.0f * t);
			uint32_t v = (uint32_t)(t * 255.0f);
			mask[i] = p[3] < 128 ? 0 : (v | (v << 8) | (v << 16) | 0xFF000000u);
			numStrong += t > 0.5f;
		}
		if (numStrong < 8)
			return mEmissiveSlot;
		if ((float)numStrong / (float)n > d3d12_rt_emissive_maxfrac)
			return mEmissiveSlot;		// the whole surface is bright: not a light

		mEmissiveResource = mDevice->UploadTexture2D(cbuf.mWidth, cbuf.mHeight, DXGI_FORMAT_B8G8R8A8_UNORM, mask.Data());
		mEmissiveSlot = mDevice->AllocSrvSlot();

		D3D12_SHADER_RESOURCE_VIEW_DESC fsrv = {};
		fsrv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		fsrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		fsrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		fsrv.Texture2D.MipLevels = 1;
		mDevice->GetDevice()->CreateShaderResourceView(mEmissiveResource.Get(), &fsrv, mDevice->SrvCpuHandle(mEmissiveSlot));
		mDevice->MirrorSrvToGpuHeap(mEmissiveSlot);
		return mEmissiveSlot;
	}

	mEmissiveResource = mDevice->UploadTexture2D(ibuf.mWidth, ibuf.mHeight, DXGI_FORMAT_B8G8R8A8_UNORM, mask.Data());
	mEmissiveSlot = mDevice->AllocSrvSlot();

	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	mDevice->GetDevice()->CreateShaderResourceView(mEmissiveResource.Get(), &srv, mDevice->SrvCpuHandle(mEmissiveSlot));
	mDevice->MirrorSrvToGpuHeap(mEmissiveSlot);
	return mEmissiveSlot;
}
