#pragma once

#include "base_sysfb.h"
#include "zstring.h"
#include "tarray.h"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <memory>
#include <unordered_map>
#include <vector>

class D3D12RenderState;
class D3D12Raytracer;
struct FVertexBufferAttribute;

// Loads an HLSL source file from <progdir>/shaders_d3d12/.
bool D3D12LoadShaderSource(const char* filename, FString& out);

// One registered vertex layout (from IVertexBuffer::SetFormat).
struct D3D12VertexFormat
{
	TArray<D3D12_INPUT_ELEMENT_DESC> elements;
	size_t stride = 0;
	bool hasColor = false;
	int posOffset = -1;		// byte offsets used by the RT capture
	int uvOffset = -1;
};

// Everything that selects a 2D graphics pipeline.
union D3D12PipelineKey
{
	struct
	{
		uint64_t vertexFormat : 8;
		uint64_t topologyType : 2;	// 0 point, 1 line, 2 triangle
		uint64_t srcBlend : 4;
		uint64_t dstBlend : 4;
		uint64_t blendOp : 2;
		uint64_t stencilEnabled : 1;
		uint64_t stencilOp : 2;
		uint64_t colorMask : 4;	// RGBA write bits, matches D3D12_COLOR_WRITE_ENABLE_*
		uint64_t depthEnabled : 1;
		uint64_t depthWriteOff : 1;
		uint64_t depthFunc : 2;	// EDepthFunc
	};
	uint64_t value = 0;
};

class D3D12RenderDevice : public SystemBaseFrameBuffer
{
	typedef SystemBaseFrameBuffer Super;

public:
	// Blocks until everything already submitted has finished. Callers that
	// free something the GPU may still be reading need this, so it is not
	// private to the device.
	void WaitForGpu();
	ID3D12CommandQueue* GetQueue() const { return mQueue.Get(); }
	// Frames in flight: the CPU builds frame N+1 while the GPU draws frame N.
	// Everything the CPU rewrites each frame for the GPU comes per slot.
	static const int kFrameSlots = 2;
	int FrameSlot() const { return mSlot; }
	void DumpDebugMessages();	// debug layer messages into the log (d3d12_debug)


	D3D12RenderDevice(void* hMonitor, bool fullscreen);
	~D3D12RenderDevice();

	void InitializeState() override;
	void BeginFrame() override;
	void Update() override;
	void Draw2D() override;
	void PostProcessScene(bool swscene, int fixedcm, float flash, const std::function<void()>& afterBloomDrawEndScene2D) override;

	FRenderState* RenderState() override;
	const char* DeviceName() const override;
	int Backend() override { return 4; }
	void SetVSync(bool vsync) override;

	// Reads the back buffer back through the GPU, so it works whatever has
	// focus. Without this the base class returns an empty array and the
	// screenshot command dereferences null.
	TArray<uint8_t> GetScreenshotBuffer(int& pitch, ESSType& color_type, float& gamma) override;

	IHardwareTexture* CreateHardwareTexture(int numchannels) override;
	IVertexBuffer* CreateVertexBuffer() override;
	IIndexBuffer* CreateIndexBuffer() override;
	IDataBuffer* CreateDataBuffer(int bindingpoint, bool ssbo, bool needsresize) override;

	// --- infrastructure used by the buffer/texture/renderstate classes ---

	ID3D12Device* GetDevice() { return mDevice.Get(); }
	ID3D12GraphicsCommandList* GetCommandList() { return mCmdList.Get(); }
	ID3D12GraphicsCommandList4* GetCommandList4() { return mCmdList4.Get(); }
	ID3D12RootSignature* GetRootSignature() { return mRootSignature.Get(); }
	D3D12_RAYTRACING_TIER GetRaytracingTier() const { return mRaytracingTier; }
	int GetSwapWidth() const { return mSwapWidth; }
	int GetSwapHeight() const { return mSwapHeight; }

