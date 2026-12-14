/*
** d3d12_renderdevice.cpp
**
** Direct3D 12 render backend for Raze RTX.
** M0: device, swapchain, clear + present.
** M1: real 2D/UI pipeline (textures, upload-heap buffers, PSO family) so
**     hw_draw2d.cpp renders menus/HUD/console natively. The 3D scene is
**     intentionally not rasterized - it will be path traced (M2+).
**
*/

#include <stdexcept>
#include <stdio.h>

#include "v_video.h"
#include "v_draw.h"
#include "printf.h"
#include "i_time.h"
#include "engineerrors.h"
#include "i_mainwindow.h"

#include "hw_skydome.h"
#include "hwrenderer/data/hw_viewpointbuffer.h"
#include "flatvertices.h"
#include "hw_lightbuffer.h"
#include "hw_bonebuffer.h"

#include "d3d12_renderdevice.h"
#include "d3d12_renderstate.h"
#include "d3d12_buffers.h"
#include "d3d12_hwtexture.h"
#include "d3d12_shaders.h"
#include "d3d12_raytrace.h"
#include "d3d12_editor.h"

#include "cmdlib.h"

#include <d3dcompiler.h>
#include <stdio.h>

using Microsoft::WRL::ComPtr;

CVAR(Bool, d3d12_debug, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Int, d3d12_frames_in_flight, 2, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)	// 1 = CPU and GPU take turns, 2 = they overlap

// Frame cap while the window is not in front; 0 = none. Off by default: off-screen tests and measurements are never in front.
CVAR(Int, d3d12_background_fps, 0, 0)
extern bool AppActive;
EXTERN_CVAR(Bool, vid_vsync)

D3D12RenderDevice* D3D12RenderDevice::sInstance = nullptr;

EXTERN_CVAR(Bool, d3d12_rt)

//==========================================================================
//
// Shader files live in <progdir>/shaders_d3d12/ (copied at build time from
// source/common/rendering/d3d12/shaders/), so they can be edited and
// hot-reloaded without recompiling the engine.
//
//==========================================================================

bool D3D12LoadShaderSource(const char* filename, FString& out)
{
	FString path = progdir + "shaders_d3d12/" + filename;
	FILE* f = fopen(path.GetChars(), "rb");
	if (!f)
	{
		Printf("D3D12: shader file not found: %s\n", path.GetChars());
		return false;
	}
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	TArray<char> data(size + 1, true);
	size_t read = fread(data.Data(), 1, size, f);
	fclose(f);
	data[read] = 0;
	out = data.Data();
	return true;
}

namespace
{
	void ThrowIfFailed(HRESULT hr, const char* what)
	{
		if (FAILED(hr))
		{
			char msg[256];
			snprintf(msg, sizeof msg, "%s failed (HRESULT 0x%08x)", what, (unsigned)hr);
			throw std::runtime_error(msg);
		}
	}

	void FatalIfFailed(HRESULT hr, const char* what)
	{
		if (FAILED(hr))
			I_FatalError("D3D12: %s failed (0x%08x)", what, (unsigned)hr);
	}
}

//==========================================================================
//
// Construction / teardown
//
//==========================================================================

D3D12RenderDevice::D3D12RenderDevice(void* hMonitor, bool fullscreen) :
	Super(hMonitor, fullscreen)
{
	sInstance = this;
	CreateDeviceAndQueue();
	CreateRootSignatureAndShaders();
	int width = GetClientWidth();
	int height = GetClientHeight();
	CreateSwapChain(width > 0 ? width : 640, height > 0 ? height : 480);
	CreateWhiteTexture();

	// Build the shared triangle-fan index buffer.
	{
		const UINT numTriangles = FanMaxVertices - 2;
		void* mapped = nullptr;
		mFanIndexBuffer = CreateUploadBuffer(numTriangles * 3 * sizeof(uint32_t), &mapped);
		uint32_t* indices = (uint32_t*)mapped;
		for (UINT i = 0; i < numTriangles; i++)
		{
			indices[i * 3 + 0] = 0;
			indices[i * 3 + 1] = i + 1;
			indices[i * 3 + 2] = i + 2;
		}
		mFanIndexView.BufferLocation = mFanIndexBuffer->GetGPUVirtualAddress();
		mFanIndexView.SizeInBytes = numTriangles * 3 * sizeof(uint32_t);
		mFanIndexView.Format = DXGI_FORMAT_R32_UINT;
	}
}

D3D12RenderDevice::~D3D12RenderDevice()
{
	if (mQueue && mFence)
		WaitForGpu();

	delete mVertexData;
	delete mSkyData;
	delete mViewpoints;
	delete mLights;
	delete mBones;
	mShadowMap.Reset();

	WaitForGpu();
	ClearAllDeferred();

	if (mFenceEvent)
		CloseHandle(mFenceEvent);

	sInstance = nullptr;
}

