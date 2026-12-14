#pragma once

#include "hwrenderer/data/buffers.h"

#include <d3d12.h>
#include <wrl/client.h>

class D3D12RenderDevice;

// Buffers live in persistently mapped upload-heap resources. The engine's
// usage patterns (persistent mapping, per-frame streams) fit this directly;
// frames are fully synchronized, and retired resources are released after
// the GPU is done via DeferRelease.

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4250) // inherits via dominance - intended, same diamond as the interface design
#endif

class D3D12Buffer : virtual public IBuffer
{
public:
	D3D12Buffer(D3D12RenderDevice* device) : mDevice(device) {}
	~D3D12Buffer() override;

	void SetData(size_t size, const void* data, BufferUsageType type) override;
	void SetSubData(size_t offset, size_t size, const void* data) override;
	void* Lock(unsigned int size) override;
	void Unlock() override {}
	void Resize(size_t newsize) override;

	D3D12_GPU_VIRTUAL_ADDRESS GetGPUAddress() const { return mResource ? mResource->GetGPUVirtualAddress() : 0; }
	size_t GetAllocatedSize() const { return mAllocated; }

protected:
	void Allocate(size_t size, bool preserve);

	D3D12RenderDevice* mDevice;
	Microsoft::WRL::ComPtr<ID3D12Resource> mResource;
	size_t mAllocated = 0;
};

class D3D12VertexBuffer : public IVertexBuffer, public D3D12Buffer
{
public:
	D3D12VertexBuffer(D3D12RenderDevice* device) : D3D12Buffer(device) {}

	void SetFormat(int numBindingPoints, int numAttributes, size_t stride, const FVertexBufferAttribute* attrs) override;

	int GetFormatID() const { return mFormatID; }
	size_t GetStride() const { return mStride; }

private:
	int mFormatID = -1;
	size_t mStride = 0;
};

class D3D12IndexBuffer : public IIndexBuffer, public D3D12Buffer
{
public:
	D3D12IndexBuffer(D3D12RenderDevice* device) : D3D12Buffer(device) {}
};

class D3D12DataBuffer : public IDataBuffer, public D3D12Buffer
{
public:
	D3D12DataBuffer(D3D12RenderDevice* device, int bindingpoint) : D3D12Buffer(device), mBindingPoint(bindingpoint) {}

	void BindRange(FRenderState* state, size_t start, size_t length) override;

private:
	int mBindingPoint;
};

#ifdef _MSC_VER
#pragma warning(pop)
#endif