	D3D12Raytracer* GetRaytracer() { return mRaytracer.get(); }
	bool RTActive();		// cvar on + raytracer initialized OK

	// Frame lifecycle. Draw recording is only valid between StartFrame and
	// the submit in Update(); EnsureFrameStarted() opens the frame lazily.
	void EnsureFrameStarted();
	bool FrameStarted() const { return mFrameStarted; }
	void ClearDepthStencilNow(bool depth, bool stencil);

	// Keeps a resource alive until the current frame's GPU work completed.
	void DeferRelease(Microsoft::WRL::ComPtr<ID3D12Resource> resource);

	// Creates a persistently mapped upload-heap buffer.
	Microsoft::WRL::ComPtr<ID3D12Resource> CreateUploadBuffer(size_t size, void** mapped, bool cpuCached = false);

	// Synchronously creates and fills a shader-visible 2D texture.
	Microsoft::WRL::ComPtr<ID3D12Resource> UploadTexture2D(int width, int height, DXGI_FORMAT format, const void* pixels);

	// CPU-side SRV descriptor slots (persistent per texture).
	int AllocSrvSlot();
	void FreeSrvSlot(int slot);
	int AllocContiguousSrvSlots(int count);		// bump-only, never recycled
	D3D12_CPU_DESCRIPTOR_HANDLE SrvCpuHandle(int slot) const;

	// The persistent region [0..CpuSrvCapacity) of the shader-visible heap
	// mirrors the CPU slots one to one, so slot indices double as bindless
	// texture indices for the path tracer.
	D3D12_CPU_DESCRIPTOR_HANDLE GpuHeapCpuHandle(int slot) const;
	D3D12_GPU_DESCRIPTOR_HANDLE GpuHeapGpuHandle(int slot) const;
	void MirrorSrvToGpuHeap(int slot);

	// Copies a CPU SRV into the frame's shader-visible ring and returns the GPU handle.
	D3D12_GPU_DESCRIPTOR_HANDLE BindSrvForDraw(D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle);

	// Re-binds the shader-visible heap after external libraries (NGX) trash
	// command list state.
	void RebindDescriptorHeaps();
	ID3D12DescriptorHeap* GetGpuSrvHeap() { return mGpuSrvHeap.Get(); }

	// Per-draw constants: copied into the frame's upload ring, 256-byte aligned.
	D3D12_GPU_VIRTUAL_ADDRESS AllocConstants(const void* data, size_t size);

	int RegisterVertexFormat(int numAttributes, size_t stride, const FVertexBufferAttribute* attrs);
	const D3D12VertexFormat& GetVertexFormat(int id) const { return mVertexFormats[id]; }

	ID3D12PipelineState* GetPipeline(D3D12PipelineKey key);

	D3D12_CPU_DESCRIPTOR_HANDLE GetWhiteSRV() const { return SrvCpuHandle(mWhiteSrvSlot); }
	int GetWhiteSrvSlot() const { return mWhiteSrvSlot; }
	int GetClientHeightCached() const { return mSwapHeight; }

	// Shared index buffer that triangulates any triangle fan (D3D12 has no
	// fan topology): indices [0, i+1, i+2], used with BaseVertexLocation.
	static const UINT FanMaxVertices = 8192;
	const D3D12_INDEX_BUFFER_VIEW& GetFanIndexBuffer() const { return mFanIndexView; }

	static D3D12RenderDevice* Instance() { return sInstance; }

private:
	void CreateDeviceAndQueue();
	void CreateSwapChain(int width, int height);
	void ResizeSwapChain(int width, int height);
	void CreateRenderTargetViews();
	void CreateDepthStencil(int width, int height);
	void CreateRootSignatureAndShaders();
	void CreateWhiteTexture();
	void StartFrame();
	void PrintStartupLog();

	static const UINT BackBufferCount = 3;
	static const UINT CpuSrvCapacity = 8192;
	static const UINT GpuSrvCapacity = 16384;

