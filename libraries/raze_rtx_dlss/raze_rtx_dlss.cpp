/*
** raze_rtx_dlss.cpp
**
** NVIDIA NGX / DLSS Ray Reconstruction behind raze_rtx_dlss.h.
** MIT license, see LICENSE.txt. NVIDIA's SDK has its own license.
*/

#include "raze_rtx_dlss.h"

#include <cstdarg>
#include <cstdio>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>
#include <nvsdk_ngx_defs_dlssd.h>
#include <nvsdk_ngx_params_dlssd.h>
#include <nvsdk_ngx_helpers_dlssd.h>

// Minted for this project. NGX keys its per-application settings, over-the-air
// models and deny list on it, so it must stay the same across releases and must
// not be copied from a sample - which is what the old numeric id was.
static const char kNgxProjectId[] = "6e0b7c52-93d4-4f1a-8a27-c1d5f06b3e94";

struct RazeRtxDlss
{
	ID3D12Device* device = nullptr;
	void* user = nullptr;
	void (*log)(void*, const char*) = nullptr;
	void (*waitForGpu)(void*) = nullptr;
	NVSDK_NGX_Parameter* params = nullptr;
	NVSDK_NGX_Handle* feature = nullptr;
	bool failed = false;			// NGX refused the settings below; do not retry them
	bool historyStale = false;		// a new feature has no history to keep
	int targetW = 0;
	int targetH = 0;
	int quality = -1;
	int preset = -1;
	int renderW = 0;
	int renderH = 0;
};

static void Log(RazeRtxDlss* d, const char* format, ...)
{
	char text[512];
	va_list args;
	va_start(args, format);
	vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	d->log(d->user, text);
}

RAZE_RTX_DLSS_API void RazeRtxDlss_Destroy(RazeRtxDlss* d)
{
	if (!d) return;
	if (d->feature) NVSDK_NGX_D3D12_ReleaseFeature(d->feature);
	if (d->params) NVSDK_NGX_D3D12_DestroyParameters(d->params);
	NVSDK_NGX_D3D12_Shutdown1(d->device);
	delete d;
}

static RazeRtxDlss* Fail(RazeRtxDlss* d)
{
	RazeRtxDlss_Destroy(d);
	return nullptr;
}

