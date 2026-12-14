/*
** d3d12_dlss.cpp
**
** Loads raze_rtx_dlss.dll, which holds everything that touches NVIDIA's SDK.
** Without it the renderer falls back to accumulation.
*/

#include "d3d12_dlss.h"
#include "d3d12_renderdevice.h"

#include "printf.h"
#include "cmdlib.h"
#include "c_cvars.h"
#include "zstring.h"

// Which Ray Reconstruction model to ask for: 0 driver default, 4 D, 5 E,
// 6 F (RR2, new in SDK 310.9.1).
//
// E rather than the driver default, which measured ~10% darker with less
// retained detail on this game's dark interiors - the same measurement at two
// viewpoints, with the default repeated afterwards as a control and returning
// to within 0.3%. The driver default now resolves to F, so leaving this at 0
// means quietly taking that loss.
//
// Ray Reconstruction is our denoiser, not a finishing pass over an already
// clean image, so what it discards is gone. In a scene lit only by a night sky
// and a few distant windows, 10% of the light is the difference between a
// visible wall and a black one.
CVAR(Int, d3d12_dlss_rr_preset, 5, CVAR_ARCHIVE)

bool D3D12DLSS::Init()
{
	if (mInitTried) return mDlss != nullptr;
	mInitTried = true;

	// By its full path: never whatever the search order finds first.
	HMODULE dll = LoadLibraryExW(WideString((progdir + "raze_rtx_dlss.dll").GetChars()).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!dll)
	{
		Printf("DLSS: no raze_rtx_dlss.dll beside the game (error %u)\n", (unsigned)GetLastError());
		return false;
	}
	auto create = (RazeRtxDlssCreateFn)GetProcAddress(dll, "RazeRtxDlss_Create");
	mEnsure = (RazeRtxDlssEnsureFn)GetProcAddress(dll, "RazeRtxDlss_Ensure");
	mEvaluate = (RazeRtxDlssEvaluateFn)GetProcAddress(dll, "RazeRtxDlss_Evaluate");
	mDestroy = (RazeRtxDlssDestroyFn)GetProcAddress(dll, "RazeRtxDlss_Destroy");
	if (!create || !mEnsure || !mEvaluate || !mDestroy)
	{
		Printf("DLSS: raze_rtx_dlss.dll is not the one for this build\n");
		return false;
	}

	const std::wstring path = WideString(progdir.GetChars());
	RazeRtxDlssHost host = {};
	host.version = RAZE_RTX_DLSS_VERSION;
	host.device = mDevice->GetDevice();
	host.dataPath = path.c_str();
	host.user = mDevice;
	host.log = [](void*, const char* text) { Printf("%s", text); };
	host.waitForGpu = [](void* device) { ((D3D12RenderDevice*)device)->WaitForGpu(); };
	mDlss = create(&host);
	if (!mDlss) Printf("DLSS: off, the picture will be noisy while it moves\n");
	return mDlss != nullptr;
}

bool D3D12DLSS::EnsureFeature(ID3D12GraphicsCommandList* cmdlist, int targetW, int targetH, int quality,
	int& renderW, int& renderH)
{
	return Init() && mEnsure(mDlss, cmdlist, targetW, targetH, quality, d3d12_dlss_rr_preset, &renderW, &renderH);
}

bool D3D12DLSS::Evaluate(ID3D12GraphicsCommandList* cmdlist, const EvalInputs& in)
{
	if (!mDlss) return false;
	const int result = mEvaluate(mDlss, cmdlist, &in);
	if (result == RAZE_RTX_DLSS_FAILED) return false;
	mEvaluations++;
	if (result == RAZE_RTX_DLSS_OK_RESET) mResets++;
	return true;
}

void D3D12DLSS::Shutdown()
{
	if (mDlss) mDestroy(mDlss);
	mDlss = nullptr;
	mInitTried = false;
}