	Microsoft::WRL::ComPtr<IDXGIFactory6> mFactory;
	bool mTearing = false;		// DXGI_FEATURE_PRESENT_ALLOW_TEARING
public:
	// Where a frame's wall time goes (smoothed): CPU from frame start to Present,
	// Present itself, between frames (game tics, input), and waiting for the GPU.
	float mStatCpuMs = 0, mStatPresentMs = 0, mStatBetweenMs = 0, mStatWaitMs = 0;
	bool mStatOccluded = false;
	bool TearingSupported() const { return mTearing; }
private:
	double mStatFrameStart = 0, mStatFrameEnd = 0;
	Microsoft::WRL::ComPtr<IDXGIAdapter1> mAdapter;
	Microsoft::WRL::ComPtr<ID3D12Device> mDevice;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> mQueue;
	Microsoft::WRL::ComPtr<IDXGISwapChain3> mSwapChain;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mRtvHeap;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mDsvHeap;
	Microsoft::WRL::ComPtr<ID3D12Resource> mBackBuffers[BackBufferCount];
	Microsoft::WRL::ComPtr<ID3D12Resource> mDepthStencil;
	Microsoft::WRL::ComPtr<ID3D12CommandAllocator> mCmdAllocators[kFrameSlots];
	UINT64 mSlotFence[kFrameSlots] = {};
	int mSlot = 0;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> mCmdList;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> mCmdList4;

	// Separate list for synchronous texture uploads (can run mid-frame).
	Microsoft::WRL::ComPtr<ID3D12CommandAllocator> mUploadAllocator;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> mUploadList;

	Microsoft::WRL::ComPtr<ID3D12Fence> mFence;
	HANDLE mFenceEvent = nullptr;
	UINT64 mFenceValue = 0;
	UINT mRtvDescriptorSize = 0;
	UINT mSrvDescriptorSize = 0;
	int mSwapWidth = 0;
	int mSwapHeight = 0;
	UINT mFrameIndex = 0;
	bool mVSync = true;
	bool mFrameStarted = false;
	D3D_FEATURE_LEVEL mFeatureLevel = D3D_FEATURE_LEVEL_12_0;
	D3D12_RAYTRACING_TIER mRaytracingTier = D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
	FString mAdapterName;

	// Descriptors
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mCpuSrvHeap;		// persistent, not shader visible
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> mGpuSrvHeap;		// per-frame ring, shader visible
	TArray<int> mFreeSrvSlots;
	UINT mNextSrvSlot = 0;
	UINT mGpuSrvCursor = 0;

	// Per-frame constant upload pages
	struct ConstantPage
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		uint8_t* mapped = nullptr;
		size_t used = 0;
		size_t size = 0;
	};
	std::vector<ConstantPage> mConstantPageSets[kFrameSlots];
	size_t mCurrentConstantPage = 0;

	// Pipeline objects
	Microsoft::WRL::ComPtr<ID3D12RootSignature> mRootSignature;
	Microsoft::WRL::ComPtr<ID3DBlob> mVSColor;
	Microsoft::WRL::ComPtr<ID3DBlob> mVSNoColor;
	Microsoft::WRL::ComPtr<ID3DBlob> mPS;
	std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID3D12PipelineState>> mPipelines;
	TArray<D3D12VertexFormat> mVertexFormats;

	std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> mDeferredReleaseSets[kFrameSlots];
	void ClearAllDeferred() { for (auto& d : mDeferredReleaseSets) d.clear(); }

	Microsoft::WRL::ComPtr<ID3D12Resource> mWhiteTexture;
	int mWhiteSrvSlot = -1;

	Microsoft::WRL::ComPtr<ID3D12Resource> mFanIndexBuffer;
	D3D12_INDEX_BUFFER_VIEW mFanIndexView = {};

	std::unique_ptr<D3D12RenderState> mRenderState;
	std::unique_ptr<D3D12Raytracer> mRaytracer;

	static D3D12RenderDevice* sInstance;
};