void D3D12RenderDevice::CreateDeviceAndQueue()
{
	UINT factoryFlags = 0;

	if (d3d12_debug)
	{
		ComPtr<ID3D12Debug> debug;
		if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
		{
			debug->EnableDebugLayer();
			factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
		}
	}

	ThrowIfFailed(CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&mFactory)), "CreateDXGIFactory2");

	// Pick the first high-performance adapter that supports D3D12.
	static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0 };
	for (UINT i = 0; mFactory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&mAdapter)) != DXGI_ERROR_NOT_FOUND; i++)
	{
		DXGI_ADAPTER_DESC1 desc;
		mAdapter->GetDesc1(&desc);
		if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;

		bool created = false;
		for (auto level : levels)
		{
			if (SUCCEEDED(D3D12CreateDevice(mAdapter.Get(), level, IID_PPV_ARGS(&mDevice))))
			{
				mFeatureLevel = level;
				created = true;
				break;
			}
		}
		if (created)
		{
			char name[256] = {};
			WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof name - 1, nullptr, nullptr);
			mAdapterName = name;

			switch (desc.VendorId)
			{
			case 0x1002: vendorstring = "ATI Technologies Inc."; break;
			case 0x10DE: vendorstring = "NVIDIA Corporation"; break;
			case 0x8086: vendorstring = "Intel"; break;
			default:     vendorstring = "Unknown"; break;
			}
			break;
		}
		mAdapter.Reset();
	}
	if (!mDevice)
		throw std::runtime_error("no Direct3D 12 capable GPU found");

	D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5 = {};
	if (SUCCEEDED(mDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof options5)))
		mRaytracingTier = options5.RaytracingTier;

	D3D12_COMMAND_QUEUE_DESC queueDesc = {};
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	ThrowIfFailed(mDevice->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&mQueue)), "CreateCommandQueue");

	ThrowIfFailed(mDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&mFence)), "CreateFence");
	mFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
	if (!mFenceEvent)
		throw std::runtime_error("CreateEvent failed");

	for (auto& a : mCmdAllocators)
		ThrowIfFailed(mDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)), "CreateCommandAllocator");
	ThrowIfFailed(mDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, mCmdAllocators[0].Get(), nullptr, IID_PPV_ARGS(&mCmdList)), "CreateCommandList");
	mCmdList->Close();
	mCmdList.As(&mCmdList4);	// may stay null on very old runtimes; RT checks it

	ThrowIfFailed(mDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&mUploadAllocator)), "CreateCommandAllocator (upload)");
	ThrowIfFailed(mDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, mUploadAllocator.Get(), nullptr, IID_PPV_ARGS(&mUploadList)), "CreateCommandList (upload)");
	mUploadList->Close();

	mSrvDescriptorSize = mDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

	D3D12_DESCRIPTOR_HEAP_DESC cpuHeapDesc = {};
	cpuHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	cpuHeapDesc.NumDescriptors = CpuSrvCapacity;
	ThrowIfFailed(mDevice->CreateDescriptorHeap(&cpuHeapDesc, IID_PPV_ARGS(&mCpuSrvHeap)), "CreateDescriptorHeap (cpu srv)");

	D3D12_DESCRIPTOR_HEAP_DESC gpuHeapDesc = {};
	gpuHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	gpuHeapDesc.NumDescriptors = GpuSrvCapacity;
	gpuHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	ThrowIfFailed(mDevice->CreateDescriptorHeap(&gpuHeapDesc, IID_PPV_ARGS(&mGpuSrvHeap)), "CreateDescriptorHeap (gpu srv)");
}

//==========================================================================
//
// Swapchain / render targets
//
//==========================================================================

void D3D12RenderDevice::CreateSwapChain(int width, int height)
{
	DXGI_SWAP_CHAIN_DESC1 desc = {};
	desc.Width = width;
	desc.Height = height;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	desc.BufferCount = BackBufferCount;
	desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	// Tearing allowed, so a frame with vsync off is shown when it is done.
	// Without it a flip-model present still waits for the next refresh, and
	// with the CPU waiting on that every frame, a 31 ms frame took two
	// refreshes - everything ran at exactly 30 fps.
	{
		BOOL tearing = FALSE;
		ComPtr<IDXGIFactory5> f5;
		if (SUCCEEDED(mFactory.As(&f5)) && SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof tearing)))
			mTearing = tearing != FALSE;
	}
	if (mTearing) desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

	HWND window = mainwindow.GetHandle();
	ComPtr<IDXGISwapChain1> swapchain1;
	ThrowIfFailed(mFactory->CreateSwapChainForHwnd(mQueue.Get(), window, &desc, nullptr, nullptr, &swapchain1), "CreateSwapChainForHwnd");
	ThrowIfFailed(swapchain1.As(&mSwapChain), "IDXGISwapChain3 query");

	// Fullscreen is handled as a borderless window by SystemBaseFrameBuffer.
	mFactory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);

	D3D12_DESCRIPTOR_HEAP_DESC rtvDesc = {};
	rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	rtvDesc.NumDescriptors = BackBufferCount;
	ThrowIfFailed(mDevice->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&mRtvHeap)), "CreateDescriptorHeap (rtv)");
	mRtvDescriptorSize = mDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

	D3D12_DESCRIPTOR_HEAP_DESC dsvDesc = {};
	dsvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
	dsvDesc.NumDescriptors = 1;
	ThrowIfFailed(mDevice->CreateDescriptorHeap(&dsvDesc, IID_PPV_ARGS(&mDsvHeap)), "CreateDescriptorHeap (dsv)");

	CreateRenderTargetViews();
	CreateDepthStencil(width, height);
	mSwapWidth = width;
	mSwapHeight = height;
}

void D3D12RenderDevice::CreateRenderTargetViews()
{
	D3D12_CPU_DESCRIPTOR_HANDLE rtv = mRtvHeap->GetCPUDescriptorHandleForHeapStart();
	for (UINT i = 0; i < BackBufferCount; i++)
	{
		FatalIfFailed(mSwapChain->GetBuffer(i, IID_PPV_ARGS(&mBackBuffers[i])), "GetBuffer");
		mDevice->CreateRenderTargetView(mBackBuffers[i].Get(), nullptr, rtv);
		rtv.ptr += mRtvDescriptorSize;
	}
}

