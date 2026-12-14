#pragma once

#include "../../../../libraries/raze_rtx_dlss/raze_rtx_dlss.h"

class D3D12RenderDevice;

// DLSS Ray Reconstruction (denoise + upscale in one pass), through
// raze_rtx_dlss.dll. See raze_rtx_dlss.h for what the parameters mean.

class D3D12DLSS
{
public:
	D3D12DLSS(D3D12RenderDevice* device) : mDevice(device) {}
	~D3D12DLSS() { Shutdown(); }

	// False if unavailable or refused; otherwise sets the render resolution.
	bool EnsureFeature(ID3D12GraphicsCommandList* cmdlist, int targetW, int targetH, int quality,
		int& renderW, int& renderH);

	using EvalInputs = RazeRtxDlssInputs;
	bool Evaluate(ID3D12GraphicsCommandList* cmdlist, const EvalInputs& in);

	unsigned Evaluations() const { return mEvaluations; }
	unsigned Resets() const { return mResets; }

private:
	bool Init();		// loads the DLL on first use
	void Shutdown();

	D3D12RenderDevice* mDevice;
	bool mInitTried = false;
	RazeRtxDlss* mDlss = nullptr;
	RazeRtxDlssEnsureFn mEnsure = nullptr;
	RazeRtxDlssEvaluateFn mEvaluate = nullptr;
	RazeRtxDlssDestroyFn mDestroy = nullptr;
	unsigned mEvaluations = 0;
	unsigned mResets = 0;
};
