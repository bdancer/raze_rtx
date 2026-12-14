
#include <cstring>

#include "d3d12_buffers.h"
#include "d3d12_renderdevice.h"
#include "d3d12_renderstate.h"
#include "hwrenderer/data/shaderuniforms.h"

D3D12Buffer::~D3D12Buffer()
{
	if (mResource && D3D12RenderDevice::Instance())
		D3D12RenderDevice::Instance()->DeferRelease(mResource);
}

void D3D12Buffer::Allocate(size_t size, bool preserve)
{
	if (size <= mAllocated) return;

	void* newmap = nullptr;
	auto newresource = mDevice->CreateUploadBuffer(size, &newmap, true);
	if (preserve && map && buffersize > 0)
		memcpy(newmap, map, buffersize);

	if (mResource)
		mDevice->DeferRelease(mResource);
	mResource = newresource;
	map = newmap;
	mAllocated = size;
}

void D3D12Buffer::SetData(size_t size, const void* data, BufferUsageType type)
{
	Allocate(size, false);
	if (data)
		memcpy(map, data, size);
	buffersize = size;
}

void D3D12Buffer::SetSubData(size_t offset, size_t size, const void* data)
{
	if (offset + size > mAllocated)
	{
		Allocate(offset + size, true);
	}
	if (offset + size > buffersize) buffersize = offset + size;
	memcpy(static_cast<char*>(map) + offset, data, size);
}

void* D3D12Buffer::Lock(unsigned int size)
{
	Allocate(size, true);
	if (size > buffersize) buffersize = size;
	return map;
}

void D3D12Buffer::Resize(size_t newsize)
{
	Allocate(newsize, true);
	buffersize = newsize;
}

void D3D12VertexBuffer::SetFormat(int numBindingPoints, int numAttributes, size_t stride, const FVertexBufferAttribute* attrs)
{
	mStride = stride;
	mFormatID = mDevice->RegisterVertexFormat(numAttributes, stride, attrs);
}

void D3D12DataBuffer::BindRange(FRenderState* state, size_t start, size_t length)
{
	if (mBindingPoint == VIEWPOINT_BINDINGPOINT && state)
	{
		// The buffer is CPU-mapped, so the render state can inspect the
		// viewpoint data (perspective detection, RT camera capture).
		static_cast<D3D12RenderState*>(state)->SetViewpointConstants(GetGPUAddress() + start,
			static_cast<const char*>(Memory()) + start);
	}
}