void D3D12RenderDevice::CreateDepthStencil(int width, int height)
{
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;

	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

	D3D12_CLEAR_VALUE clear = {};
	clear.Format = desc.Format;
	clear.DepthStencil.Depth = 1.0f;
	clear.DepthStencil.Stencil = 0;

	FatalIfFailed(mDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, IID_PPV_ARGS(&mDepthStencil)), "CreateCommittedResource (depthstencil)");

	D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
	dsv.Format = desc.Format;
	dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
	mDevice->CreateDepthStencilView(mDepthStencil.Get(), &dsv, mDsvHeap->GetCPUDescriptorHandleForHeapStart());
}

void D3D12RenderDevice::ResizeSwapChain(int width, int height)
{
	WaitForGpu();
	ClearAllDeferred();
	for (UINT i = 0; i < BackBufferCount; i++)
		mBackBuffers[i].Reset();
	mDepthStencil.Reset();

	HRESULT hr = mSwapChain->ResizeBuffers(BackBufferCount, width, height, DXGI_FORMAT_UNKNOWN, mTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
	if (FAILED(hr))
		I_FatalError("D3D12: ResizeBuffers failed (0x%08x)", (unsigned)hr);

	CreateRenderTargetViews();
	CreateDepthStencil(width, height);
	mSwapWidth = width;
	mSwapHeight = height;
}

void D3D12RenderDevice::WaitForGpu()
{
	mFenceValue++;
	mQueue->Signal(mFence.Get(), mFenceValue);
	if (mFence->GetCompletedValue() < mFenceValue)
	{
		mFence->SetEventOnCompletion(mFenceValue, mFenceEvent);
		WaitForSingleObject(mFenceEvent, INFINITE);
	}
}

//==========================================================================
//
// Root signature, shaders, pipelines
//
//==========================================================================

void D3D12RenderDevice::CreateRootSignatureAndShaders()
{
	// Root layout: [0] per-draw CBV b0, [1] viewpoint CBV b1, [2] SRV table t0
	D3D12_DESCRIPTOR_RANGE srvRange = {};
	srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	srvRange.NumDescriptors = 1;
	srvRange.BaseShaderRegister = 0;

	D3D12_ROOT_PARAMETER params[3] = {};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[0].Descriptor.ShaderRegister = 0;
	params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[1].Descriptor.ShaderRegister = 1;
	params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[2].DescriptorTable.NumDescriptorRanges = 1;
	params[2].DescriptorTable.pDescriptorRanges = &srvRange;
	params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

	D3D12_STATIC_SAMPLER_DESC samplers[2] = {};
	for (int i = 0; i < 2; i++)
	{
		samplers[i].Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
		auto mode = i == 0 ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		samplers[i].AddressU = mode;
		samplers[i].AddressV = mode;
		samplers[i].AddressW = mode;
		samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
		samplers[i].ShaderRegister = i;
		samplers[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	}

	D3D12_ROOT_SIGNATURE_DESC desc = {};
	desc.NumParameters = 3;
	desc.pParameters = params;
	desc.NumStaticSamplers = 2;
	desc.pStaticSamplers = samplers;
	desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

	ComPtr<ID3DBlob> blob, error;
	HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
	if (FAILED(hr))
		throw std::runtime_error("D3D12SerializeRootSignature failed");
	ThrowIfFailed(mDevice->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&mRootSignature)), "CreateRootSignature");

	FString src;
	if (!D3D12LoadShaderSource("d3d12_2d.hlsl", src))
		throw std::runtime_error("shaders_d3d12/d3d12_2d.hlsl is missing next to the executable");

	auto compile = [&src](const char* entry, const char* target) -> ComPtr<ID3DBlob>
	{
		ComPtr<ID3DBlob> code, errors;
		HRESULT hr = D3DCompile(src.GetChars(), src.Len(), "d3d12_2d.hlsl", nullptr, nullptr,
			entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
		if (FAILED(hr))
		{
			const char* msg = errors ? (const char*)errors->GetBufferPointer() : "unknown error";
			char buf[1024];
			snprintf(buf, sizeof buf, "shader compilation of %s failed: %s", entry, msg);
			throw std::runtime_error(buf);
		}
		return code;
	};

	mVSColor = compile("VSMainColor", "vs_5_0");
	mVSNoColor = compile("VSMainNoColor", "vs_5_0");
	mPS = compile("PSMain", "ps_5_0");
}

int D3D12RenderDevice::RegisterVertexFormat(int numAttributes, size_t stride, const FVertexBufferAttribute* attrs)
{
	static const DXGI_FORMAT formats[] =
	{
		DXGI_FORMAT_R32G32B32A32_FLOAT,	// VFmt_Float4
		DXGI_FORMAT_R32G32B32_FLOAT,	// VFmt_Float3
		DXGI_FORMAT_R32G32_FLOAT,		// VFmt_Float2
		DXGI_FORMAT_R32_FLOAT,			// VFmt_Float
		DXGI_FORMAT_R8G8B8A8_UNORM,		// VFmt_Byte4
		DXGI_FORMAT_R10G10B10A2_UNORM,	// VFmt_Packed_A2R10G10B10
		DXGI_FORMAT_R8G8B8A8_UINT,		// VFmt_Byte4_UInt
	};
	struct SemanticInfo { const char* name; UINT index; };
	static const SemanticInfo semantics[VATTR_MAX] =
	{
		{ "POSITION", 0 },		// VATTR_VERTEX
		{ "TEXCOORD", 0 },		// VATTR_TEXCOORD
		{ "COLOR", 0 },			// VATTR_COLOR
		{ "POSITION", 1 },		// VATTR_VERTEX2
		{ "NORMAL", 0 },		// VATTR_NORMAL
		{ "NORMAL", 1 },		// VATTR_NORMAL2
		{ "TEXCOORD", 1 },		// VATTR_LIGHTMAP
		{ "BLENDWEIGHT", 0 },	// VATTR_BONEWEIGHT
		{ "BLENDINDICES", 0 },	// VATTR_BONESELECTOR
	};

	D3D12VertexFormat format;
	format.stride = stride;
	for (int i = 0; i < numAttributes; i++)
	{
		const auto& a = attrs[i];
		if (a.location < 0 || a.location >= VATTR_MAX) continue;
		D3D12_INPUT_ELEMENT_DESC el = {};
		el.SemanticName = semantics[a.location].name;
		el.SemanticIndex = semantics[a.location].index;
		el.Format = formats[a.format];
		el.InputSlot = 0;
		el.AlignedByteOffset = a.offset;
		el.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
		format.elements.Push(el);
		if (a.location == VATTR_COLOR) format.hasColor = true;
		if (a.location == VATTR_VERTEX) format.posOffset = a.offset;
		if (a.location == VATTR_TEXCOORD) format.uvOffset = a.offset;
	}

	// Dedupe against already registered formats.
	for (unsigned i = 0; i < mVertexFormats.Size(); i++)
	{
		const auto& other = mVertexFormats[i];
		if (other.stride != format.stride || other.elements.Size() != format.elements.Size()) continue;
		bool same = true;
		for (unsigned j = 0; j < format.elements.Size(); j++)
		{
			const auto& x = other.elements[j];
			const auto& y = format.elements[j];
			if (strcmp(x.SemanticName, y.SemanticName) != 0 || x.SemanticIndex != y.SemanticIndex ||
				x.Format != y.Format || x.AlignedByteOffset != y.AlignedByteOffset)
			{
				same = false;
				break;
			}
		}
		if (same) return (int)i;
	}

	mVertexFormats.Push(format);
	return (int)mVertexFormats.Size() - 1;
}

static D3D12_BLEND ToAlphaBlend(D3D12_BLEND blend)
{
	switch (blend)
	{
	case D3D12_BLEND_SRC_COLOR: return D3D12_BLEND_SRC_ALPHA;
	case D3D12_BLEND_INV_SRC_COLOR: return D3D12_BLEND_INV_SRC_ALPHA;
	case D3D12_BLEND_DEST_COLOR: return D3D12_BLEND_DEST_ALPHA;
	case D3D12_BLEND_INV_DEST_COLOR: return D3D12_BLEND_INV_DEST_ALPHA;
	default: return blend;
	}
}

ID3D12PipelineState* D3D12RenderDevice::GetPipeline(D3D12PipelineKey key)
{
	auto it = mPipelines.find(key.value);
	if (it != mPipelines.end())
		return it->second.Get();

	static const D3D12_BLEND blendStyles[] =
	{
		D3D12_BLEND_ZERO, D3D12_BLEND_ONE,
		D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA,
		D3D12_BLEND_SRC_COLOR, D3D12_BLEND_INV_SRC_COLOR,
		D3D12_BLEND_DEST_COLOR, D3D12_BLEND_INV_DEST_COLOR,
		D3D12_BLEND_DEST_ALPHA, D3D12_BLEND_INV_DEST_ALPHA,
	};
	static const D3D12_BLEND_OP blendOps[] =
	{
		D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_REV_SUBTRACT,
	};
	static const D3D12_STENCIL_OP stencilOps[] =
	{
		D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_INCR_SAT, D3D12_STENCIL_OP_DECR_SAT,
	};
	static const D3D12_PRIMITIVE_TOPOLOGY_TYPE topoTypes[] =
	{
		D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT, D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
	};

	const auto& format = mVertexFormats[key.vertexFormat];

	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
	desc.pRootSignature = mRootSignature.Get();
	auto vs = format.hasColor ? mVSColor : mVSNoColor;
	desc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
	desc.PS = { mPS->GetBufferPointer(), mPS->GetBufferSize() };
	desc.InputLayout = { format.elements.Data(), format.elements.Size() };
	desc.PrimitiveTopologyType = topoTypes[key.topologyType];

	D3D12_BLEND src = blendStyles[key.srcBlend];
	D3D12_BLEND dst = blendStyles[key.dstBlend];
	auto& rt = desc.BlendState.RenderTarget[0];
	rt.BlendEnable = !(src == D3D12_BLEND_ONE && dst == D3D12_BLEND_ZERO && key.blendOp <= 1);
	rt.SrcBlend = src;
	rt.DestBlend = dst;
	rt.BlendOp = blendOps[key.blendOp];
	rt.SrcBlendAlpha = ToAlphaBlend(src);
	rt.DestBlendAlpha = ToAlphaBlend(dst);
	rt.BlendOpAlpha = blendOps[key.blendOp];
	rt.RenderTargetWriteMask = (UINT8)key.colorMask;

	desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	desc.RasterizerState.DepthClipEnable = TRUE;

	static const D3D12_COMPARISON_FUNC depthFuncs[] =
	{
		D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS, D3D12_COMPARISON_FUNC_ALWAYS,
	};
	desc.DepthStencilState.DepthEnable = key.depthEnabled;
	desc.DepthStencilState.DepthWriteMask = (key.depthEnabled && !key.depthWriteOff) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
	desc.DepthStencilState.DepthFunc = depthFuncs[key.depthFunc];
	desc.DepthStencilState.StencilEnable = key.stencilEnabled;
	desc.DepthStencilState.StencilReadMask = 0xFF;
	desc.DepthStencilState.StencilWriteMask = 0xFF;
	D3D12_DEPTH_STENCILOP_DESC stencil = {};
	stencil.StencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
	stencil.StencilPassOp = stencilOps[key.stencilOp];
	stencil.StencilFailOp = D3D12_STENCIL_OP_KEEP;
	stencil.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
	desc.DepthStencilState.FrontFace = stencil;
	desc.DepthStencilState.BackFace = stencil;

	desc.SampleMask = UINT_MAX;
	desc.NumRenderTargets = 1;
	desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
	desc.SampleDesc.Count = 1;

	ComPtr<ID3D12PipelineState> pso;
	HRESULT hr = mDevice->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
	if (FAILED(hr))
	{
		Printf("D3D12: CreateGraphicsPipelineState failed (0x%08x)\n", (unsigned)hr);
		return nullptr;
	}
	auto result = pso.Get();
	mPipelines[key.value] = std::move(pso);
	return result;
}

//==========================================================================
//
// Resource helpers
//
//==========================================================================

void D3D12RenderDevice::DumpDebugMessages()
{
	if (!d3d12_debug) return;
		// The debug layer's complaints, into the log (no debugger attached).
		ComPtr<ID3D12InfoQueue> iq;
		if (SUCCEEDED(mDevice.As(&iq)))
		{
			const UINT64 n = iq->GetNumStoredMessages();
			for (UINT64 i = 0; i < n && i < 30; i++)
			{
				SIZE_T len = 0;
				iq->GetMessage(i, nullptr, &len);
				std::vector<char> buf(len);
				auto* m = (D3D12_MESSAGE*)buf.data();
				if (SUCCEEDED(iq->GetMessage(i, m, &len)) && m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING)
					Printf("D3D12 debug: %s\n", m->pDescription);
			}
			iq->ClearStoredMessages();
		}
	}

void D3D12RenderDevice::DeferRelease(ComPtr<ID3D12Resource> resource)
{
	mDeferredReleaseSets[mSlot].push_back(std::move(resource));
}

ComPtr<ID3D12Resource> D3D12RenderDevice::CreateUploadBuffer(size_t size, void** mapped, bool cpuCached)
{
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_UPLOAD;
	// The upload heap is write-combined: writing it is fast, reading it back is
	// uncached and some 20x slower. The engine's own buffers are read on the
	// CPU too - the ray tracer captures every draw from the vertex buffer -
	// so those live in cached system memory (what the GPU reads the same way,
	// over the bus). Measured on E4L1: the capture was 18 ms a frame, most of
	// it reading vertices.
	if (cpuCached)
	{
		heap.Type = D3D12_HEAP_TYPE_CUSTOM;
		heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
		heap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
	}

	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = size < 256 ? 256 : size;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	ComPtr<ID3D12Resource> resource;
	FatalIfFailed(mDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&resource)), "CreateCommittedResource (upload buffer)");
	if (mapped)
	{
		FatalIfFailed(resource->Map(0, nullptr, mapped), "Map");
	}
	return resource;
}