RAZE_RTX_DLSS_API RazeRtxDlss* RazeRtxDlss_Create(const RazeRtxDlssHost* host)
{
	if (host->version != RAZE_RTX_DLSS_VERSION) return nullptr;
	auto d = new RazeRtxDlss;
	d->device = host->device;
	d->user = host->user;
	d->log = host->log;
	d->waitForGpu = host->waitForGpu;

	NVSDK_NGX_Result result = NVSDK_NGX_D3D12_Init_with_ProjectID(kNgxProjectId,
		NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", host->dataPath, host->device);
	if (NVSDK_NGX_FAILED(result))
	{
		Log(d, "DLSS: NGX init failed: %ls (0x%08x)\n", GetNGXResultAsString(result), (unsigned)result);
		return Fail(d);
	}

	NVSDK_NGX_Parameter* params = nullptr;
	result = NVSDK_NGX_D3D12_GetCapabilityParameters(&params);
	if (NVSDK_NGX_FAILED(result) || !params)
	{
		Log(d, "DLSS: no capability parameters (0x%08x)\n", (unsigned)result);
		return Fail(d);
	}
	d->params = params;

	int rrAvailable = 0;
	params->Get(NVSDK_NGX_Parameter_SuperSamplingDenoising_Available, &rrAvailable);
	if (!rrAvailable)
	{
		int needsDriver = 0, why = 0;
		params->Get(NVSDK_NGX_Parameter_SuperSamplingDenoising_NeedsUpdatedDriver, &needsDriver);
		params->Get(NVSDK_NGX_Parameter_SuperSamplingDenoising_FeatureInitResult, &why);
		Log(d, "DLSS: Ray Reconstruction unavailable%s: %ls\n", needsDriver ? " (driver update required)" : "",
			GetNGXResultAsString((NVSDK_NGX_Result)why));
		return Fail(d);
	}

	Log(d, "DLSS: Ray Reconstruction available\n");
	return d;
}

static NVSDK_NGX_RayReconstruction_Hint_Render_Preset PresetHint(int preset)
{
	switch (preset)
	{
	case 4: return NVSDK_NGX_RayReconstruction_Hint_Render_Preset_D;
	case 5: return NVSDK_NGX_RayReconstruction_Hint_Render_Preset_E;
	case 6: return NVSDK_NGX_RayReconstruction_Hint_Render_Preset_F;
	default: return NVSDK_NGX_RayReconstruction_Hint_Render_Preset_Default;
	}
}

RAZE_RTX_DLSS_API int RazeRtxDlss_Ensure(RazeRtxDlss* d, ID3D12GraphicsCommandList* cmdlist,
	int targetW, int targetH, int quality, int preset, int* renderW, int* renderH)
{
	const bool sameSettings = targetW == d->targetW && targetH == d->targetH
		&& quality == d->quality && preset == d->preset;
	// A refusal is an answer: the renderer falls back to accumulation until the
	// settings change, rather than asking NGX again every frame.
	if (sameSettings && d->failed) return 0;
	if (sameSettings && d->feature)
	{
		*renderW = d->renderW;
		*renderH = d->renderH;
		return 1;
	}
	d->targetW = targetW;
	d->targetH = targetH;
	d->quality = quality;
	d->preset = preset;
	d->failed = true;		// until the feature below exists

	auto params = d->params;
	if (d->feature)
	{
		// Wait for the GPU before letting go of it. The assumption that frames
		// were already synchronised here did not hold: the previous frame's
		// Evaluate can still be in flight, and releasing a feature out from
		// under it takes the device down - not as an exception the crash
		// handler can catch, but as a removed device, so the process simply
		// vanishes. Recreation is rare (resolution, quality or model change),
		// so the stall costs nothing that matters.
		d->waitForGpu(d->user);
		NVSDK_NGX_D3D12_ReleaseFeature(d->feature);
		d->feature = nullptr;
	}

	static const NVSDK_NGX_PerfQuality_Value qualities[] =
	{
		NVSDK_NGX_PerfQuality_Value_MaxQuality,
		NVSDK_NGX_PerfQuality_Value_Balanced,
		NVSDK_NGX_PerfQuality_Value_MaxPerf,
		NVSDK_NGX_PerfQuality_Value_UltraPerformance,
		NVSDK_NGX_PerfQuality_Value_DLAA,
	};
	auto perfQuality = qualities[quality < 0 ? 0 : (quality > 4 ? 4 : quality)];

	// The hint is read while the feature is created, and the optimal settings
	// query below is part of that handshake, so it has to be set first. Every
	// quality mode gets the same value: the mode is chosen elsewhere, and a
	// model that silently changed with it would make any comparison between
	// quality levels meaningless.
	const auto hint = PresetHint(preset);
	NVSDK_NGX_Parameter_SetUI(params, NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_DLAA, hint);
	NVSDK_NGX_Parameter_SetUI(params, NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Quality, hint);
	NVSDK_NGX_Parameter_SetUI(params, NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Balanced, hint);
	NVSDK_NGX_Parameter_SetUI(params, NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Performance, hint);
	NVSDK_NGX_Parameter_SetUI(params, NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_UltraPerformance, hint);
	NVSDK_NGX_Parameter_SetUI(params, NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_UltraQuality, hint);

	unsigned int optW = 0, optH = 0, maxW, maxH, minW, minH;
	float sharpness = 0;
	NVSDK_NGX_Result result = NGX_DLSSD_GET_OPTIMAL_SETTINGS(params, targetW, targetH, perfQuality,
		&optW, &optH, &maxW, &maxH, &minW, &minH, &sharpness);
	if (NVSDK_NGX_FAILED(result) || optW == 0 || optH == 0)
	{
		Log(d, "DLSS: optimal settings failed: %ls\n", GetNGXResultAsString(result));
		return 0;
	}

	NVSDK_NGX_DLSSD_Create_Params createParams = {};
	createParams.InDenoiseMode = NVSDK_NGX_DLSS_Denoise_Mode_DLUnified;
	createParams.InRoughnessMode = NVSDK_NGX_DLSS_Roughness_Mode_Unpacked;
	createParams.InUseHWDepth = NVSDK_NGX_DLSS_Depth_Type_Linear;
	createParams.InWidth = optW;
	createParams.InHeight = optH;
	createParams.InTargetWidth = targetW;
	createParams.InTargetHeight = targetH;
	createParams.InPerfQualityValue = perfQuality;
	// No exposure flags: RR does not support exposure or auto-exposure
	// (DLSS-RR Integration Guide 3.7).
	createParams.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR
		| NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;

	NVSDK_NGX_Handle* handle = nullptr;
	result = NGX_D3D12_CREATE_DLSSD_EXT(cmdlist, 1, 1, &handle, params, &createParams);
	if (NVSDK_NGX_FAILED(result) || !handle)
	{
		Log(d, "DLSS: feature creation failed: %ls\n", GetNGXResultAsString(result));
		return 0;
	}

	d->feature = handle;
	d->failed = false;
	d->historyStale = true;
	d->renderW = (int)optW;
	d->renderH = (int)optH;
	*renderW = d->renderW;
	*renderH = d->renderH;
	Log(d, "DLSS: Ray Reconstruction %dx%d -> %dx%d, preset %s\n", *renderW, *renderH, targetW, targetH,
		preset == 4 ? "D" : preset == 5 ? "E" : preset == 6 ? "F (RR2)" : "driver default");
	return 1;
}

RAZE_RTX_DLSS_API int RazeRtxDlss_Evaluate(RazeRtxDlss* d, ID3D12GraphicsCommandList* cmdlist,
	const RazeRtxDlssInputs* in)
{
	if (!d->feature) return RAZE_RTX_DLSS_FAILED;

	NVSDK_NGX_D3D12_DLSSD_Eval_Params eval = {};
	eval.pInColor = in->color;
	eval.pInOutput = in->output;
	eval.pInDepth = in->depth;
	eval.pInMotionVectors = in->motion;
	eval.pInDiffuseAlbedo = in->diffuseAlbedo;
	eval.pInSpecularAlbedo = in->specularAlbedo;
	eval.pInNormals = in->normals;
	eval.pInRoughness = in->roughness;
	eval.InJitterOffsetX = in->jitterX;
	eval.InJitterOffsetY = in->jitterY;
	eval.InRenderSubrectDimensions = { (unsigned)in->renderW, (unsigned)in->renderH };
	eval.InReset = (in->reset || d->historyStale) ? 1 : 0;
	eval.InMVScaleX = 1.0f;
	eval.InMVScaleY = 1.0f;
	eval.pInWorldToViewMatrix = in->worldToView;
	eval.pInViewToClipMatrix = in->viewToClip;
	eval.InFrameTimeDeltaInMsec = in->frameTimeMs;

	NVSDK_NGX_Result result = NGX_D3D12_EVALUATE_DLSSD_EXT(cmdlist, d->feature,
		d->params, &eval);
	if (NVSDK_NGX_FAILED(result))
	{
		// Stop here rather than leave a frozen image on screen: the next frame
		// sees d->failed and the renderer takes over with accumulation.
		Log(d, "DLSS: evaluate failed: %ls\n", GetNGXResultAsString(result));
		d->failed = true;
		return RAZE_RTX_DLSS_FAILED;
	}
	d->historyStale = false;
	return eval.InReset ? RAZE_RTX_DLSS_OK_RESET : RAZE_RTX_DLSS_OK;
}
