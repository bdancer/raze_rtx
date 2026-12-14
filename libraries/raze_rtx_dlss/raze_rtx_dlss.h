/*
** raze_rtx_dlss.h
**
** NVIDIA DLSS Ray Reconstruction (denoise + upscale in one pass) behind a
** small C interface, so a program can use it without linking NVIDIA's SDK.
** MIT license, see LICENSE.txt. Not thread safe: call it from the render thread.
*/
#pragma once

#include <d3d12.h>

#define RAZE_RTX_DLSS_VERSION 1		// raise it with any change below

#ifdef RAZE_RTX_DLSS_BUILD
#define RAZE_RTX_DLSS_API extern "C" __declspec(dllexport)
#else
#define RAZE_RTX_DLSS_API extern "C"
#endif

struct RazeRtxDlss;		// opaque

struct RazeRtxDlssHost
{
	int version;						// RAZE_RTX_DLSS_VERSION
	ID3D12Device* device;
	const wchar_t* dataPath;			// a folder NGX may write to
	void* user;							// passed to the two below
	void (*log)(void* user, const char* text);	// one line, newline included
	void (*waitForGpu)(void* user);		// returns when the GPU is done with every submitted command
};

struct RazeRtxDlssInputs
{
	ID3D12Resource* color;				// noisy HDR radiance (render res)
	ID3D12Resource* output;				// denoised HDR (target res, UAV state)
	ID3D12Resource* depth;				// linear view depth R32F
	ID3D12Resource* motion;				// motion vectors RG16F, pixels, prev-cur
	ID3D12Resource* diffuseAlbedo;
	ID3D12Resource* specularAlbedo;
	ID3D12Resource* normals;			// world space
	ID3D12Resource* roughness;
	float jitterX, jitterY;				// render pixel space
	int renderW, renderH;
	int reset;							// the image is unrelated to the last one
	float frameTimeMs;
	float* worldToView;					// float[16]
	float* viewToClip;					// float[16]
};

enum { RAZE_RTX_DLSS_FAILED = 0, RAZE_RTX_DLSS_OK = 1, RAZE_RTX_DLSS_OK_RESET = 2 };

// Null when this machine has no Ray Reconstruction (the log says why) or the
// version differs.
typedef RazeRtxDlss* (*RazeRtxDlssCreateFn)(const RazeRtxDlssHost* host);

// (Re)creates the feature when target size, quality or model changed.
// quality: 0 MaxQuality, 1 Balanced, 2 MaxPerf, 3 UltraPerf, 4 DLAA.
// preset: 0 driver default, 4 D, 5 E, 6 F. Returns 0 if NGX refused these
// settings, now or before; otherwise 1 and the render resolution.
typedef int (*RazeRtxDlssEnsureFn)(RazeRtxDlss* dlss, ID3D12GraphicsCommandList* cmdlist,
	int targetW, int targetH, int quality, int preset, int* renderW, int* renderH);

// One of the enum above. OK_RESET: the history was dropped for this frame.
typedef int (*RazeRtxDlssEvaluateFn)(RazeRtxDlss* dlss, ID3D12GraphicsCommandList* cmdlist,
	const RazeRtxDlssInputs* in);

// The GPU must be done with the feature.
typedef void (*RazeRtxDlssDestroyFn)(RazeRtxDlss* dlss);

// Exported as RazeRtxDlss_Create, _Ensure, _Evaluate and _Destroy.