ComPtr<ID3D12Resource> D3D12RenderDevice::UploadTexture2D(int width, int height, DXGI_FORMAT format, const void* pixels)
{
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;

	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;

	ComPtr<ID3D12Resource> texture;
	FatalIfFailed(mDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)), "CreateCommittedResource (texture)");

	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
	UINT numRows;
	UINT64 rowSize, totalSize;
	mDevice->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &numRows, &rowSize, &totalSize);

	void* mapped = nullptr;
	auto staging = CreateUploadBuffer((size_t)totalSize, &mapped);
	const uint8_t* src = (const uint8_t*)pixels;
	uint8_t* dst = (uint8_t*)mapped;
	for (UINT row = 0; row < numRows; row++)
	{
		memcpy(dst + row * footprint.Footprint.RowPitch, src + row * rowSize, (size_t)rowSize);
	}

	mUploadAllocator->Reset();
	mUploadList->Reset(mUploadAllocator.Get(), nullptr);

	D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
	dstLoc.pResource = texture.Get();
	dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
	srcLoc.pResource = staging.Get();
	srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	srcLoc.PlacedFootprint = footprint;
	mUploadList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = texture.Get();
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	mUploadList->ResourceBarrier(1, &barrier);
	mUploadList->Close();

	ID3D12CommandList* lists[] = { mUploadList.Get() };
	mQueue->ExecuteCommandLists(1, lists);
	WaitForGpu();

	return texture;
}

int D3D12RenderDevice::AllocSrvSlot()
{
	if (mFreeSrvSlots.Size() > 0)
	{
		int slot = mFreeSrvSlots.Last();
		mFreeSrvSlots.Pop();
		return slot;
	}
	if (mNextSrvSlot >= CpuSrvCapacity)
	{
		I_FatalError("D3D12: out of SRV descriptor slots");
	}
	return mNextSrvSlot++;
}

int D3D12RenderDevice::AllocContiguousSrvSlots(int count)
{
	if (mNextSrvSlot + count > CpuSrvCapacity)
	{
		I_FatalError("D3D12: out of SRV descriptor slots");
	}
	int slot = mNextSrvSlot;
	mNextSrvSlot += count;
	return slot;
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12RenderDevice::GpuHeapCpuHandle(int slot) const
{
	D3D12_CPU_DESCRIPTOR_HANDLE handle = mGpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
	handle.ptr += (SIZE_T)slot * mSrvDescriptorSize;
	return handle;
}

D3D12_GPU_DESCRIPTOR_HANDLE D3D12RenderDevice::GpuHeapGpuHandle(int slot) const
{
	D3D12_GPU_DESCRIPTOR_HANDLE handle = mGpuSrvHeap->GetGPUDescriptorHandleForHeapStart();
	handle.ptr += (UINT64)slot * mSrvDescriptorSize;
	return handle;
}

void D3D12RenderDevice::MirrorSrvToGpuHeap(int slot)
{
	mDevice->CopyDescriptorsSimple(1, GpuHeapCpuHandle(slot), SrvCpuHandle(slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
}

void D3D12RenderDevice::RebindDescriptorHeaps()
{
	ID3D12DescriptorHeap* heaps[] = { mGpuSrvHeap.Get() };
	mCmdList->SetDescriptorHeaps(1, heaps);
}

void D3D12RenderDevice::FreeSrvSlot(int slot)
{
	if (slot >= 0) mFreeSrvSlots.Push(slot);
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12RenderDevice::SrvCpuHandle(int slot) const
{
	D3D12_CPU_DESCRIPTOR_HANDLE handle = mCpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
	handle.ptr += (SIZE_T)slot * mSrvDescriptorSize;
	return handle;
}

D3D12_GPU_DESCRIPTOR_HANDLE D3D12RenderDevice::BindSrvForDraw(D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle)
{
	// The ring lives above the persistent (bindless) region.
	const UINT half = (GpuSrvCapacity - CpuSrvCapacity) / kFrameSlots;
	const UINT ringStart = CpuSrvCapacity + half * (UINT)mSlot;
	if (mGpuSrvCursor < ringStart || mGpuSrvCursor >= ringStart + half)
	{
		mGpuSrvCursor = ringStart;
	}
	D3D12_CPU_DESCRIPTOR_HANDLE dst = mGpuSrvHeap->GetCPUDescriptorHandleForHeapStart();
	dst.ptr += (SIZE_T)mGpuSrvCursor * mSrvDescriptorSize;
	mDevice->CopyDescriptorsSimple(1, dst, cpuHandle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

	D3D12_GPU_DESCRIPTOR_HANDLE gpu = mGpuSrvHeap->GetGPUDescriptorHandleForHeapStart();
	gpu.ptr += (UINT64)mGpuSrvCursor * mSrvDescriptorSize;
	mGpuSrvCursor++;
	return gpu;
}

D3D12_GPU_VIRTUAL_ADDRESS D3D12RenderDevice::AllocConstants(const void* data, size_t size)
{
	size_t alignedSize = (size + 255) & ~(size_t)255;

	while (mCurrentConstantPage < mConstantPageSets[mSlot].size() &&
		mConstantPageSets[mSlot][mCurrentConstantPage].used + alignedSize > mConstantPageSets[mSlot][mCurrentConstantPage].size)
	{
		mCurrentConstantPage++;
	}
	if (mCurrentConstantPage >= mConstantPageSets[mSlot].size())
	{
		ConstantPage page;
		page.size = 1024 * 1024;
		page.resource = CreateUploadBuffer(page.size, (void**)&page.mapped);
		mConstantPageSets[mSlot].push_back(std::move(page));
	}

	auto& page = mConstantPageSets[mSlot][mCurrentConstantPage];
	size_t offset = page.used;
	memcpy(page.mapped + offset, data, size);
	page.used += alignedSize;
	return page.resource->GetGPUVirtualAddress() + offset;
}

void D3D12RenderDevice::CreateWhiteTexture()
{
	const uint32_t white = 0xFFFFFFFF;
	mWhiteTexture = UploadTexture2D(1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, &white);
	mWhiteSrvSlot = AllocSrvSlot();

	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	mDevice->CreateShaderResourceView(mWhiteTexture.Get(), &srv, SrvCpuHandle(mWhiteSrvSlot));
	MirrorSrvToGpuHeap(mWhiteSrvSlot);
}

//==========================================================================
//
// Frame lifecycle
//
//==========================================================================

void D3D12RenderDevice::EnsureFrameStarted()
{
	if (!mFrameStarted)
		StartFrame();
}

void D3D12RenderDevice::StartFrame()
{
	int clientWidth = GetClientWidth();
	int clientHeight = GetClientHeight();
	if (clientWidth > 0 && clientHeight > 0 && (clientWidth != mSwapWidth || clientHeight != mSwapHeight))
		ResizeSwapChain(clientWidth, clientHeight);

	SetViewportRects(nullptr);

	// Frames in flight: this frame takes the next slot, and waits only for the
	// frame that used that slot before - with two slots the GPU is still
	// drawing the previous frame while this one is built. Its command
	// allocator, constants, descriptor ring and deferred releases are that
	// slot's (see Update).
	{
		const double t0 = I_msTimeF();
		const int slots = std::clamp((int)d3d12_frames_in_flight, 1, kFrameSlots);
		mSlot = (mSlot + 1) % slots;
		if (mFence->GetCompletedValue() < mSlotFence[mSlot])
		{
			mFence->SetEventOnCompletion(mSlotFence[mSlot], mFenceEvent);
			WaitForSingleObject(mFenceEvent, INFINITE);
		}
		const double t1 = I_msTimeF();
		auto ema = [](float& v, float x) { v = v > 0 ? v * 0.9f + x * 0.1f : x; };
		ema(mStatWaitMs, (float)(t1 - t0));
		if (mStatFrameEnd > 0) ema(mStatBetweenMs, (float)(t0 - mStatFrameEnd));
		mStatFrameStart = t1;
	}
	mDeferredReleaseSets[mSlot].clear();

	mCmdAllocators[mSlot]->Reset();
	mCmdList->Reset(mCmdAllocators[mSlot].Get(), nullptr);
	mFrameIndex = mSwapChain->GetCurrentBackBufferIndex();

	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = mBackBuffers[mFrameIndex].Get();
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
	mCmdList->ResourceBarrier(1, &barrier);

	D3D12_CPU_DESCRIPTOR_HANDLE rtv = mRtvHeap->GetCPUDescriptorHandleForHeapStart();
	rtv.ptr += mFrameIndex * mRtvDescriptorSize;
	D3D12_CPU_DESCRIPTOR_HANDLE dsv = mDsvHeap->GetCPUDescriptorHandleForHeapStart();

	const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	mCmdList->ClearRenderTargetView(rtv, clearColor, 0, nullptr);
	mCmdList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
	mCmdList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);

	D3D12_VIEWPORT viewport = { 0.0f, 0.0f, (float)mSwapWidth, (float)mSwapHeight, 0.0f, 1.0f };
	mCmdList->RSSetViewports(1, &viewport);
	D3D12_RECT scissor = { 0, 0, mSwapWidth, mSwapHeight };
	mCmdList->RSSetScissorRects(1, &scissor);

	mCmdList->SetGraphicsRootSignature(mRootSignature.Get());
	ID3D12DescriptorHeap* heaps[] = { mGpuSrvHeap.Get() };
	mCmdList->SetDescriptorHeaps(1, heaps);

	mGpuSrvCursor = CpuSrvCapacity + (GpuSrvCapacity - CpuSrvCapacity) / kFrameSlots * (UINT)mSlot;
	mCurrentConstantPage = 0;
	for (auto& page : mConstantPageSets[mSlot])
		page.used = 0;

	if (mRaytracer)
		mRaytracer->BeginFrame();

	mFrameStarted = true;
}

bool D3D12RenderDevice::RTActive()
{
	if (!d3d12_rt || !mRaytracer) return false;
	return mRaytracer->Init();
}

void D3D12RenderDevice::PostProcessScene(bool swscene, int fixedcm, float flash, const std::function<void()>& afterBloomDrawEndScene2D)
{
	if (RTActive())
		mRaytracer->DispatchAndComposite();
	if (afterBloomDrawEndScene2D) afterBloomDrawEndScene2D();
}

void D3D12RenderDevice::ClearDepthStencilNow(bool depth, bool stencil)
{
	if (!mFrameStarted || (!depth && !stencil)) return;
	D3D12_CLEAR_FLAGS flags = (D3D12_CLEAR_FLAGS)0;
	if (depth) flags |= D3D12_CLEAR_FLAG_DEPTH;
	if (stencil) flags |= D3D12_CLEAR_FLAG_STENCIL;
	D3D12_CPU_DESCRIPTOR_HANDLE dsv = mDsvHeap->GetCPUDescriptorHandleForHeapStart();
	mCmdList->ClearDepthStencilView(dsv, flags, 1.0f, 0, 0, nullptr);
}

void D3D12RenderDevice::BeginFrame()
{
	EnsureFrameStarted();
}

void D3D12RenderDevice::Draw2D()
{
	::Draw2D(twod, *mRenderState);
}

void D3D12RenderDevice::Update()
{
	EnsureFrameStarted();

	RTXEditor_Tick(this);	// the editor panel itself is ImGui, rendered below

	Draw2D();
	twod->Clear();
	RTXEditor_RenderUI(this);

	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = mBackBuffers[mFrameIndex].Get();
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
	mCmdList->ResourceBarrier(1, &barrier);
	mCmdList->Close();

	ID3D12CommandList* lists[] = { mCmdList.Get() };
	mQueue->ExecuteCommandLists(1, lists);
	DumpDebugMessages();

	FPSLimit();	// vid_maxfps; the GL and Vulkan backends call it too
	if (!AppActive && d3d12_background_fps > 0)	// a window nobody is playing in, such as the review game
	{
		static double last = 0;
		const double wait = last + 1000.0 / d3d12_background_fps - I_msTimeF();
		if (wait > 0) Sleep((DWORD)wait);
		last = I_msTimeF();
	}
	const double tp = I_msTimeF();
	HRESULT hr = mSwapChain->Present(mVSync ? 1 : 0, (!mVSync && mTearing) ? DXGI_PRESENT_ALLOW_TEARING : 0);
	{
		const double te = I_msTimeF();
		auto ema = [](float& v, float x) { v = v > 0 ? v * 0.9f + x * 0.1f : x; };
		ema(mStatPresentMs, (float)(te - tp));
		if (mStatFrameStart > 0) ema(mStatCpuMs, (float)(tp - mStatFrameStart));
		mStatFrameEnd = te;
		mStatOccluded = hr == DXGI_STATUS_OCCLUDED;
	}
	if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
		I_FatalError("D3D12: device removed (0x%08x)", (unsigned)mDevice->GetDeviceRemovedReason());

	// Not waited for here: the GPU finishes this frame while the CPU builds
	// the next one. Its slot is free again once this fence value is reached.
	mFenceValue++;
	mQueue->Signal(mFence.Get(), mFenceValue);
	mSlotFence[mSlot] = mFenceValue;
	mFrameStarted = false;

	Super::Update();
}

//==========================================================================
//
// DFrameBuffer interface
//
//==========================================================================

void D3D12RenderDevice::InitializeState()
{
	static bool first = true;
	if (first)
	{
		PrintStartupLog();
		first = false;
	}

	// Persistently mapped buffers, same contract the Vulkan backend advertises.
	hwcaps = RFL_BUFFER_STORAGE;
	glslversion = 4.50f;
	uniformblockalignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
	maxuniformblock = 65536;

	mRenderState.reset(new D3D12RenderState(this));
	mRaytracer.reset(new D3D12Raytracer(this));

	mVertexData = new FFlatVertexBuffer(GetWidth(), GetHeight());
	mSkyData = new FSkyVertexBuffer;
	mViewpoints = new HWViewpointBuffer;
	mLights = new FLightBuffer();
	mBones = new BoneBuffer();

	SetVSync(vid_vsync);
}

void D3D12RenderDevice::PrintStartupLog()
{
	Printf("Direct3D 12 device: %s\n", mAdapterName.GetChars());
	Printf("Feature level: %s\n", mFeatureLevel == D3D_FEATURE_LEVEL_12_1 ? "12_1" : "12_0");
	const char* tier =
		mRaytracingTier >= D3D12_RAYTRACING_TIER_1_1 ? "1.1" :
		mRaytracingTier >= D3D12_RAYTRACING_TIER_1_0 ? "1.0" : "not supported";
	Printf("DXR raytracing tier: %s\n", tier);

	DXGI_ADAPTER_DESC1 desc;
	mAdapter->GetDesc1(&desc);
	Printf("Dedicated video memory: %llu MB\n", (unsigned long long)(desc.DedicatedVideoMemory >> 20));
}

FRenderState* D3D12RenderDevice::RenderState()
{
	return mRenderState.get();
}

const char* D3D12RenderDevice::DeviceName() const
{
	return mAdapterName.GetChars();
}

void D3D12RenderDevice::SetVSync(bool vsync)
{
	mVSync = vsync;
}

IHardwareTexture* D3D12RenderDevice::CreateHardwareTexture(int numchannels)
{
	return new D3D12HardwareTexture(this, numchannels);
}

IVertexBuffer* D3D12RenderDevice::CreateVertexBuffer()
{
	return new D3D12VertexBuffer(this);
}

IIndexBuffer* D3D12RenderDevice::CreateIndexBuffer()
{
	return new D3D12IndexBuffer(this);
}

IDataBuffer* D3D12RenderDevice::CreateDataBuffer(int bindingpoint, bool ssbo, bool needsresize)
{
	return new D3D12DataBuffer(this, bindingpoint);
}

//==========================================================================
//
// Screenshot readback.
//
// There was no D3D12 implementation of this at all: the base class returns an
// empty TArray, screenshot.cpp took .Data() from it and handed the null to
// WritePNGfile, and the `screenshot` console command took the process down
// with an access violation reading address 0. On this backend that command has
// never worked.
//
// Worth having beyond fixing the crash. Frames were being captured with
// PrintWindow, which a fullscreen window stops serving the moment it is not
// the foreground - so every measurement needed the game windowed and in front,
// which is neither how the game is played nor something to demand of someone
// while they are using their machine. This reads the back buffer through the
// GPU and does not care what has focus.
//
// Called after Present, so mFrameIndex still names the buffer just shown and
// it is in PRESENT state.
//
//==========================================================================

TArray<uint8_t> D3D12RenderDevice::GetScreenshotBuffer(int& pitch, ESSType& color_type, float& gamma)
{
	TArray<uint8_t> out;
	pitch = 0;
	color_type = SS_RGB;
	gamma = 1.0f;

	ID3D12Resource* src = mBackBuffers[mFrameIndex].Get();
	if (!mDevice || !mQueue || !src) return out;

	const D3D12_RESOURCE_DESC desc = src->GetDesc();
	const int w = (int)desc.Width, h = (int)desc.Height;
	if (w <= 0 || h <= 0) return out;

	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
	UINT64 rowBytes = 0, total = 0;
	UINT rows = 0;
	mDevice->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowBytes, &total);

	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC bufDesc = {};
	bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bufDesc.Width = total;
	bufDesc.Height = 1;
	bufDesc.DepthOrArraySize = 1;
	bufDesc.MipLevels = 1;
	bufDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufDesc.SampleDesc.Count = 1;
	bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	Microsoft::WRL::ComPtr<ID3D12Resource> readback;
	if (FAILED(mDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufDesc,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))))
		return out;

	// Its own allocator and list: the frame's list is closed and already
	// submitted by the time this runs.
	Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
	if (FAILED(mDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))))
		return out;
	if (FAILED(mDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
		IID_PPV_ARGS(&list))))
		return out;

	auto barrier = [&](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
	{
		D3D12_RESOURCE_BARRIER b = {};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = src;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = before;
		b.Transition.StateAfter = after;
		list->ResourceBarrier(1, &b);
	};
	barrier(D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);

	D3D12_TEXTURE_COPY_LOCATION dst = {};
	dst.pResource = readback.Get();
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dst.PlacedFootprint = fp;
	D3D12_TEXTURE_COPY_LOCATION from = {};
	from.pResource = src;
	from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	from.SubresourceIndex = 0;
	list->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);

	barrier(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
	list->Close();

	ID3D12CommandList* lists[] = { list.Get() };
	mQueue->ExecuteCommandLists(1, lists);
	WaitForGpu();

	void* mapped = nullptr;
	D3D12_RANGE readRange = { 0, (SIZE_T)total };
	if (FAILED(readback->Map(0, &readRange, &mapped)) || !mapped) return out;

	// PNG wants rows top-down and three bytes a pixel; the swap chain is BGRA
	// and padded to the copy alignment, so neither the order nor the stride
	// carries over.
	out.Resize(w * h * 3);
	const bool bgr = desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM
		|| desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
	for (int y = 0; y < h; y++)
	{
		const uint8_t* srow = (const uint8_t*)mapped + (size_t)y * fp.Footprint.RowPitch;
		uint8_t* drow = &out[(size_t)y * w * 3];
		for (int x = 0; x < w; x++)
		{
			const uint8_t* p = srow + (size_t)x * 4;
			drow[x * 3 + 0] = bgr ? p[2] : p[0];
			drow[x * 3 + 1] = p[1];
			drow[x * 3 + 2] = bgr ? p[0] : p[2];
		}
	}
	D3D12_RANGE noWrite = { 0, 0 };
	readback->Unmap(0, &noWrite);

	pitch = w * 3;
	color_type = SS_RGB;
	return out;
}
