/*
** d3d12_raytrace.cpp
**
** Per-frame scene capture + inline ray tracing (RayQuery compute) + composite.
** M2: capture -> BLAS/TLAS.  M3: primary rays.  M4: path tracing.
*/

#include <cstring>
#include <intrin.h>
#include <cstddef>
#include <cstdio>
#include <algorithm>
#include <cfloat>

#include "v_video.h"
#include "v_draw.h"
#include "v_font.h"
#include "v_text.h"
#include <map>
#include <set>
#include <array>
#include "printf.h"
#include "i_time.h"
#include "engineerrors.h"
#include "c_dispatch.h"
#include "cmdlib.h"
#include "stb_image.h"	// emission textures; the implementation is in stbtexture.cpp
#include "textures.h"
#include "texturemanager.h"
#include "hwrenderer/data/hw_viewpointuniforms.h"
#include "hwrenderer/data/hw_renderstate.h"

#include "d3d12_raytrace.h"
#include "skyboxtexture.h"
#include "filesystem.h"
#include "hw_surfaceid.h"
#include "d3d12_renderdevice.h"
#include "d3d12_dlss.h"

#include <d3dcompiler.h>
#include <dxcapi.h>
#include <DirectXMath.h>

#ifdef DrawText
#undef DrawText	// windows.h macro vs. the engine's DrawText
#endif

using Microsoft::WRL::ComPtr;
using namespace DirectX;

CVAR(Bool, d3d12_rt, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
// 0 path traced, 1 primary/albedo, 2 debug materials, 3 emissive-only,
// 4 shadow proxies, 5 GI only
CVAR(Int, d3d12_rt_mode, 0, CVAR_ARCHIVE)

// Multiplier on indirect light. 1.0 is what the path tracer actually computes.
//
// Bounced light here is physically right and perceptually invisible: measured
// at one interior view, direct light is 84% of the frame and every bounce
// combined is the other 16%, because each bounce carries only the surface
// albedo of the one before and Duke's textures are dark. Correct, and not
// something an eye finds in a frame averaging 7.6 out of 255.
//
// So this exists, and it is a look control, not physics - the same knob every
// production renderer carries (V-Ray and Corona call it the GI multiplier).
// What it is NOT is fake ambient: it scales light that was actually traced and
// found, so a corner nothing bounces into stays black. It cannot invent fill
// where no light reaches, which is the whole difference.
//
// Measured at one interior view, whole-frame mean, indirect as a share of the
// finished image:
//
//     0x   5.405    0%  (direct light only)
//     1x   6.374   15%  (what the path tracer computes)
//     2x   7.2     26%
//     3x   8.180   34%
//     6x  10.921   51%
//
// 2.0 is the default: the ask was for indirect worth at least a quarter of the
// picture, and 1x is not something an eye finds. Applied once as the path
// leaves the first surface, so it never touches direct light and never
// compounds across bounces.
//
// It does nothing at all when d3d12_rt_bounces is 0 - there is no indirect
// light to multiply - which is worth knowing before concluding it is broken.
CVAR(Float, d3d12_rt_gi_boost, 2.0f, CVAR_ARCHIVE)

// How much to brighten the indirect-only view (mode 5).
//
// Bounced light is a small fraction of an already dark image - at one measured
// view the first bounce was +34.5% of the frame and the second +9.9%, on a
// picture averaging 2.3 out of 255. Shown at its true level it would be a
// black screen, which says nothing. This is a viewing exposure for that one
// debug mode and touches no lighting: mode 0 never reads it.
CVAR(Float, d3d12_rt_gi_view, 12.0f, CVAR_ARCHIVE)
// Build maps are not globally consistent in 3D: unrelated rooms sit behind
// parallax-sky surfaces. Sealing those surfaces keeps rays from flying into
// them (and lets the dome light through where the sky is).
CVAR(Bool, d3d12_rt_skyseal, true, CVAR_ARCHIVE)
// The player casts a shadow. Their sprite is never drawn in first person, so
// the body has to be added to the shadow geometry directly.
CVAR(Bool, d3d12_rt_player_shadow, true, CVAR_ARCHIVE)
CVAR(Bool, d3d12_rt_player_model, true, CVAR_ARCHIVE)		// Duke's shadow from the HD pack's model, not a box
CVAR(Bool, d3d12_rt_flashlight, false, CVAR_ARCHIVE)
// Sky light override: light from the sky taken as one colour times a strength
// instead of the background picture - for levels whose HDRI is wrong. The
// background itself is still drawn from the picture. Kept per level.
CVAR(Bool, d3d12_rt_sky_hdri, true, CVAR_ARCHIVE)	// the HDRI photo as the background where one matches (per level)
CVAR(Bool, d3d12_rt_sky_light_on, false, CVAR_ARCHIVE)
CVAR(Float, d3d12_rt_sky_light_r, 0.6f, CVAR_ARCHIVE)
CVAR(Float, d3d12_rt_sky_light_g, 0.7f, CVAR_ARCHIVE)
CVAR(Float, d3d12_rt_sky_light_b, 0.9f, CVAR_ARCHIVE)
CVAR(Float, d3d12_rt_sky_light, 0.5f, CVAR_ARCHIVE)
CVAR(Float, d3d12_rt_model_light_min, 0.02f, CVAR_ARCHIVE)	// a model fainter than this keeps its glow but lights nothing
CVAR(Int, d3d12_rt_model_light_tris, 64, CVAR_ARCHIVE)		// at most this many of a model's lit triangles in the light tree
CVAR(Bool, d3d12_rt_sprite_card, false, CVAR_ARCHIVE)	// fire lights as the flat card it is drawn on
CVAR(Bool, d3d12_rt_accum_still, false, 0)	// debug: accumulate even if something animates (comparisons)
CVAR(Bool, d3d12_rt_reference, false, 0)	// debug: brute-force path tracing, no light sampling
CVAR(Int, d3d12_rt_still_frames, 8, CVAR_ARCHIVE)		// a still pixel's average (was 32: fire stopped flickering)
CVAR(Float, d3d12_rt_still_change, 0.12f, CVAR_ARCHIVE)	// a change this big starts the average over
CVAR(Float, d3d12_rt_fire_flicker, 0.35f, CVAR_ARCHIVE)	// how much fire and explosion light flickers, 0 = steady
CVAR(Bool, d3d12_rt_emit_texels, true, CVAR_ARCHIVE)		// the light follows the emitter's texture at the sampled point
CVAR(Float, d3d12_rt_flashlight_power, 400000.0f, CVAR_ARCHIVE)
CVAR(Float, d3d12_rt_flashlight_cone, 28.0f, CVAR_ARCHIVE)		// degrees from the centre to the edge
CCMD(rtx_flashlight)
{
	d3d12_rt_flashlight = !d3d12_rt_flashlight;
}
// Sprites (explosions, fire, burning debris) get their own emissive scale.
// Held well above the global one: a fire quad is small next to a ceiling
// light panel, and the contribution carries the emitter's area, so matching
// scales makes fire far dimmer than it should look.
CVAR(Float, d3d12_rt_sprite_emissive, 500.0f, CVAR_ARCHIVE)
// TV and monitor screens (see RTXIsScreenTexture): the whole picture glows,
// at this many times its own colour. Independent of d3d12_rt_emissive, like
// the sprite budget above. An editor setting on a screen still wins.
CVAR(Float, d3d12_rt_screen_emissive, 2.0f, CVAR_ARCHIVE)
// Glow maps (High Resolution Pack "glow" layers): what they mark emits at this
// many times its own colour. 0 = glow maps light nothing.
CVAR(Float, d3d12_rt_glow_emissive, 2.0f, CVAR_ARCHIVE)
// How far (world units) a sprite is moved towards the camera so a decal never
// shares a plane with the wall or floor under it. See CaptureDraw.
CVAR(Float, d3d12_rt_decal_offset, 0.25f, CVAR_ARCHIVE)
// Displacement (materials.txt "displace"): on/off, and how long (world
// units) the edges of the small triangles a displaced wall is split into
// are. Smaller is finer and costs more triangles.
CVAR(Bool, d3d12_rt_displace, true, CVAR_ARCHIVE)
CVAR(Float, d3d12_rt_displace_detail, 6.0f, CVAR_ARCHIVE)
// Relief runs right up to an edge where the next surface turns away (a wall on
// the floor, a step), the gap closed by a strip in that surface's plane: the
// stones go on into the wall. Off: it fades out at every edge.
CVAR(Bool, d3d12_rt_displace_corners, true, CVAR_ARCHIVE)
// Floors raised out of their plane, the stones standing up from it, instead
// of carved in. Where a wall stands on the floor the stones then go into it
// on their own - nothing to close. Walls stay carved in: raised, they stood
// in front of the flat plane the player collides with, and the camera went
// into the rock. Standing on a raised floor the feet sink in by up to the
// relief's depth, which first person does not show.
CVAR(Bool, d3d12_rt_displace_floor_out, true, CVAR_ARCHIVE)
extern bool RTXEdgeTurns(uint32_t surfaceId, const float* a, const float* b, const float* out);
CVAR(Int, d3d12_rt_bounces, 1, CVAR_ARCHIVE)
CVAR(Bool, d3d12_rt_accum, true, CVAR_ARCHIVE)
// Per-point light accounting at the crosshair. Off by default: it is a
// diagnostic, and it costs a shadow ray per emitter on the probed pixel.
CVAR(Bool, d3d12_rt_probe, false, CVAR_ARCHIVE)
// Which way world geometry is taken to emit: 0 as authored, 1 inverted,
// 2 two-sided. Selectable because every wall light near the player was being
// rejected as facing away, and a convention should be settled by measurement.
CVAR(Int, d3d12_rt_emit_facing, 0, CVAR_ARCHIVE)
CVAR(Float, d3d12_rt_exposure, 1.0f, CVAR_ARCHIVE)
CVAR(Float, d3d12_rt_emissive, 100.0f, CVAR_ARCHIVE)
CVAR(Float, d3d12_rt_sky, 5.0f, CVAR_ARCHIVE)		// dome light / IBL intensity
CVAR(Float, d3d12_rt_ambient, 0.0f, CVAR_ARCHIVE)	// legacy shade ambient crutch (off: lights carry the scene)
// Light the weapon model always gets, times the game's own brightness of the
// room: lit by the level alone, its near side is black whenever the lamps are ahead.
CVAR(Float, d3d12_rt_hud_fill, 0.5f, CVAR_ARCHIVE)
CVAR(Bool, d3d12_rt_dumpsky, false, 0)		// write rtx/sky_dump.ppm from the captured sky texture
CVAR(Float, d3d12_rt_hdri_scale, 1.0f, CVAR_ARCHIVE)
CVAR(Int, d3d12_rt_dlss, 3, CVAR_ARCHIVE)	// 0 off, 1 quality, 2 balanced, 3 performance, 4 ultra perf, 5 DLAA
CVAR(Bool, d3d12_rt_editor, false, 0)		// in-game RTX editor overlay + picking
// Per-sample clamp on INDIRECT light only; direct next-event estimation is
// never clamped - see sampleEmissiveLight.
//
// It used to apply to direct light too, and that was the cause of most of a
// day's worth of symptoms. Lights are picked in proportion to power over
// distance squared and the estimate divides that probability out, so a weak
// light legitimately returns a large sample. Clipping those threw the energy
// away, and how much depended on which other lights happened to be competing
// for the same samples - so a wall changed brightness when the player walked
// past a neon sign, and turning a light OFF made the room brighter.
//
// With direct light unclamped, measured at two viewpoints on the same wall:
// view dependence fell from +31.7% to -5.5% and the light delivered rose 56%.
// The value now only guards the bounce, where fireflies actually come from.
CVAR(Float, d3d12_rt_clamp, 20.0f, CVAR_ARCHIVE)	// firefly clamp for light samples (0 = off)
// Empirically verified (static-scene frame-pair diffs): reporting the raw
// raygen sample offset (+) is temporally stable (mean diff 1.9, near the
// converged no-DLSS baseline 1.4); the negated sign is 7x worse (13.2).
CVAR(Int, d3d12_rt_jitter_sign, 1, CVAR_ARCHIVE)
CVAR(Int, d3d12_rt_jitter_sign_y, 1, CVAR_ARCHIVE)	// y-axis reported-jitter sign (screen y-down vs NGX convention)
CVAR(Int, d3d12_rt_light_samples, 2, CVAR_ARCHIVE)	// NEE light samples per bounce (1-32)
CVAR(Int, d3d12_rt_sky_samples, 2, CVAR_ARCHIVE)
// Sample the sky by brightness instead of by area.
//
// Off by default, against expectation: measured at three places in E1L1 it is
// 29-65% NOISIER than the cosine sampling it was meant to replace, and it is
// not a bug - it converges to the same answer to within 0.07%.
//
// The reason is this dome and these levels. 92% of the sky's light sits below
// 50 degrees elevation and 64% below 30 - it is a band of lit windows around
// the horizon. Duke's streets and rooms wall that band off; the only sky they
// see is the slot overhead, which holds 0.3% of it. So aiming rays at the
// brightest directions aims them at what the buildings block, and the samples
// come back mostly zero with the occasional whole window - which is as noisy
// as an estimator gets.
//
// Kept because it is correct and is the right thing for an open sky. Anything
// that opens up the horizon - a rooftop level, a wider dome - should try it.
CVAR(Bool, d3d12_rt_sky_importance, false, CVAR_ARCHIVE)

// Emitters give off their average output rather than one texel of it. The
// point sample is unbiased but so noisy that the firefly clamp had to hide it,
// and the clamp was measured discarding 42% of the light in a room lit through
// a single opening. Off restores the point sample so the two can be compared.
CVAR(Bool, d3d12_rt_emitter_mean, true, CVAR_ARCHIVE)

// How many light candidates are resampled before one is shadow tested.
//
// The light tree proposes by cluster bounds, which is a coarse guess; this
// weighs several proposals by what they would really deliver and keeps one.
// Costs a handful of cheap evaluations and no extra rays. Bitterli et al.
// 2020, the RIS step of ReSTIR.
CVAR(Int, d3d12_rt_ris_candidates, 8, CVAR_ARCHIVE)

// Reuse each pixel's chosen light from one frame to the next. Bitterli et al.
// 2020.
//
// OFF. Temporal reuse was measured as the entire source of the flicker: with
// it off the frame sits at 0.18% peak-to-peak, with it on it swung 7-13%. The
// worst of that was a reservoir written before its winner's shadow ray, so a
// pixel whose light turned out to be occluded returned black and still stored
// that light with a confidence that grew until it took 160 candidates to
// outvote - then the pixel snapped back to lit. Fixing that got it to 1.4-1.7%,
// which is better than it was and still worse than not doing it at all.
//
// The RIS step above is what actually pays: it picks among several proposals
// per frame with no history and no extra rays, and it is unaffected by this.
// What temporal reuse was meant to add - persistence for a light already known
// to be visible - is not worth a flicker you can see, so it stays off until it
// is stable enough to earn its place.
CVAR(Bool, d3d12_rt_restir, false, CVAR_ARCHIVE)

// Keep the level's static geometry across frames instead of re-walking it.
//
// Off: the plumbing is in place (change detection, the static prefix in the
// buffers, the report fields) but the split itself is not finished. Geometry
// is captured when the draw lists are DRAWN, not when they are built, so the
// static and dynamic draws arrive interleaved and cannot be separated by
// traversal order - they have to be routed by surfaceId inside CaptureDraw
// into arrays that persist. Until that is done this only costs a hash per
// frame and saves nothing.
CVAR(Float, d3d12_rt_rain_speed, 0.35f, CVAR_ARCHIVE)	// pace of the rain ripples, 1 = the original fast one
CVAR(Float, d3d12_rt_clock, -1.f, 0)	// recording: the seconds the rain and fire flicker run on, set each frame; < 0 = the real clock
CVAR(Float, d3d12_rt_displace_distance, 1536.0f, CVAR_ARCHIVE)	// displacement only this close to the camera (map units); 0 = everywhere
CVAR(Bool, d3d12_rt_world_resident, false, CVAR_ARCHIVE)	// static world surfaces kept in the buffers too (measured: no gain)
CVAR(Bool, d3d12_rt_world_reuse, true, CVAR_ARCHIVE)	// unchanged walls and planes are kept and not drawn again
// The world in the resident region: asked for outright, or for the reuse above.
static bool WorldResident() { return d3d12_rt_world_resident || d3d12_rt_world_reuse; }
CVAR(Bool, d3d12_rt_displace_resident, true, CVAR_ARCHIVE)
CVAR(Bool, d3d12_rt_cached_geometry, true, CVAR_ARCHIVE)	// the scene buffers in CPU-cached memory (read back without a stall)
CVAR(Bool, d3d12_rt_region_blas, true, CVAR_ARCHIVE)	// the resident region in kept acceleration structures; off = rebuilt with the rest every frame
CVAR(Float, d3d12_rt_displace_budget, 3.0f, CVAR_ARCHIVE)	// ms a frame for cutting up new displaced surfaces; the rest are flat until a later frame. 0 = no limit	// keep displaced geometry in the buffers across frames
CVAR(Bool, d3d12_rt_static_cache, false, CVAR_ARCHIVE)	// sky/IBL samples per bounce (1-4)
// Motion vectors for what moves on its own, not only for the camera.
CVAR(Bool, d3d12_rt_motion, true, CVAR_ARCHIVE)
EXTERN_CVAR(Int, gl_texture_filter)
// A camera or object that jumps further than this in one frame (world units)
// has been teleported: there is nothing to reproject from. Running with
// steroids at 20 fps is about 32.
CVAR(Float, d3d12_rt_dlss_cut, 128.0f, CVAR_ARCHIVE)
// Shows what Ray Reconstruction is given instead of what it returns: 1 motion
// (|x|, |y|, full scale 8 pixels), 2 diffuse albedo, 3 specular albedo,
// 4 normals, 5 roughness.
CVAR(Int, d3d12_rt_dlss_view, 0, 0)
// Emissive surfaces LIGHT the scene at full strength via the light tree, but
// DISPLAY at a clamped radiance: feeding ~100x HDR into the denoiser makes
// bright surfaces shimmer/shake (post-ACES anything >3 is white anyway).
CVAR(Float, d3d12_rt_emissive_display, 4.0f, CVAR_ARCHIVE)

// motion: how far this vertex moved since the previous frame.
struct RTAttrCPU { float u, v; uint32_t color; uint32_t pad; float motion[3]; float pad2; };

struct RTFrameConstants
{
	float invViewProj[16];
	float cameraPos[4];
	float skyParams[4];
	uint32_t outputSize[2];
	uint32_t frameIndex;
	uint32_t accumCount;
	uint32_t numEmissiveTris;
	uint32_t mode;
	uint32_t maxBounces;
	float exposure;
	uint32_t skyMode;		// 0 = cylinder-mapped game texture, 1 = equirect HDRI
	float jitter[2];		// subpixel jitter, render pixel space
	uint32_t dlssActive;
	float viewMatrix[16];
	float prevViewProj[16];
	float curViewProj[16];
	uint32_t pickPixel[2];	// crosshair pixel for the editor pick
	uint32_t pickEnabled;
	float fireflyClamp;
	uint32_t lightSamples;
	uint32_t skySamples;
	float emissiveDisplay;
	uint32_t skySealed;
	uint32_t emitFacing;
	uint32_t skyDistValid;	// sky CDFs are bound and usable
	float skyDistIntegral;
	uint32_t skyImportance;
	uint32_t emitterMean;
	uint32_t risCandidates;
	uint32_t restirEnabled;
	uint32_t restirHistory;
	uint32_t renderSize[2];
	uint32_t numTrianglesCB;
	float giViewScale;		// mode 5 only: exposure for the indirect-only view
	uint32_t probeAnchored;	// 1 = measure the picked point, not the crosshair
	float giBoost;			// multiplier on all indirect light (1 = physical)
	uint32_t dlssView;		// d3d12_rt_dlss_view
	uint32_t texPoint;		// 1 = textures sampled pixel by pixel
							// (also lands the float4s below on a 16-byte row, which is
							// where HLSL puts them regardless of this struct.
							//
							// This was wrong until giBoost was added above it.
							// HLSL will not let a float4 start at offset 364 -
							// a vector may not straddle a 16-byte row - so it
							// put probeAnchorPos at 368 while this struct had
							// it at 364, and the three probe anchor float4s
							// were read four bytes shifted: every component
							// came back holding its neighbour's, which is a
							// garbage world position for "what lights this
							// point" to measure at. giBoost fills the gap, so
							// both sides now land it on 368.
							//
							// The same trap the comment above emitFacing
							// records. Caught the second time by computing
							// both layouts and diffing them, which is the only
							// way to see it - nothing warns, the shader just
							// reads its neighbour's bytes.
	float probeAnchorPos[4];
	float probeAnchorNormal[4];
	float probeAnchorAlbedo[4];
	float timeSeconds;		// for animated effects (rain ripples)
	float timePad[3];
	float flashParams[4];	// flashlight: power (0 = off), cos of the cone edge, cos where it is full, texels on
	float stillParams[4];	// still-pixel average: frames, restart threshold
	float skyLightOverride[4];	// rgb x strength; w = 1 when the sky light is overridden
};

//==========================================================================
//
// Initialization: DXC compile, root signature, PSOs
//
//==========================================================================

bool D3D12Raytracer::Init()
{
	if (mInitTried) return mAvailable;
	mInitTried = true;

	if (mDevice->GetRaytracingTier() < D3D12_RAYTRACING_TIER_1_1)
	{
		Printf("D3D12: inline raytracing requires tier 1.1; path tracing disabled\n");
		return false;
	}
	if (FAILED(mDevice->GetDevice()->QueryInterface(IID_PPV_ARGS(&mDevice5))))
	{
		Printf("D3D12: ID3D12Device5 unavailable; path tracing disabled\n");
		return false;
	}
	if (!CompileShaders())
		return false;

	// UAV descriptors (output, accum, G-buffers, DLSS output, editor pick)
	// live in a contiguous run in the persistent region of the heap.
	// 12, not 11: the light probe occupies u11. Writing its descriptor past
	// the end of the block landed outside the root signature and took the
	// process down as soon as a frame was drawn.
	mOutputUavSlot = mDevice->AllocContiguousSrvSlots(15);	// u12/u13: the ReSTIR reservoirs, u14: the overlay
	mOutputSrvSlot = mDevice->AllocSrvSlot();

	// editor pick buffer (single uint4) + persistent readback
	{
		D3D12_HEAP_PROPERTIES heap = {};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = 64;	// 4 x uint4: ids, hit position, normal, albedo
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		mDevice->GetDevice()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&mPickBuffer));

		D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
		uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uav.Format = DXGI_FORMAT_UNKNOWN;
		uav.Buffer.NumElements = 4;
		uav.Buffer.StructureByteStride = 16;
		mDevice->GetDevice()->CreateUnorderedAccessView(mPickBuffer.Get(), nullptr, &uav, mDevice->GpuHeapCpuHandle(mOutputUavSlot + 10));

		heap.Type = D3D12_HEAP_TYPE_READBACK;
		desc.Flags = D3D12_RESOURCE_FLAG_NONE;
		mDevice->GetDevice()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&mPickReadback));
		if (mPickReadback)
			mPickReadback->Map(0, nullptr, &mPickReadbackMap);

		// 512 emitters plus a header, 32 bytes each. One pixel's worth, so the
		// exhaustive walk it holds costs nothing next to a frame.
		const UINT64 probeBytes = 512 * 32;
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		desc.Width = probeBytes;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		mDevice->GetDevice()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&mProbeBuffer));

		D3D12_UNORDERED_ACCESS_VIEW_DESC puav = {};
		puav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		puav.Format = DXGI_FORMAT_UNKNOWN;
		puav.Buffer.NumElements = 512;
		puav.Buffer.StructureByteStride = 32;
		mDevice->GetDevice()->CreateUnorderedAccessView(mProbeBuffer.Get(), nullptr, &puav,
			mDevice->GpuHeapCpuHandle(mOutputUavSlot + 11));

		heap.Type = D3D12_HEAP_TYPE_READBACK;
		desc.Flags = D3D12_RESOURCE_FLAG_NONE;
		mDevice->GetDevice()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&mProbeReadback));
		if (mProbeReadback)
			mProbeReadback->Map(0, nullptr, &mProbeReadbackMap);
	}

	TryLoadSkyHDRI();
	LoadOverrides();
	mDLSS.reset(new D3D12DLSS(mDevice));

	mAvailable = true;
	Printf("D3D12: inline path tracer initialized\n");
	return true;
}

bool D3D12Raytracer::CompileShaders()
{
	// ---- compute shader via DXC (SM 6.5) ----
	HMODULE dxc = LoadLibraryA("dxcompiler.dll");
	if (!dxc)
	{
		Printf("D3D12: dxcompiler.dll not found; path tracing disabled\n");
		return false;
	}
	auto createFn = (DxcCreateInstanceProc)GetProcAddress(dxc, "DxcCreateInstance");
	if (!createFn) return false;

	ComPtr<IDxcUtils> utils;
	ComPtr<IDxcCompiler3> compiler;
	if (FAILED(createFn(CLSID_DxcUtils, IID_PPV_ARGS(&utils)))) return false;
	if (FAILED(createFn(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) return false;

	FString computeSrc;
	if (!D3D12LoadShaderSource("d3d12_pathtrace.hlsl", computeSrc))
		return false;

	auto compileCS = [&](LPCWSTR entry) -> ComPtr<IDxcBlob>
	{
		DxcBuffer source = {};
		source.Ptr = computeSrc.GetChars();
		source.Size = computeSrc.Len();
		source.Encoding = DXC_CP_UTF8;

		LPCWSTR args[] = { L"-T", L"cs_6_5", L"-E", entry, L"-O3" };
		ComPtr<IDxcResult> result;
		if (FAILED(compiler->Compile(&source, args, _countof(args), nullptr, IID_PPV_ARGS(&result))))
			return nullptr;

		HRESULT status;
		result->GetStatus(&status);
		if (FAILED(status))
		{
			ComPtr<IDxcBlobUtf8> errors;
			result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);
			Printf("D3D12: path tracer shader compilation failed:\n%s\n", errors ? errors->GetStringPointer() : "unknown");
			return nullptr;
		}
		ComPtr<IDxcBlob> blob;
		result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&blob), nullptr);
		return blob;
	};

	auto csBlob = compileCS(L"CSMain");
	auto tonemapBlob = compileCS(L"CSToneMap");
	if (!csBlob || !tonemapBlob) return false;

	// ---- compute root signature ----
	// 0: CBV b0, 1: SRV t0 (TLAS), 2-8: SRV t1..t7 (buffers, incl. the sky CDFs),
	// 9: UAV table u0-u11, 10: SRV table space1 (bindless textures)
	D3D12_DESCRIPTOR_RANGE uavRange = {};
	uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	uavRange.NumDescriptors = 15;
	uavRange.BaseShaderRegister = 0;

	D3D12_DESCRIPTOR_RANGE texRange = {};
	texRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	texRange.NumDescriptors = UINT_MAX;		// unbounded
	texRange.BaseShaderRegister = 0;
	texRange.RegisterSpace = 1;

	// t6/t7 are the sky's marginal and conditional CDFs.
	D3D12_ROOT_PARAMETER params[11] = {};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[0].Descriptor.ShaderRegister = 0;
	for (int i = 0; i < 8; i++)
	{
		params[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[1 + i].Descriptor.ShaderRegister = i;
	}
	params[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[9].DescriptorTable.NumDescriptorRanges = 1;
	params[9].DescriptorTable.pDescriptorRanges = &uavRange;
	params[10].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[10].DescriptorTable.NumDescriptorRanges = 1;
	params[10].DescriptorTable.pDescriptorRanges = &texRange;

	// s0 smooth, s1 pixel by pixel: which one textures use follows the
	// engine's own texture filter setting (see texPoint).
	D3D12_STATIC_SAMPLER_DESC samplers[2] = {};
	for (int i = 0; i < 2; i++)
	{
		samplers[i].Filter = i == 0 ? D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_POINT;
		samplers[i].AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		samplers[i].AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		samplers[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
		samplers[i].ShaderRegister = i;
	}

	D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
	rsDesc.NumParameters = 11;
	rsDesc.pParameters = params;
	rsDesc.NumStaticSamplers = 2;
	rsDesc.pStaticSamplers = samplers;

	ComPtr<ID3DBlob> rsBlob, rsError;
	if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsError)))
	{
		Printf("D3D12: RT root signature serialization failed\n");
		return false;
	}
	if (FAILED(mDevice->GetDevice()->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&mComputeRootSig))))
		return false;

	D3D12_COMPUTE_PIPELINE_STATE_DESC csDesc = {};
	csDesc.pRootSignature = mComputeRootSig.Get();
	csDesc.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
	if (FAILED(mDevice->GetDevice()->CreateComputePipelineState(&csDesc, IID_PPV_ARGS(&mComputePSO))))
	{
		Printf("D3D12: RT compute PSO creation failed\n");
		return false;
	}
	csDesc.CS = { tonemapBlob->GetBufferPointer(), tonemapBlob->GetBufferSize() };
	if (FAILED(mDevice->GetDevice()->CreateComputePipelineState(&csDesc, IID_PPV_ARGS(&mTonemapPSO))))
	{
		Printf("D3D12: tonemap PSO creation failed\n");
		return false;
	}

	// ---- blit PSO (reuses the graphics root signature) ----
	auto compileFx = [](const char* src, const char* entry, const char* target) -> ComPtr<ID3DBlob>
	{
		ComPtr<ID3DBlob> code, errors;
		if (FAILED(D3DCompile(src, strlen(src), "rt_blit.hlsl", nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)))
		{
			Printf("D3D12: blit shader %s failed: %s\n", entry, errors ? (const char*)errors->GetBufferPointer() : "?");
			return nullptr;
		}
		return code;
	};
	FString blitSrc;
	if (!D3D12LoadShaderSource("d3d12_blit.hlsl", blitSrc))
		return false;
	auto vs = compileFx(blitSrc.GetChars(), "VSBlit", "vs_5_0");
	auto ps = compileFx(blitSrc.GetChars(), "PSBlit", "ps_5_0");
	if (!vs || !ps) return false;

	D3D12_GRAPHICS_PIPELINE_STATE_DESC blitDesc = {};
	blitDesc.pRootSignature = mDevice->GetRootSignature();
	blitDesc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
	blitDesc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
	blitDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	blitDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	blitDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	blitDesc.RasterizerState.DepthClipEnable = TRUE;
	blitDesc.SampleMask = UINT_MAX;
	blitDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	blitDesc.NumRenderTargets = 1;
	blitDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	blitDesc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
	blitDesc.SampleDesc.Count = 1;
	if (FAILED(mDevice->GetDevice()->CreateGraphicsPipelineState(&blitDesc, IID_PPV_ARGS(&mBlitPSO))))
	{
		Printf("D3D12: blit PSO creation failed\n");
		return false;
	}
	return true;
}

//==========================================================================
//
// Capture
//
//==========================================================================

//---------------------------------------------------------------------------
//
// The level's walls and flats are captured once and kept.
//
// They were re-walked, re-uploaded and rebuilt into a fresh acceleration
// structure every frame, for a level that is about seven thousand triangles
// and mostly does not move. That cost little time but a great deal of
// correctness: geometry with no identity from one frame to the next cannot be
// cached, diffed or checked, and the capture inherited every cull the
// rasteriser applies for its own reasons.
//
// Static geometry now occupies the front of the buffers and survives across
// frames; only sprites are rebuilt. RTXStaticWorldHash covers everything the
// static geometry is built from, so a door, a lift or an animated flat
// invalidates it and nothing else does.
//
//---------------------------------------------------------------------------

// Only reports; the decision is made in BeginFrame.
//
// It has to be, because BeginFrame is what keeps or drops the static prefix of
// the buffers. Deciding here instead meant the prefix was kept and then the
// static geometry captured on top of it, so the level grew by its own size
// every frame.
bool D3D12Raytracer::StaticWorldValid()
{
	return d3d12_rt_static_cache && mStaticValid && mStaticSet == mDevice->FrameSlot();
}

void D3D12Raytracer::StaticWorldCaptured()
{
	// With the cache off nothing may be marked valid, or BeginFrame keeps a
	// prefix that is then captured over the top of - the level grows by its
	// own size every frame.
	if (!d3d12_rt_static_cache) return;
	mStaticVertices = mNumVertices;
	mStaticSet = mDevice->FrameSlot();	// the prefix lives in this frame's geometry set only
	mStaticTriangles = mNumTriangles;
	mStaticMaterials = (uint32_t)mMaterials.size();
	mStaticValid = true;
	mStaticDirtyForBlas = true;		// the BLAS has to follow the geometry
}

// Bridges for the scene traversal, which cannot see the raytracer's type.
bool RTXStaticWorldValid()
{
	auto dev = D3D12RenderDevice::Instance();
	auto rt = dev ? dev->GetRaytracer() : nullptr;
	// With no ray tracer there is nothing to cache for, and the geometry is
	// wanted every frame as before.
	if (!rt || !dev->RTActive()) return false;
	return rt->StaticWorldValid();
}

void RTXStaticWorldCaptured()
{
	auto dev = D3D12RenderDevice::Instance();
	auto rt = dev ? dev->GetRaytracer() : nullptr;
	if (rt) rt->StaticWorldCaptured();
}

//==========================================================================
//
// Per-level environment: sky / dome light, HDRI scale, legacy ambient, GI
// strength and exposure are kept for each level in rtx/levels.txt. Entering
// a level applies its values (or the "default" entry); changing one of them
// while in a level - in the editor or the console - is saved for that level.
//
//==========================================================================

static const char* const kLevelEnvCvars[] = { "d3d12_rt_sky", "d3d12_rt_hdri_scale", "d3d12_rt_ambient",
	"d3d12_rt_gi_boost", "d3d12_rt_exposure",
	"d3d12_rt_sky_light_on", "d3d12_rt_sky_light_r", "d3d12_rt_sky_light_g", "d3d12_rt_sky_light_b", "d3d12_rt_sky_light",
	"d3d12_rt_sky_hdri" };
static const int kLevelEnvCount = 11;
struct RTXLevelEnv { float v[kLevelEnvCount]; };
static std::map<std::string, RTXLevelEnv> sLevelEnv;
static bool sLevelEnvLoaded = false;
static std::string sLevelEnvLevel;
static RTXLevelEnv sLevelEnvSeen = {};
static uint64_t sLevelEnvDirtyAt = 0;

static RTXLevelEnv ReadLevelEnvCvars()
{
	RTXLevelEnv e = {};
	for (int i = 0; i < kLevelEnvCount; i++)
		if (auto cv = FindCVar(kLevelEnvCvars[i], nullptr)) e.v[i] = cv->GetGenericRep(CVAR_Float).Float;
	return e;
}

static void WriteLevelEnvCvars(const RTXLevelEnv& e)
{
	for (int i = 0; i < kLevelEnvCount; i++)
		if (auto cv = FindCVar(kLevelEnvCvars[i], nullptr))
		{
			UCVarValue val;
			val.Float = e.v[i];
			cv->SetGenericRep(val, CVAR_Float);
		}
}

static void SaveLevelEnv()
{
	FString path = progdir + "rtx/levels.txt";
	FILE* f = fopen(path.GetChars(), "w");
	if (!f) return;
	fprintf(f, "// Raze RTX per-level environment: level \"<map>\" sky hdri_scale ambient gi_boost exposure\n");
	for (const auto& kv : sLevelEnv)
	{
		fprintf(f, "level \"%s\"", kv.first.c_str());
		for (int i = 0; i < kLevelEnvCount; i++) fprintf(f, " %g", kv.second.v[i]);
		fprintf(f, "\n");
	}
	fclose(f);
}

CVAR(Bool, d3d12_rt_level_env, true, 0)	// per-level environment; test runs turn it off so they never write it
void RTXLevelEnvironmentTick(const char* level)
{
	if (!d3d12_rt_level_env) return;
	if (!sLevelEnvLoaded)
	{
		sLevelEnvLoaded = true;
		FString path = progdir + "rtx/levels.txt";
		if (FILE* f = fopen(path.GetChars(), "r"))
		{
			char line[512], name[256];
			while (fgets(line, sizeof line, f))
			{
				// Older lines have fewer values: the rest keep what the cvars hold.
				RTXLevelEnv e = ReadLevelEnvCvars();
				int used = 0;
				if (sscanf(line, "level \"%255[^\"]\"%n", name, &used) != 1 || used == 0) continue;
				const char* p = line + used;
				int got = 0;
				for (int i = 0; i < kLevelEnvCount; i++)
				{
					char* end;
					const float x = strtof(p, &end);
					if (end == p) break;
					e.v[i] = x;
					p = end;
					got++;
				}
				if (got >= 5) sLevelEnv[name] = e;
			}
			fclose(f);
		}
		// What the config held at start-up stands for every level not set yet.
		if (!sLevelEnv.count("default")) { sLevelEnv["default"] = ReadLevelEnvCvars(); SaveLevelEnv(); }
	}
	const std::string lvl = level ? level : "";
	if (lvl.empty()) return;
	if (lvl != sLevelEnvLevel)
	{
		sLevelEnvLevel = lvl;
		auto it = sLevelEnv.find(lvl);
		const RTXLevelEnv& e = it != sLevelEnv.end() ? it->second : sLevelEnv["default"];
		WriteLevelEnvCvars(e);
		sLevelEnvSeen = e;
		Printf("rtx: environment for %s%s\n", lvl.c_str(), it != sLevelEnv.end() ? "" : " (default)");
		return;
	}
	// Changed while in this level: it belongs to this level. Written once the
	// slider has been still for a second, not on every step of a drag.
	const RTXLevelEnv now = ReadLevelEnvCvars();
	if (memcmp(&now, &sLevelEnvSeen, sizeof now) != 0)
	{
		sLevelEnvSeen = now;
		sLevelEnv[lvl] = now;
		sLevelEnvDirtyAt = I_msTime();
	}
	if (sLevelEnvDirtyAt && I_msTime() - sLevelEnvDirtyAt > 1000)
	{
		sLevelEnvDirtyAt = 0;
		SaveLevelEnv();
	}
}

// What a reused wall or plane would get wrong if it changed: the material
// resolution (overrides, emission settings, generation) and displacement.
// Anything else that changes a surface changes its key (RTXItemKey).
void D3D12Raytracer::UpdateItemEpoch()
{
	extern int RTXMaterialGeneration;
	EXTERN_CVAR(Int, d3d12_rt_auto_emissive)
	RTXItemKey k;
	k << RTXMaterialGeneration << (float)d3d12_rt_glow_emissive << (float)d3d12_rt_emissive << (float)d3d12_rt_sprite_emissive
		<< (float)d3d12_rt_screen_emissive << (int)d3d12_rt_auto_emissive << (bool)d3d12_rt_displace << (float)d3d12_rt_displace_detail
		<< (float)d3d12_rt_displace_distance << mOverrides.size();
	uint64_t ov = 0;
	for (const auto& kv : mOverrides)
	{
		RTXItemKey e;
		for (char c : kv.first) e << c;
		e << kv.second;
		ov += e.h;			// in any order
	}
	k << ov;
	mItemsOn = d3d12_rt_world_reuse && d3d12_rt_displace_resident && !EditorActive();
	if (k.h != mItemEpoch || !mItemsOn)
	{
		mItemEpoch = k.h;
		mItems.clear();
	}
	else if ((mCaptureFrame & 15) == 0)
		for (auto it = mItems.begin(); it != mItems.end();)
			it = mCaptureFrame - it->second.frame > 2 ? mItems.erase(it) : std::next(it);
}

// A wall or plane drawn (or reused) last frame, every draw of which left a
// resident surface: those are written again as the draws would have - one
// material each, the triangles pointed at it, the emitters listed - and the
// engine skips the drawing.
bool D3D12Raytracer::ReplayItem(uint64_t key)
{
	if (!mItemsOn || !mRegionTris) return false;
	auto f = mItems.find(key);
	if (f == mItems.end()) return false;
	RTItem& it = f->second;
	if (!it.ok || it.recs.empty() || it.frame + 1 != mCaptureFrame) return false;
	// The pointers are good while nothing was erased from the cache since.
	if (it.eraseGen != mDisplaceEraseGen)
	{
		for (size_t i = 0; i < it.recs.size(); i++)
		{
			auto r = mDisplaceCache.find(it.recs[i]);
			if (r == mDisplaceCache.end()) { it.ok = false; return false; }
			it.ptrs[i] = &r->second;
		}
		it.eraseGen = mDisplaceEraseGen;
	}
	for (RTDisplaced* rec : it.ptrs)
		if (rec->regionFirst == UINT32_MAX || !rec->replayable) return false;
	mReplayScratch.assign(it.ptrs.begin(), it.ptrs.end());
	for (RTDisplaced* rec : mReplayScratch)
	{
		const uint32_t matIndex = (uint32_t)mMaterials.size();
		mMaterials.push_back(rec->mat);
		mMaterialNames.push_back(rec->matName);
		mMaterialViewOwned.push_back(0);
		const uint32_t tris = (uint32_t)(rec->pos.size() / 9), first = rec->regionFirst;
		uint32_t* mats = (uint32_t*)mTriMatsMap + first;
		for (uint32_t t = 0; t < tris; t++) mats[t] = matIndex | rec->facing[t];
		std::fill(mTriSurface.begin() + first, mTriSurface.begin() + first + tris, rec->surfaceId);
		if (rec->emissive)
			for (uint32_t t = 0; t < tris; t++) mEmissiveTris.push_back(first + t);
		mGeomChecksum += rec->checksum;
		mWorldChecksum += rec->checksum;
		rec->drawnFrame = mCaptureFrame;
		rec->lastUse = mCaptureFrame;
	}
	it.frame = mCaptureFrame;
	mCacheStats.itemsReplayed++;
	mCacheStats.recsReplayed += (uint32_t)mReplayScratch.size();
	return true;
}

static D3D12Raytracer* ActiveRT();
uint64_t gRTXItem = 0;
bool RTXItemsOn()
{
	auto rt = ActiveRT();
	return rt && rt->ItemsOn();
}
bool RTXReplayItem(uint64_t key)
{
	auto rt = ActiveRT();
	return rt && rt->ReplayItem(key);
}

void D3D12Raytracer::BeginFrame()
{
	mTexSurfaces.swap(mTexSurfacesBuild);
	mTexSurfacesBuild.clear();
	// Polygon overrides made before they inherited group by group were full
	// copies of their texture. Once a frame has said which texture each one
	// is, the parts that only repeat it are dropped, so the texture's later
	// edits reach them. Nothing changes on screen.
	if (mSlimPending && !mOverriddenSurfaceTex.empty())
	{
		mSlimPending = false;
		if (int n = SlimSurfaceOverrides())
			Printf("RTX edit: %d polygon overrides now follow their texture where they only repeated it\n", n);
	}
	// This frame's geometry set (its previous frame has finished on the GPU),
	// brought up to date with the region writes made while the other was used.
	UseGeometrySet(mDevice->FrameSlot());
	if (mPositionsMap)
	{
		static const float zero[9] = {};
		mRegionReplaying = true;
		for (const auto& op : mRegionOps[mGeomSlot])
		{
			if ((size_t)(op.first + op.tris) * 3 > mVertexCapacity) continue;
			if (op.zero)
			{
				for (uint32_t t = 0; t < op.tris; t++) memcpy(mPositionsMap + (size_t)(op.first + t) * 36, zero, 36);
				continue;
			}
			auto it = mDisplaceCache.find(op.key);
			if (it == mDisplaceCache.end() || it->second.regionFirst != op.first) continue;
			const uint32_t saved = it->second.regionFirst;
			auto& ops = mRegionOps[mGeomSlot ^ 1];
			const size_t n = ops.size();
			WriteRegionEntry(it->second, op.first, op.key);
			ops.resize(n);		// a replay is not a new write
			it->second.regionFirst = saved;
		}
		mRegionReplaying = false;
	}
	mRegionOps[mGeomSlot].clear();
	mCpuMark = I_msTimeF();
	mTscMark = __rdtsc();
	mCaptureDrawMs = 0;
	mCaptureDrawTicks = 0;
	mDisplaceGenMs = 0;
	mGeomChecksum = 0;
	mCacheStats.worldChecksum = mWorldChecksum;
	mWorldChecksum = 0;
	FlushOverrides();

	// Has the level itself moved? A door, a lift, an animated flat - anything
	// the static geometry is built from. If so the cached copy is dropped and
	// re-walked this frame.
	{
		extern uint64_t RTXStaticWorldHash();
		const uint64_t h = d3d12_rt_static_cache ? RTXStaticWorldHash() : 0;
		if (h != mStaticHash)
		{
			mStaticHash = h;
			mStaticValid = false;
			mStaticInvalidations++;
		}
	}

	// Keep the static prefix; drop everything after it.
	const bool keepStatic = d3d12_rt_static_cache && mStaticValid && mStaticSet == mDevice->FrameSlot();
	// Last frame's draws become what this frame's are compared against.
	mMotionPrevPos.swap(mMotionPos);
	mDecalsPrev.swap(mDecals);
	mDecals.clear();
	// Forget displaced surfaces not drawn for a while (another part of the
	// level, an old setting); checked now and then, not every frame. A plain
	// world surface not drawn for two frames is gone at once: a scrolling or
	// panning one makes a new entry every frame (600 a frame on Shrapnel City),
	// and it is only a copy of what the engine sends anyway.
	if ((++mCaptureFrame & 15) == 0)
		for (auto it = mDisplaceCache.begin(); it != mDisplaceCache.end();)
		{
			const RTDisplaced& e = it->second;
			const uint32_t age = mCaptureFrame - e.lastUse;
			if (e.regionFirst == UINT32_MAX && age > (e.plain ? 2u : 600u)) { it = mDisplaceCache.erase(it); mDisplaceEraseGen++; }
			else ++it;
		}
	mMotionPrevDraws.swap(mMotionDraws);
	std::stable_sort(mMotionPrevDraws.begin(), mMotionPrevDraws.end(), [](const RTMotionDraw& a, const RTMotionDraw& b) { return a.key < b.key; });
	mMotionPos.clear();
	mMotionDraws.clear();
	if (!keepStatic)
	{
		mStaticVertices = mStaticTriangles = mStaticMaterials = 0;
	}
	mNumVertices = keepStatic ? mStaticVertices : 0;
	mNumTriangles = keepStatic ? mStaticTriangles : 0;
	mMainTriangles = 0;
	mMaterials.resize(keepStatic ? mStaticMaterials : 0);
	mMaterialNames.resize(keepStatic ? mStaticMaterials : 0);
	mMaterialViewOwned.resize(keepStatic ? mStaticMaterials : 0);
	mTriSurface.resize(keepStatic ? mStaticTriangles : 0);
	if (!keepStatic && d3d12_rt_displace_resident && (d3d12_rt_displace || WorldResident()))
	{
		const double t0 = I_msTimeF();
		PlaceDisplacedRegion();
		mCacheStats.placeMs = I_msTimeF() - t0;
		mNumVertices = mRegionTris * 3;
		mNumTriangles = mRegionTris;
		mTriSurface.assign(mRegionTris, RTX_SURF_NONE);
	}
	else if (mRegionTris)
	{
		// Turned off (or the static cache owns the start of the buffers):
		// nothing is resident any more.
		mRegionTris = 0;
		mRegionFree.clear();
		mRegionPending.clear();
		mRegionResident.clear();
		for (auto& e : mDisplaceCache) e.second.regionFirst = UINT32_MAX;
	}
	mCacheStatsLast = mCacheStats;
	mCacheStats = {};
	UpdateItemEpoch();
	mSelectedSurfaceTex.clear();
	mSpriteClassOf.clear();
	{
		// Surface keys are per map: Build indices only mean something within
		// one, so the fast lookup is rebuilt when the map changes rather than
		// letting one level's edits land on another level's walls.
		extern const char* RTXCurrentMapLabel();
		const char* label = RTXCurrentMapLabel();
		if (mSurfaceMapLabel.Compare(label) != 0)
		{
			mSurfaceMapLabel = label;
			mDlssHistoryCut = true;
			RefreshOverriddenSurfaces();
		}
		extern void RTXLevelEnvironmentTick(const char* level);
		RTXLevelEnvironmentTick(label);
	}
	mEmissiveTris.clear();
	mShadowTris.clear();
	mFrameEmissiveKeys.clear();
	mHasViewpoint = false;
	mSkyTexSlot = -1;
	mSkyMatIndex = -1;
	mFrameIndex++;
}

// A fingerprint of a sky picture's pixels: the same picture gives the same
// answer in any level and any session, whatever texture slot it landed in.
static FString SkyFingerprint(FTexture* tex)
{
	FTextureBuffer buf = tex->CreateTexBuffer(0, CTF_ProcessData);
	if (!buf.mBuffer) return FString();
	uint64_t h = 1469598103934665603ull;	// FNV-1a
	auto mix = [&](uint8_t b) { h = (h ^ b) * 1099511628211ull; };
	for (int v : { buf.mWidth, buf.mHeight })
		for (int k = 0; k < 4; k++) mix((uint8_t)(v >> (k * 8)));
	for (int i = 0; i < buf.mWidth * buf.mHeight; i++)
	{
		mix(buf.mBuffer[i * 4 + 2]);	// stored BGRA; hashed as RGB
		mix(buf.mBuffer[i * 4 + 1]);
		mix(buf.mBuffer[i * 4 + 0]);
	}
	FString key;
	key.Format("%016llx", (unsigned long long)h);
	return key;
}

// Called by the sky portal, before it draws the box. Like the sky texture
// below: the first one seen in a map is the map's.
void D3D12Raytracer::SetSkyBox(FSkyBox* box, float turn)
{
	extern const char* RTXCurrentMapLabel();
	const char* label = RTXCurrentMapLabel();
	if (box->Is3Face() || mSkyBoxMap.Compare(label) == 0) return;
	// Only the pack's: World Tour has boxes of its own, and without the pack the
	// rtx/sky*.pfm made for this renderer stay.
	const char* file = fileSystem.GetFileFullName(box->faces[0]->GetSourceLump(), false);
	if (!file || strnicmp(file, "highres/", 8) != 0) return;
	mSkyBoxMap = label;
	mSkyBox = box;
	mSkyBoxTurn = turn;
	mSkyHdriTried = false;
}

void RTXSetSkyBox(FSkyBox* box, float turn)
{
	auto device = D3D12RenderDevice::Instance();
	if (device && device->RTActive()) device->GetRaytracer()->SetSkyBox(box, turn);
}

// The six faces as one equirect picture, rows bottom to top like a PFM. The
// path tracer looks a sky up by direction, and knew only the first face.
// Which way each face lies is FSkyVertexBuffer::CreateDome and RenderBox.
static void BakeSkyBox(const FSkyBox* box, float turn, std::vector<float>& rgb, int& w, int& h)
{
	w = 4096; h = 2048;
	rgb.assign((size_t)w * h * 3, 0.0f);
	float linear[256];
	for (int i = 0; i < 256; i++)
	{
		const float c = i / 255.0f;
		linear[i] = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
	}
	FTextureBuffer face[6];
	double sum = 0, pixels = 0;
	for (int i = 0; i < 6; i++)
	{
		if (!box->faces[i]) continue;
		face[i] = box->faces[i]->GetTexture()->CreateTexBuffer(0, CTF_ProcessData);
		if (!face[i].mBuffer || i >= 4) continue;
		const size_t n = (size_t)face[i].mWidth * face[i].mHeight;
		for (size_t k = 0; k < n; k++)
		{
			const uint8_t* p = face[i].mBuffer + k * 4;		// BGRA
			sum += 0.2126 * linear[p[2]] + 0.7152 * linear[p[1]] + 0.0722 * linear[p[0]];
		}
		pixels += (double)n;
	}
	// A dark sky with lights in it: the lights are made as strong as lights, the
	// way tools/make_sky_hdri.py does it. Not a day sky's bright clouds.
	const bool night = pixels > 0 && sum / pixels < 0.1;

	const float a = (-180.0f + turn) * (3.14159265f / 180.0f), ca = cosf(a), sa = sinf(a);
	for (int y = 0; y < h; y++)
	{
		const float theta = (h - 1 - y + 0.5f) * 3.14159265f / h, st = sinf(theta), dy = cosf(theta);
		for (int x = 0; x < w; x++)
		{
			const float phi = ((x + 0.5f) / w - 0.5f) * 6.2831853f;
			const float wx = sinf(phi) * st, wz = cosf(phi) * st;
			const float dx = wx * ca - wz * sa, dz = wx * sa + wz * ca;		// the box's own turn undone
			const float ax = fabsf(dx), ay = fabsf(dy), az = fabsf(dz);
			int f;
			float u, v;		// -1..1 across the face
			if (ay >= ax && ay >= az) { f = dy > 0 ? 4 : 5; u = -dx / ay; v = (dy > 0 && box->GetSkyFlip() ? -dz : dz) / ay; }
			else if (az >= ax) { f = dz < 0 ? 0 : 2; u = (dz < 0 ? -dx : dx) / az; v = -dy / az; }
			else { f = dx < 0 ? 1 : 3; u = (dx < 0 ? dz : -dz) / ax; v = -dy / ax; }
			const auto& b = face[f];
			if (!b.mBuffer) continue;
			const float px = std::clamp((u * 0.5f + 0.5f) * b.mWidth - 0.5f, 0.0f, b.mWidth - 1.0f);
			const float py = std::clamp((v * 0.5f + 0.5f) * b.mHeight - 0.5f, 0.0f, b.mHeight - 1.0f);
			const int x0 = (int)px, y0 = (int)py, x1 = (std::min)(x0 + 1, b.mWidth - 1), y1 = (std::min)(y0 + 1, b.mHeight - 1);
			const float fx = px - x0, fy = py - y0;
			float* out = &rgb[((size_t)y * w + x) * 3];
			for (int c = 0; c < 3; c++)
			{
				auto at = [&](int tx, int ty) { return linear[b.mBuffer[((size_t)ty * b.mWidth + tx) * 4 + 2 - c]]; };
				out[c] = (at(x0, y0) * (1 - fx) + at(x1, y0) * fx) * (1 - fy) + (at(x0, y1) * (1 - fx) + at(x1, y1) * fx) * fy;
			}
			if (night)
			{
				float t = std::clamp((0.2126f * out[0] + 0.7152f * out[1] + 0.0722f * out[2] - 0.3f) / 0.7f, 0.0f, 1.0f);
				t = 1.0f + t * t * (3.0f - 2.0f * t) * 11.0f;
				for (int c = 0; c < 3; c++) out[c] *= t;
			}
		}
	}
}

void D3D12Raytracer::SetSkyTexture(int srvSlot, FTexture* tex)
{
	if (mSkyTexSlot < 0) mSkyTexSlot = srvSlot;

	// Once per map, from the first sky seen: a level can draw several, and
	// switching between them frame to frame would reload the HDRI every frame.
	{
		extern const char* RTXCurrentMapLabel();
		const char* label = RTXCurrentMapLabel();
		if (tex && mSkyKeyMap.Compare(label) != 0)
		{
			mSkyKeyMap = label;
			mSkyBackgroundKey = SkyFingerprint(tex);
			mSkyHdriTried = false;
		}
	}

	// Asset-pipeline hook: dump the engine's composed sky texture so the
	// offline tool can bake an equirect HDRI from it.
	if (d3d12_rt_dumpsky && !mSkyDumped && tex)
	{
		mSkyDumped = true;
		FTextureBuffer buf = tex->CreateTexBuffer(0, CTF_ProcessData);
		if (buf.mBuffer)
		{
			FString dir = progdir + "rtx";
			CreatePath(dir.GetChars());
			FString path = dir + "/sky_dump.ppm";
			FILE* f = fopen(path.GetChars(), "wb");
			if (f)
			{
				fprintf(f, "P6\n%d %d\n255\n", buf.mWidth, buf.mHeight);
				for (int i = 0; i < buf.mWidth * buf.mHeight; i++)
				{
					uint8_t rgb[3] = { buf.mBuffer[i * 4 + 2], buf.mBuffer[i * 4 + 1], buf.mBuffer[i * 4 + 0] };
					fwrite(rgb, 1, 3, f);
				}
				fclose(f);
				Printf("RT: sky texture dumped to %s (%dx%d)\n", path.GetChars(), buf.mWidth, buf.mHeight);
			}
		}
	}
}

//==========================================================================
//
// Optional baked environment: rtx/sky.pfm (equirect, float RGB). Produced
// by tools/make_sky_hdri.py from a sky dump; overrides the cylinder-mapped
// game sky texture in the miss shader when present.
//
//==========================================================================

//==========================================================================
//
// Builds a sampling distribution over the sky, so it can be sampled by
// brightness instead of by geometry.
//
// Cosine sampling spends its samples evenly over the hemisphere. That is fine
// for a smooth sky and hopeless for this one: measured on the baked dome, the
// brightest 1% of directions carry 95% of the light - it is a black sky with
// small bright windows in it. Sampling by area means the directions holding
// nearly all the energy are picked about a thousand times less often than they
// deserve, so the city reads as no light at all.
//
// Standard two-dimensional inversion: a marginal distribution over rows, a
// conditional distribution over the columns of each row. Built on luminance
// weighted by sin(theta), because a row near the pole covers far less solid
// angle than one at the horizon - with that factor folded in, the resulting
// pdf comes out proportional to radiance in solid-angle measure, which is
// exactly what the estimator wants to divide by.
//
// The distribution is coarse (512x256) while the radiance is looked up at full
// resolution. That stays correct - a cell containing a bright window still has
// weight, so no direction that emits gets a zero pdf - and keeps the tables
// small enough to binary-search cheaply.
//
//==========================================================================

//==========================================================================
//
// The average light an emissive material actually gives off.
//
// The emitted radiance used to be read from one texel per sample. That is
// unbiased but violently noisy: a lamp whose glow covers a twentieth of its
// quad returns something huge one time in twenty and nothing the rest, so a
// room lit through it needs an enormous number of samples to settle - and the
// firefly clamp, which exists to hide that, was measured throwing away 42% of
// the light in exactly such a room.
//
// Averaging the emission over the texture instead trades the spatial detail
// within an emitter - which nothing can see, these are small lamps and signs -
// for an estimator with almost no variance. It is what the tint and scale are
// then applied to, so the editor's controls keep working.
//
// Cached by content id: a texture's average does not change, and this walks
// pixels.
//
//==========================================================================

// A fixed grid in uv, so the two layers line up even at different sizes.
static const int kMeanGrid = 64;

// An image's colour on that grid, nearest texel, from BGRA8.
//
// The picture and the emission mask treat alpha differently. A transparent
// texel of the picture gives off nothing: rays pass through it (the alpha
// test), so counting its colour made sprite lights - fire - far too strong.
// An emission mask's alpha is the mask itself, scaled the way the shader
// scales it: a High Resolution Pack glow map is white everywhere and only its
// alpha says where the light is.
static void MeanGridFromBGRA(const uint8_t* px, int w, int h, bool alphaTest, float* grid)
{
	for (int y = 0; y < kMeanGrid; y++)
	for (int x = 0; x < kMeanGrid; x++)
	{
		const int sx = (std::min)(w - 1, (int)((x + 0.5f) / kMeanGrid * w));
		const int sy = (std::min)(h - 1, (int)((y + 0.5f) / kMeanGrid * h));
		const uint8_t* p = px + ((size_t)sy * w + sx) * 4;
		const float a = alphaTest ? (p[3] >= 128 ? 1.0f : 0.0f) : p[3] / 255.0f;
		float* g = grid + ((size_t)y * kMeanGrid + x) * 3;
		g[0] = p[2] / 255.0f * a;
		g[1] = p[1] / 255.0f * a;
		g[2] = p[0] / 255.0f * a;
	}
}

static bool MeanGridFromTexture(FTexture* tex, bool alphaTest, std::vector<float>& grid)
{
	if (!tex || tex->isHardwareCanvas()) return false;
	FTextureBuffer buf = tex->CreateTexBuffer(0);
	if (!buf.mBuffer || buf.mWidth <= 0 || buf.mHeight <= 0) return false;
	grid.resize((size_t)kMeanGrid * kMeanGrid * 3);
	MeanGridFromBGRA(buf.mBuffer, buf.mWidth, buf.mHeight, alphaTest, grid.data());
	return true;
}

// The picture times the mask, averaged. Either may be absent (empty or null),
// and then counts as white.
static void MeanEmissionOfGrids(const std::vector<float>& base, const float* bright, float out[3])
{
	double acc[3] = { 0, 0, 0 };
	for (int i = 0; i < kMeanGrid * kMeanGrid; i++)
		for (int c = 0; c < 3; c++)
			acc[c] += (base.empty() ? 1.0f : base[i * 3 + c]) * (bright ? bright[i * 3 + c] : 1.0f);
	for (int c = 0; c < 3; c++) out[c] = (float)(acc[c] / (kMeanGrid * kMeanGrid));
}

void RTXMeanEmission(FTexture* base, FTexture* bright, float out[3])
{
	out[0] = out[1] = out[2] = 1.0f;
	if (!base) return;

	static std::map<uint64_t, std::array<float, 3>> cache;
	const uint64_t key = ((uint64_t)(size_t)base) ^ ((uint64_t)(size_t)bright << 1);
	auto it = cache.find(key);
	if (it != cache.end())
	{
		out[0] = it->second[0]; out[1] = it->second[1]; out[2] = it->second[2];
		return;
	}

	std::vector<float> bp, gp;
	MeanGridFromTexture(base, true, bp);
	const bool haveBright = MeanGridFromTexture(bright, false, gp);
	MeanEmissionOfGrids(bp, haveBright ? gp.data() : nullptr, out);
	cache[key] = { out[0], out[1], out[2] };
}

//==========================================================================
//
// Emission textures: rtx/emission/<material>.png
//
// Which pixels of a texture give off light, in what colour, as a file. The
// glow maps, brightmaps and the auto-detector all infer that from art made
// for something else - the detector marks any bright texel - and none of them
// can be corrected for one texture without changing the others. A file per
// material can be, by a tool or by hand.
//
// Named after the canonical material name, the key the editor's overrides
// use, with the '#' of a tile name dropped and anything a file name cannot
// carry made '_': tile 4300 is "04300.png". RGB is the emission, used exactly
// as a glow map is; alpha, when there is any, masks it the same way.
//
// Looked up on every draw, so the answer - "there is no file" included - is
// kept until rtx_emission_reload.
//
//==========================================================================

struct RTXEmissionTexture
{
	ComPtr<ID3D12Resource> resource;
	int slot = -1;						// -1: no file, or it could not be read
	FString file;
	std::vector<float> grid;			// the mask on the mean-emission grid
	std::map<const void*, std::array<float, 3>> means;	// per picture drawn with it
};
static std::unordered_map<std::string, RTXEmissionTexture> rtxEmissionTextures;

static FString RTXEmissionFileName(const char* material)
{
	FString file;
	for (const char* p = material + (material[0] == '#'); *p; p++)
		file += (isalnum((unsigned char)*p) || *p == '_' || *p == '.' || *p == '-') ? *p : '_';
	return file + ".png";
}

static RTXEmissionTexture& RTXFindEmissionTexture(const char* material)
{
	auto found = rtxEmissionTextures.try_emplace(material);
	RTXEmissionTexture& e = found.first->second;
	if (!found.second) return e;

	e.file = RTXEmissionFileName(material);
	auto device = D3D12RenderDevice::Instance();
	FILE* f = device ? fopen((progdir + "rtx/emission/" + e.file).GetChars(), "rb") : nullptr;
	if (!f) return e;
	std::vector<uint8_t> bytes;
	uint8_t chunk[65536];
	for (size_t n; (n = fread(chunk, 1, sizeof(chunk), f)) > 0;) bytes.insert(bytes.end(), chunk, chunk + n);
	fclose(f);

	int w = 0, h = 0, channels = 0;
	uint8_t* rgba = stbi_load_from_memory(bytes.data(), (int)bytes.size(), &w, &h, &channels, 4);
	if (!rgba)
	{
		Printf(TEXTCOLOR_RED "rtx/emission/%s: not an image the engine can read\n", e.file.GetChars());
		return e;
	}
	// The GPU copy is BGRA8 like every other texture here; the file gives RGBA.
	for (size_t i = 0; i < (size_t)w * h; i++) std::swap(rgba[i * 4 + 0], rgba[i * 4 + 2]);
	// ponytail: one mip level, like the glow maps and the auto masks (the
	// path tracer samples level 0). Add a chain if minification aliasing shows.
	e.resource = device->UploadTexture2D(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, rgba);
	e.slot = device->AllocSrvSlot();
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	device->GetDevice()->CreateShaderResourceView(e.resource.Get(), &srv, device->SrvCpuHandle(e.slot));
	device->MirrorSrvToGpuHeap(e.slot);
	e.grid.resize((size_t)kMeanGrid * kMeanGrid * 3);
	MeanGridFromBGRA(rgba, w, h, false, e.grid.data());
	stbi_image_free(rgba);
	return e;
}

// The emission texture's slot for this material, or -1 without one. Also
// gives the average emission of the picture under it, as RTXMeanEmission
// does for a glow map.
int RTXEmissionTextureSlot(const char* material, FTexture* base, float meanOut[3])
{
	if (!material || !material[0]) return -1;
	RTXEmissionTexture& e = RTXFindEmissionTexture(material);
	if (e.slot < 0) return -1;
	auto it = e.means.find(base);
	if (it == e.means.end())
	{
		std::vector<float> bp;
		MeanGridFromTexture(base, true, bp);
		float m[3];
		MeanEmissionOfGrids(bp, e.grid.data(), m);
		it = e.means.emplace(base, std::array<float, 3>{ m[0], m[1], m[2] }).first;
	}
	for (int i = 0; i < 3; i++) meanOut[i] = it->second[i];
	return e.slot;
}

// The file a material's emission texture came from, or null if it has none.
const char* RTXEmissionTextureFile(const char* material)
{
	if (!material || !material[0]) return nullptr;
	auto it = rtxEmissionTextures.find(material);
	return it != rtxEmissionTextures.end() && it->second.slot >= 0 ? it->second.file.GetChars() : nullptr;
}

// Bumped when what a material resolves to can change: the capture's per-texture
// material cache (CaptureSceneDraw) keys on it.
int RTXMaterialGeneration = 0;

CCMD(rtx_emission_reload)
{
	RTXMaterialGeneration++;
	auto device = D3D12RenderDevice::Instance();
	for (auto& kv : rtxEmissionTextures)
	{
		if (device && kv.second.resource) device->DeferRelease(kv.second.resource);
		if (device) device->FreeSrvSlot(kv.second.slot);
	}
	rtxEmissionTextures.clear();
	// Materials are recaptured every frame, except the static world cache's,
	// which would keep the old emission until the level next changed.
	if (auto rt = device ? device->GetRaytracer() : nullptr) rt->InvalidateStaticWorld();
	Printf("emission textures dropped; rtx/emission/ is read again as materials are drawn\n");
}

CCMD(rtx_emission_list)
{
	int loaded = 0;
	for (const auto& kv : rtxEmissionTextures)
		if (kv.second.slot >= 0) { Printf("  %s <- rtx/emission/%s\n", kv.first.c_str(), kv.second.file.GetChars()); loaded++; }
	Printf("%d emission texture(s) loaded, %d material(s) looked up\n", loaded, (int)rtxEmissionTextures.size());
}

//==========================================================================
//
// The average emission of a whole ANIMATION, not of the frame on screen.
//
// Fire, explosions and blinking signs cycle through tiles whose brightness
// differs enormously - a flame frame with a tall plume against one that is
// mostly empty. RTXMeanEmission reports each of those honestly, and the light
// tree takes its node power from it, so every tile swap re-weighted the tree.
//
// That is not a local effect. The traversal probabilities are built from those
// weights, so changing one emitter's power changes which light every other
// surface picks: a fire outside the building measurably breathed the lighting
// of a closed room 60 units away. With the whole frame measured, emitters were
// 14% of the light here and swung about 70% of themselves peak to peak, which
// is the flicker.
//
// Averaging over the animation is the same trade RTXMeanEmission already makes
// within a texture, applied along time instead of across uv: an emitter's
// power is what it puts out over its cycle. The frame on screen is untouched -
// the visible sprite still animates, because what is drawn comes from the
// texture and the brightmap, not from this. Only the light does.
//
// Keyed on the animation base name, which is what the engine already collapses
// an animation's frames to, so the frames find each other with no list to keep.
// Each distinct frame counts once however often it is drawn, otherwise the
// average would drift towards whichever frame happened to be on screen most.
//
//==========================================================================

// Off by default: measured against the flicker it was written for, it made no
// difference (7.3% peak-to-peak against a 6.8/8.6% control), and it does move
// light levels, so it is not worth changing the lighting for. Kept because it
// is the right answer if an animation's own brightness ever is the problem.
CVAR(Bool, d3d12_rt_stable_emission, false, CVAR_ARCHIVE)

void RTXGroupMeanEmission(const char* animBase, const void* frameKey, float inout[3])
{
	if (!d3d12_rt_stable_emission || !animBase || !animBase[0]) return;

	struct Group
	{
		double sum[3] = { 0, 0, 0 };
		int count = 0;
		std::set<const void*> frames;
	};
	static std::map<std::string, Group> groups;

	Group& g = groups[animBase];
	// New frame of this animation: fold it in. Seen before: the average
	// already contains it, and adding it again would weight it by how often
	// it is drawn rather than by its share of the cycle.
	if (g.frames.insert(frameKey).second)
	{
		g.sum[0] += inout[0]; g.sum[1] += inout[1]; g.sum[2] += inout[2];
		g.count++;
	}
	if (g.count > 0)
	{
		inout[0] = (float)(g.sum[0] / g.count);
		inout[1] = (float)(g.sum[1] / g.count);
		inout[2] = (float)(g.sum[2] / g.count);
	}
}

void D3D12Raytracer::BuildSkyDistribution(const float* rgbBottomUp, int w, int h)
{
	mSkyDistValid = false;
	if (!rgbBottomUp || w <= 0 || h <= 0) return;

	std::vector<float> f((size_t)kSkyDistW * kSkyDistH, 0.0f);
	std::vector<int> counts((size_t)kSkyDistW * kSkyDistH, 0);

	// The file is bottom-to-top; row 0 of the distribution is the zenith, to
	// match how the shader indexes v.
	for (int y = 0; y < h; y++)
	{
		const int outRow = h - 1 - y;					// zenith-down order
		const int dy = (int)((int64_t)outRow * kSkyDistH / h);
		const double theta = (outRow + 0.5) * 3.14159265358979 / h;
		const double sinT = sin(theta);
		for (int x = 0; x < w; x++)
		{
			const float* p = rgbBottomUp + ((size_t)y * w + x) * 3;
			const double lum = 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
			const int dx = (int)((int64_t)x * kSkyDistW / w);
			f[(size_t)dy * kSkyDistW + dx] += (float)(lum * sinT);
			counts[(size_t)dy * kSkyDistW + dx]++;
		}
	}
	for (size_t i = 0; i < f.size(); i++)
		if (counts[i]) f[i] /= (float)counts[i];

	// Conditional CDFs, one row at a time, then the marginal over the rows.
	mSkyCondCdf.assign((size_t)kSkyDistH * (kSkyDistW + 1), 0.0f);
	mSkyMarginalCdf.assign(kSkyDistH + 1, 0.0f);
	std::vector<double> rowIntegral(kSkyDistH, 0.0);
	for (int y = 0; y < kSkyDistH; y++)
	{
		float* cdf = &mSkyCondCdf[(size_t)y * (kSkyDistW + 1)];
		double acc = 0;
		cdf[0] = 0.0f;
		for (int x = 0; x < kSkyDistW; x++)
		{
			acc += f[(size_t)y * kSkyDistW + x] / kSkyDistW;
			cdf[x + 1] = (float)acc;
		}
		rowIntegral[y] = acc;
		// A row that emits nothing still needs a usable CDF, or the search in
		// it would divide by zero. Uniform is the harmless choice; the marginal
		// gives such a row no weight anyway.
		if (acc > 0)
			for (int x = 1; x <= kSkyDistW; x++) cdf[x] = (float)(cdf[x] / acc);
		else
			for (int x = 0; x <= kSkyDistW; x++) cdf[x] = (float)x / kSkyDistW;
	}
	double total = 0;
	for (int y = 0; y < kSkyDistH; y++)
	{
		total += rowIntegral[y] / kSkyDistH;
		mSkyMarginalCdf[y + 1] = (float)total;
	}
	if (total <= 0)
	{
		Printf("RT: the sky has no light in it - sampling it by brightness is off\n");
		return;
	}
	for (int y = 1; y <= kSkyDistH; y++) mSkyMarginalCdf[y] = (float)(mSkyMarginalCdf[y] / total);

	// f, divided by this, is the pdf over the unit square.
	mSkyDistIntegral = (float)total;
	void* p = nullptr;
	mSkyMargGPU = mDevice->CreateUploadBuffer(mSkyMarginalCdf.size() * sizeof(float), &p);
	if (p) memcpy(p, mSkyMarginalCdf.data(), mSkyMarginalCdf.size() * sizeof(float));
	mSkyCondGPU = mDevice->CreateUploadBuffer(mSkyCondCdf.size() * sizeof(float), &p);
	if (p) memcpy(p, mSkyCondCdf.data(), mSkyCondCdf.size() * sizeof(float));
	if (!mSkyMargGPU || !mSkyCondGPU) return;

	mSkyDistValid = true;
	Printf("RT: sky sampled by brightness (%dx%d distribution, integral %.5f)\n",
		kSkyDistW, kSkyDistH, mSkyDistIntegral);
}

void D3D12Raytracer::TryLoadSkyHDRI()
{
	// Re-checked when the map changes, since the file is chosen by map label.
	extern const char* RTXCurrentMapLabel();
	FString label = RTXCurrentMapLabel();
	if (mSkyHdriMap.Compare(label) != 0)
	{
		mSkyHdriMap = label;
		mSkyHdriTried = false;
		// A map with no sky must not inherit the last one's picture.
		if (mSkyKeyMap.Compare(label) != 0) mSkyBackgroundKey = "";
		if (mSkyBoxMap.Compare(label) != 0)
		{
			mSkyBox = nullptr;
			mSkyBoxMap = "";	// so that coming back to that map finds its box again
		}
	}
	// Switched per level (d3d12_rt_sky_hdri): a level whose sky picture matches
	// the skyline's fingerprint but is not meant to look like it (another
	// palette, another mood) draws its own sky instead.
	static bool lastWanted = true;
	if (lastWanted != (bool)d3d12_rt_sky_hdri)
	{
		lastWanted = d3d12_rt_sky_hdri;
		mSkyHdriTried = false;
	}
	if (mSkyHdriTried) return;
	mSkyHdriTried = true;

	// Per level first, then per episode, then the shared one - and the shared
	// one only under the sky it was made for. It is a photograph of a city
	// standing in for Duke's Los Angeles skyline; drawn over a moon base, a
	// Redneck Rampage swamp or any other sky it is simply wrong.
	//
	//   rtx/sky_E1L1.pfm   this level
	//   rtx/sky_E1.pfm     this episode
	//   rtx/sky.pfm        levels whose sky picture is listed, by fingerprint,
	//                      in rtx/sky_backgrounds.txt
	//
	// None of them when the High Resolution Pack has a sky for it: that one is
	// shown (the user's choice, 2026-12-19).
	auto exists = [](const FString& p) { FILE* t = fopen(p.GetChars(), "rb"); if (t) fclose(t); return t != nullptr; };
	FString path;
	if (mSkyBox) path.Format("sky box %p, turned %g", mSkyBox, mSkyBoxTurn);
	else if (label.IsNotEmpty())
	{
		path.Format("%srtx/sky_%s.pfm", progdir.GetChars(), label.GetChars());
		if (!exists(path))
		{
			FString ep = label;
			ptrdiff_t cut = ep.IndexOf("L");
			if (cut > 0) ep.Truncate(cut);
			path.Format("%srtx/sky_%s.pfm", progdir.GetChars(), ep.GetChars());
			if (!exists(path)) path = "";
		}
	}
	if (path.IsEmpty() && mSkyBackgroundKey.IsNotEmpty())
	{
		bool listed = false;
		if (FILE* list = fopen((progdir + "rtx/sky_backgrounds.txt").GetChars(), "r"))
		{
			char line[256];
			while (!listed && fgets(line, sizeof line, list))
			{
				char key[64] = {};
				listed = sscanf(line, "%63s", key) == 1 && mSkyBackgroundKey.CompareNoCase(key) == 0;
			}
			fclose(list);
		}
		if (listed) path = progdir + "rtx/sky.pfm";
		else Printf("RT: no HDRI for this level's sky (background %s): drawing the game's own sky. "
			"List it in rtx/sky_backgrounds.txt to use rtx/sky.pfm here.\n", mSkyBackgroundKey.GetChars());
	}
	if (!d3d12_rt_sky_hdri && !mSkyBox) path = "";
	if (path.Compare(mSkyHdriPath) == 0) return;	// already showing it, or still none

	// Whatever was loaded belonged to another level.
	if (mSkyHdriSlot >= 0)
	{
		mDevice->FreeSrvSlot(mSkyHdriSlot);
		mSkyHdriSlot = -1;
	}
	if (mSkyHdri) mDevice->DeferRelease(mSkyHdri);
	mSkyHdri.Reset();
	mSkyDistValid = false;
	mSkyHdriPath = "";
	if (path.IsEmpty()) return;

	int w = 0, h = 0;
	std::vector<float> rgb;
	const double started = I_msTimeF();
	if (mSkyBox) BakeSkyBox(mSkyBox, mSkyBoxTurn, rgb, w, h);
	else
	{
	FILE* f = fopen(path.GetChars(), "rb");
	if (!f) return;
	char header[3] = {};
	float scale = 0;
	if (fscanf(f, "%2s %d %d %f", header, &w, &h, &scale) != 4 || strcmp(header, "PF") != 0 || w <= 0 || h <= 0 || w > 16384 || h > 16384)
	{
		fclose(f);
		Printf("RT: %s has an unsupported format\n", path.GetChars());
		return;
	}
	fgetc(f);	// single whitespace after the scale

	rgb.resize((size_t)w * h * 3);
	if (fread(rgb.data(), sizeof(float), rgb.size(), f) != rgb.size())
	{
		fclose(f);
		Printf("RT: %s is truncated\n", path.GetChars());
		return;
	}
	fclose(f);
	}

	// PFM stores rows bottom-to-top; expand to RGBA float, flipped.
	std::vector<float> rgba((size_t)w * h * 4);
	for (int y = 0; y < h; y++)
	{
		const float* src = rgb.data() + (size_t)(h - 1 - y) * w * 3;
		float* dst = rgba.data() + (size_t)y * w * 4;
		for (int x = 0; x < w; x++)
		{
			dst[x * 4 + 0] = src[x * 3 + 0];
			dst[x * 4 + 1] = src[x * 3 + 1];
			dst[x * 4 + 2] = src[x * 3 + 2];
			dst[x * 4 + 3] = 1.0f;
		}
	}

	BuildSkyDistribution(rgb.data(), w, h);
	mSkyHdri = mDevice->UploadTexture2D(w, h, DXGI_FORMAT_R32G32B32A32_FLOAT, rgba.data());
	mSkyHdriSlot = mDevice->AllocSrvSlot();
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	mDevice->GetDevice()->CreateShaderResourceView(mSkyHdri.Get(), &srv, mDevice->SrvCpuHandle(mSkyHdriSlot));
	mDevice->MirrorSrvToGpuHeap(mSkyHdriSlot);
	mSkyHdriPath = path;
	Printf("RT: loaded equirect sky HDRI (%dx%d) from %s in %.0f ms\n", w, h, path.GetChars(), I_msTimeF() - started);
}

void D3D12Raytracer::SetSceneViewpoint(const HWViewpointUniforms& vp)
{
	if (mHasViewpoint) return;
	memcpy(mProjMatrix, vp.mProjectionMatrix.get(), sizeof mProjMatrix);
	memcpy(mViewMatrix, vp.mViewMatrix.get(), sizeof mViewMatrix);
	// same component order as the captured vertex positions
	mCameraWorld[0] = vp.mCameraPos.X;
	mCameraWorld[1] = vp.mCameraPos.Y;
	mCameraWorld[2] = vp.mCameraPos.Z;
	mHasViewpoint = true;
}

static uint32_t PackNormal(const float* n);

// Writes a cached displaced surface into the resident region. Its materials
// are written by the draw each frame (CaptureDraw), since the material list is
// rebuilt every frame.
void D3D12Raytracer::WriteRegionEntry(RTDisplaced& e, uint32_t first, uint64_t key)
{
	mRegionOps[mGeomSlot ^ 1].push_back({ key, first, (uint32_t)(e.pos.size() / 9), false });
	const uint32_t tris = (uint32_t)(e.pos.size() / 9);
	e.regionFirst = first;
	if (!mRegionReplaying) MarkRegionDirty(first, tris);
	for (uint32_t t = 0; t < tris; t++)
	{
		const uint32_t base = (first + t) * 3;
		memcpy(mPositionsMap + (size_t)base * 12, &e.pos[(size_t)t * 9], 36);
		RTAttrCPU a[3] = {};
		for (int k = 0; k < 3; k++)
		{
			a[k].u = e.uv[(size_t)t * 6 + k * 2];
			a[k].v = e.uv[(size_t)t * 6 + k * 2 + 1];
			a[k].color = e.shade;
			a[k].pad = e.smooth ? PackNormal(&e.nrm[(size_t)t * 9 + k * 3]) : 0u;
		}
		memcpy(mAttrsMap + (size_t)base * sizeof(RTAttrCPU), a, sizeof a);
	}
}

// Start of a frame: what was drawn last frame but is not resident yet moves
// into the region - into a hole one left behind if it fits, else at the end.
// When more than half the region is holes it is packed afresh.
void D3D12Raytracer::PlaceDisplacedRegion()
{
	mNumVertices = mRegionTris * 3;
	mNumTriangles = mRegionTris;
	uint32_t holes = 0;
	for (const auto& h : mRegionFree) holes += h.second;
	if (holes > 32768 && holes * 2 > mRegionTris)
	{
		mCacheStats.repacks++;
		mRegionResident.clear();
		for (auto& e : mDisplaceCache)
			if (e.second.regionFirst != UINT32_MAX)
			{
				e.second.regionFirst = UINT32_MAX;
				mRegionPending.push_back(e.first);
			}
		mRegionFree.clear();
		mRegionTris = 0;
		mNumVertices = mNumTriangles = 0;
	}
	for (uint64_t key : mRegionPending)
	{
		auto it = mDisplaceCache.find(key);
		if (it == mDisplaceCache.end() || it->second.regionFirst != UINT32_MAX) continue;
		RTDisplaced& e = it->second;
		const uint32_t tris = (uint32_t)(e.pos.size() / 9);
		if (!tris || e.facing.size() != tris) continue;
		uint32_t first = UINT32_MAX;
		for (auto& h : mRegionFree)
			if (h.second >= tris)
			{
				first = h.first;
				h.first += tris;
				h.second -= tris;
				break;
			}
		if (first == UINT32_MAX)
		{
			EnsureGeometryCapacity(tris * 3);
			first = mRegionTris;
			mRegionTris += tris;
			mNumVertices = mRegionTris * 3;
			mNumTriangles = mRegionTris;
		}
		WriteRegionEntry(e, first, key);
		mRegionResident.push_back({ key, &e });
		mCacheStats.placed++;
	}
	mRegionPending.clear();
	mRegionFree.erase(std::remove_if(mRegionFree.begin(), mRegionFree.end(),
		[](const std::pair<uint32_t, uint32_t>& h) { return h.second == 0; }), mRegionFree.end());
}

// End of the capture: resident surfaces nobody drew this frame (out of view, a
// door that moved, a setting that changed) are collapsed to nothing - their
// triangles still hold last frame's material numbers - and their space is
// freed for the next frame.
void D3D12Raytracer::FinishDisplacedRegion()
{
	if (!mRegionTris) return;
	static const float zero[9] = {};
	size_t keep = 0;
	for (auto& r : mRegionResident)
	{
		RTDisplaced& e = *r.second;
		if (e.regionFirst == UINT32_MAX) continue;		// already let go
		if (e.drawnFrame == mCaptureFrame) { mRegionResident[keep++] = r; continue; }
		const uint32_t tris = (uint32_t)(e.pos.size() / 9);
		for (uint32_t t = 0; t < tris; t++)
			memcpy(mPositionsMap + (size_t)(e.regionFirst + t) * 36, zero, 36);
		MarkRegionDirty(e.regionFirst, tris);
		mRegionOps[mGeomSlot ^ 1].push_back({ r.first, e.regionFirst, tris, true });
		mRegionFree.push_back({ e.regionFirst, tris });
		e.regionFirst = UINT32_MAX;
		mCacheStats.freed++;
	}
	mRegionResident.resize(keep);
}

// One acceleration structure for the whole region. Blocks of 64k triangles
// rebuilt only when touched cost the GPU less to build, but the region is
// placed wherever there is room, so the blocks overlapped in space and every
// ray walked several: the trace got 2.5x dearer (E1L5, 5 -> 12.5 ms).
static constexpr uint32_t kRegionChunk = 1u << 28;

void D3D12Raytracer::MarkRegionDirty(uint32_t first, uint32_t tris)
{
	if (!tris) return;
	const uint32_t last = (first + tris - 1) / kRegionChunk;
	if (mRegionBlas.size() <= last) mRegionBlas.resize(last + 1);
	for (uint32_t c = first / kRegionChunk; c <= last; c++) mRegionBlas[c].dirty = true;
}

void D3D12Raytracer::UseGeometrySet(int slot)
{
	mGeomSlot = slot;
	mPositions = mPosSet[slot]; mAttrs = mAttrSet[slot]; mTriMats = mTriSet[slot];
	mPositionsMap = mPosMapSet[slot]; mAttrsMap = mAttrMapSet[slot]; mTriMatsMap = mTriMapSet[slot];
}

void D3D12Raytracer::EnsureGeometryCapacity(uint32_t vertices)
{
	if (mNumVertices + vertices <= mVertexCapacity) return;

	uint32_t newCapacity = mVertexCapacity ? mVertexCapacity : 65536;
	while (mNumVertices + vertices > newCapacity) newCapacity *= 2;

	auto grow = [&](ComPtr<ID3D12Resource>& buffer, uint8_t*& map, size_t elemSize, size_t copyElems)
	{
		void* newMap = nullptr;
		// CPU-cached: growing copies the region out of the old buffer, and out of
		// write-combined memory that read was most of a 140 ms stall (E1L5).
		auto newBuffer = mDevice->CreateUploadBuffer(newCapacity * elemSize, &newMap, d3d12_rt_cached_geometry);
		if (map && copyElems) memcpy(newMap, map, copyElems * elemSize);
		if (buffer) mDevice->DeferRelease(buffer);
		buffer = newBuffer;
		map = (uint8_t*)newMap;
	};
	// This frame's set keeps everything written so far; the other set only
	// what outlives a frame (the resident region, the static prefix) - the rest
	// of it is rewritten when its frame comes. Its old buffers may still be in
	// use by the GPU: they are only read here, and released later.
	const int cur = mGeomSlot, other = mGeomSlot ^ 1;
	const uint32_t keep = (std::max)(mRegionTris * 3, mStaticVertices), keepTris = (std::max)(mRegionTris, mStaticTriangles);
	grow(mPosSet[cur], mPosMapSet[cur], 12, mNumVertices);
	grow(mAttrSet[cur], mAttrMapSet[cur], sizeof(RTAttrCPU), mNumVertices);
	grow(mTriSet[cur], mTriMapSet[cur], sizeof(uint32_t), mNumTriangles);
	grow(mPosSet[other], mPosMapSet[other], 12, (std::min)(keep, mVertexCapacity));
	grow(mAttrSet[other], mAttrMapSet[other], sizeof(RTAttrCPU), (std::min)(keep, mVertexCapacity));
	grow(mTriSet[other], mTriMapSet[other], sizeof(uint32_t), (std::min)(keepTris, mVertexCapacity));
	mVertexCapacity = newCapacity;
	UseGeometrySet(cur);
}

// Works out how far a draw's vertices moved since the previous frame, for the
// motion vectors. Ray Reconstruction otherwise reprojects a moving sprite or a
// lift from whatever was behind it, which is what a ghost trail is.
//
// A draw is recognised by what it belongs to: an actor, or a map surface. One
// of those can be several draws, in an order that varies between frames, so
// every candidate from last frame is tried and the closest one wins.
// A texture's height map for displacement: its brightness, stretched over the
// 2nd..98th percentile so one dark crack or bright speck does not decide the
// range, and blurred once so single texels do not become spikes. Made the
// first time a texture is displaced, and kept.
// The height map averaged down level by level (wrapping at the edges, since
// textures tile).
static void BuildHeightMips(D3D12Raytracer::RTHeightMap& hm)
{
	hm.mips.clear();
	hm.mips.push_back({ hm.w, hm.h, hm.v });
	while (hm.mips.back().w > 1 || hm.mips.back().h > 1)
	{
		const auto& src = hm.mips.back();
		D3D12Raytracer::RTHeightLevel dst;
		dst.w = (std::max)(1, src.w / 2);
		dst.h = (std::max)(1, src.h / 2);
		dst.v.resize((size_t)dst.w * dst.h);
		for (int y = 0; y < dst.h; y++)
			for (int x = 0; x < dst.w; x++)
			{
				float sum = 0;
				for (int dy = 0; dy < 2; dy++)
					for (int dx = 0; dx < 2; dx++)
						sum += src.v[(size_t)((y * 2 + dy) % src.h) * src.w + (x * 2 + dx) % src.w];
				dst.v[(size_t)y * dst.w + x] = sum * 0.25f;
			}
		// Stretched back to the full 0..1 range: averaging flattens a level, and a
		// coarse grid reading it got a fraction of the relief - walls looked
		// barely displaced at all.
		std::vector<float> sorted = dst.v;
		std::sort(sorted.begin(), sorted.end());
		const float lo = sorted[sorted.size() * 2 / 100], hi = sorted[(sorted.size() * 98) / 100];
		if (hi - lo > 1e-4f)
			for (float& x : dst.v) x = std::clamp((x - lo) / (hi - lo), 0.0f, 1.0f);
		hm.mips.push_back(std::move(dst));
	}
}

const D3D12Raytracer::RTHeightMap* D3D12Raytracer::HeightMapFor(const char* name)
{
	auto it = mHeightMaps.find(name);
	if (it != mHeightMaps.end()) return it->second.w > 0 ? &it->second : nullptr;
	RTHeightMap& hm = mHeightMaps[name];
	FTextureID id = TexMan.CheckForTexture(name, ETextureType::Any);
	FGameTexture* gt = id.isValid() ? TexMan.GetGameTexture(id) : nullptr;
	if (!gt || !gt->GetTexture()) return nullptr;
	// The High Resolution Pack's picture when there is one: its normal map
	// says the shape outright, and failing that its detail beats the 8-bit tile.
	extern FGameTexture* RTXReplacementForTile(int);
	if (FGameTexture* rep = RTXReplacementForTile(id.GetIndex()))
	{
		if (rep->GetNormalmap() && HeightFromNormalMap(rep, hm))
		{
			Printf("RT: displacement for %s from the pack's normal map (%dx%d)\n", name, hm.w, hm.h);
			BuildHeightMips(hm);
			return &hm;
		}
		if (rep->GetTexture()) gt = rep;
	}
	FTextureBuffer buf = gt->GetTexture()->CreateTexBuffer(0, CTF_ProcessData);
	if (!buf.mBuffer || buf.mWidth <= 0 || buf.mHeight <= 0) return nullptr;
	const int w = buf.mWidth, h = buf.mHeight;
	std::vector<float> lum((size_t)w * h);
	for (int i = 0; i < w * h; i++)
		lum[i] = 0.2126f * buf.mBuffer[i * 4 + 2] + 0.7152f * buf.mBuffer[i * 4 + 1] + 0.0722f * buf.mBuffer[i * 4 + 0];
	std::vector<float> sorted = lum;
	std::sort(sorted.begin(), sorted.end());
	const float lo = sorted[sorted.size() * 2 / 100], hi = sorted[sorted.size() * 98 / 100];
	const float range = (std::max)(hi - lo, 1.0f);
	hm.v.resize(lum.size());
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++)
		{
			float sum = 0;
			for (int dy = -1; dy <= 1; dy++)
				for (int dx = -1; dx <= 1; dx++)
					sum += lum[(size_t)((y + dy + h) % h) * w + (x + dx + w) % w];
			hm.v[(size_t)y * w + x] = std::clamp((sum / 9.0f - lo) / range, 0.0f, 1.0f);
		}
	hm.w = w;
	hm.h = h;
	BuildHeightMips(hm);
	return &hm;
}

// In-place radix-2 FFT over n complex values spaced `stride` apart.
static void FFT1(std::complex<float>* a, int n, int stride, bool inverse)
{
	for (int i = 1, j = 0; i < n; i++)
	{
		int bit = n >> 1;
		for (; j & bit; bit >>= 1) j ^= bit;
		j ^= bit;
		if (i < j) std::swap(a[i * stride], a[j * stride]);
	}
	for (int len = 2; len <= n; len <<= 1)
	{
		const float ang = 6.28318530718f / len * (inverse ? 1.0f : -1.0f);
		const std::complex<float> wl(cosf(ang), sinf(ang));
		for (int i = 0; i < n; i += len)
		{
			std::complex<float> w(1.0f, 0.0f);
			for (int k = 0; k < len / 2; k++, w *= wl)
			{
				const auto u = a[(i + k) * stride], v = a[(i + k + len / 2) * stride] * w;
				a[(i + k) * stride] = u + v;
				a[(i + k + len / 2) * stride] = u - v;
			}
		}
	}
	if (inverse)
		for (int i = 0; i < n; i++) a[i * stride] /= (float)n;
}

static void FFT2(std::vector<std::complex<float>>& a, int w, int h, bool inverse)
{
	for (int y = 0; y < h; y++) FFT1(&a[(size_t)y * w], w, 1, inverse);
	for (int x = 0; x < w; x++) FFT1(&a[x], h, w, inverse);
}

// Height from a tangent-space normal map: the normals give the slope at every
// texel, and the surface whose slopes those are is found exactly in the
// frequency domain (Frankot & Chellappa 1988), wrapping as the texture does.
// Worked at up to 256x256: the walls are not split finer than that anyway.
//
// Normal maps disagree about which way green points. Both readings are solved,
// and the one that agrees better with the picture - lit rock is raised rock -
// is kept, rather than trusting a convention nothing in the file records.
bool D3D12Raytracer::HeightFromNormalMap(FGameTexture* rep, RTHeightMap& hm)
{
	FTextureBuffer nbuf = rep->GetNormalmap()->CreateTexBuffer(0, CTF_ProcessData);
	if (!nbuf.mBuffer || nbuf.mWidth <= 0 || nbuf.mHeight <= 0) return false;
	auto pow2Below = [](int v) { int p = 1; while (p * 2 <= v && p < 256) p *= 2; return p; };
	const int w = pow2Below(nbuf.mWidth), h = pow2Below(nbuf.mHeight);
	std::vector<std::complex<float>> gx((size_t)w * h), gy((size_t)w * h);
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++)
		{
			// Box-average the texels that fall in this cell.
			const int x0 = x * nbuf.mWidth / w, x1 = (std::max)(x0 + 1, (x + 1) * nbuf.mWidth / w);
			const int y0 = y * nbuf.mHeight / h, y1 = (std::max)(y0 + 1, (y + 1) * nbuf.mHeight / h);
			float n[3] = { 0, 0, 0 };
			for (int yy = y0; yy < y1; yy++)
				for (int xx = x0; xx < x1; xx++)
				{
					const uint8_t* t = &nbuf.mBuffer[((size_t)yy * nbuf.mWidth + xx) * 4];
					n[0] += t[2] / 127.5f - 1.0f;
					n[1] += t[1] / 127.5f - 1.0f;
					n[2] += t[0] / 127.5f - 1.0f;
				}
			const float nz = (std::max)(n[2], 0.1f * (std::fabs(n[0]) + std::fabs(n[1])) + 1e-3f);
			gx[(size_t)y * w + x] = -n[0] / nz;		// dh/dx
			gy[(size_t)y * w + x] = n[1] / nz;		// dh/drow, green pointing up the image
		}
	FFT2(gx, w, h, false);
	FFT2(gy, w, h, false);
	auto solve = [&](float ySign)
	{
		std::vector<std::complex<float>> H((size_t)w * h);
		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++)
			{
				const float u = 6.28318530718f * (x <= w / 2 ? x : x - w) / w;
				const float v = 6.28318530718f * (y <= h / 2 ? y : y - h) / h;
				const float d = u * u + v * v;
				const size_t i = (size_t)y * w + x;
				H[i] = d > 0 ? (std::complex<float>(0, -u) * gx[i] + std::complex<float>(0, -v) * gy[i] * ySign) / d
					: std::complex<float>(0, 0);
			}
		FFT2(H, w, h, true);
		std::vector<float> out(H.size());
		for (size_t i = 0; i < H.size(); i++) out[i] = H[i].real();
		return out;
	};
	std::vector<float> up = solve(1.0f), down = solve(-1.0f);

	// The picture at the same size, to choose between the two readings.
	std::vector<float> lum((size_t)w * h, 0.0f);
	if (rep->GetTexture())
	{
		FTextureBuffer cbuf = rep->GetTexture()->CreateTexBuffer(0, CTF_ProcessData);
		if (cbuf.mBuffer && cbuf.mWidth > 0 && cbuf.mHeight > 0)
			for (int y = 0; y < h; y++)
				for (int x = 0; x < w; x++)
				{
					const uint8_t* t = &cbuf.mBuffer[((size_t)(y * cbuf.mHeight / h) * cbuf.mWidth + x * cbuf.mWidth / w) * 4];
					lum[(size_t)y * w + x] = 0.2126f * t[2] + 0.7152f * t[1] + 0.0722f * t[0];
				}
	}
	auto correlation = [&](const std::vector<float>& a)
	{
		double ma = 0, mb = 0, sab = 0, saa = 0, sbb = 0;
		for (size_t i = 0; i < a.size(); i++) { ma += a[i]; mb += lum[i]; }
		ma /= a.size(); mb /= a.size();
		for (size_t i = 0; i < a.size(); i++)
		{
			sab += (a[i] - ma) * (lum[i] - mb);
			saa += (a[i] - ma) * (a[i] - ma);
			sbb += (lum[i] - mb) * (lum[i] - mb);
		}
		return saa > 0 && sbb > 0 ? sab / sqrt(saa * sbb) : 0.0;
	};
	const double cu = correlation(up), cd = correlation(down);
	std::vector<float>& best = cu >= cd ? up : down;
	if ((cu >= cd ? cu : cd) < 0)
		for (float& f : best) f = -f;		// inverted as well: lit is still raised

	std::vector<float> sorted = best;
	std::sort(sorted.begin(), sorted.end());
	const float lo = sorted[sorted.size() * 2 / 100], hi = sorted[sorted.size() * 98 / 100];
	const float range = (std::max)(hi - lo, 1e-6f);
	hm.v.resize(best.size());
	for (size_t i = 0; i < best.size(); i++) hm.v[i] = std::clamp((best[i] - lo) / range, 0.0f, 1.0f);
	hm.w = w;
	hm.h = h;
	return true;
}

// Bilinear, wrapping: the texture repeats across a wall.
static float SampleHeightPlain(const D3D12Raytracer::RTHeightMap& hm, float u, float v, int level)
{
	const D3D12Raytracer::RTHeightLevel& m = hm.mips.empty() ? D3D12Raytracer::RTHeightLevel{ hm.w, hm.h, hm.v }
		: hm.mips[std::clamp(level, 0, (int)hm.mips.size() - 1)];
	const float x = (u - floorf(u)) * m.w - 0.5f, y = (v - floorf(v)) * m.h - 0.5f;
	const int x0 = (int)floorf(x), y0 = (int)floorf(y);
	const float fx = x - x0, fy = y - y0;
	auto at = [&](int xx, int yy) { return m.v[(size_t)((yy % m.h + m.h) % m.h) * m.w + (xx % m.w + m.w) % m.w]; };
	return (at(x0, y0) * (1 - fx) + at(x0 + 1, y0) * fx) * (1 - fy) + (at(x0, y0 + 1) * (1 - fx) + at(x0 + 1, y0 + 1) * fx) * fy;
}

// The shader's pcg_hash, bit for bit.
static uint32_t PcgHash(uint32_t v)
{
	const uint32_t state = v * 747796405u + 2891336453u;
	const uint32_t word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

// Random tiling (hex tiling, after Heitz & Neyret / Mikkelsen): the plane is
// cut into a triangle grid; each grid vertex takes the texture at its own
// random offset, and a point blends the three around it, weighted towards the
// nearest. Must match hexTaps() in the shader exactly, or the relief and the
// picture disagree.
static void HexTaps(float u, float v, float tu[3], float tv[3], float w[3])
{
	const float su = u * 2.0f, sv = v * 2.0f;
	const float kx = su, ky = -0.57735027f * su + 1.15470054f * sv;
	const float bx = floorf(kx), by = floorf(ky);
	const float fx = kx - bx, fy = ky - by, fz = 1.0f - fx - fy;
	int vx[3], vy[3];
	if (fz > 0) { w[0] = fz; w[1] = fy; w[2] = fx; vx[0] = (int)bx; vy[0] = (int)by; vx[1] = (int)bx; vy[1] = (int)by + 1; vx[2] = (int)bx + 1; vy[2] = (int)by; }
	else { w[0] = -fz; w[1] = 1.0f - fy; w[2] = 1.0f - fx; vx[0] = (int)bx + 1; vy[0] = (int)by + 1; vx[1] = (int)bx + 1; vy[1] = (int)by; vx[2] = (int)bx; vy[2] = (int)by + 1; }
	float sum = 0;
	for (int k = 0; k < 3; k++)
	{
		const uint32_t h = PcgHash((uint32_t)vx[k] * 73856093u ^ (uint32_t)vy[k] * 19349663u);
		tu[k] = u + (h & 0xffff) / 65535.0f;
		tv[k] = v + (h >> 16) / 65535.0f;
		const float w2 = w[k] * w[k];
		w[k] = w2 * w2;
		sum += w[k];
	}
	for (int k = 0; k < 3; k++) w[k] /= (std::max)(sum, 1e-12f);
}

static float SampleHeight(const D3D12Raytracer::RTHeightMap& hm, float u, float v, bool randomTile, int level)
{
	if (!randomTile) return SampleHeightPlain(hm, u, v, level);
	float tu[3], tv[3], w[3];
	HexTaps(u, v, tu, tv, w);
	return SampleHeightPlain(hm, tu[0], tv[0], level) * w[0] + SampleHeightPlain(hm, tu[1], tv[1], level) * w[1]
		+ SampleHeightPlain(hm, tu[2], tv[2], level) * w[2];
}

// Which level of the height map a grid of this spacing should read: one whose
// texels are about the grid's own size. Reading the full map at every sixth
// unit picked single texels of fine noise - neighbouring points landed on
// unrelated heights and the surface became a field of spikes.
static int HeightLevelFor(const D3D12Raytracer::RTHeightMap& hm, float cell, const float* dPdu, const float* dPdv)
{
	const float lu = sqrtf(dPdu[0] * dPdu[0] + dPdu[1] * dPdu[1] + dPdu[2] * dPdu[2]);
	const float lv = sqrtf(dPdv[0] * dPdv[0] + dPdv[1] * dPdv[1] + dPdv[2] * dPdv[2]);
	const float texels = (std::max)(lu > 1e-6f ? cell / lu * hm.w : 0.0f, lv > 1e-6f ? cell / lv * hm.h : 0.0f);
	// One level finer than the grid's own spacing: a little aliasing, much more relief.
	return texels > 2.0f ? (int)floorf(log2f(texels)) - 1 : 0;
}

// A displaced surface's smooth shading normal in RTAttrCPU::pad.
static uint32_t PackNormal(const float* n)
{
	return PackOctNormal(n);
}

// The smooth normal of a displaced surface at a point: the plane's own
// tangents (world units per texture unit) tilted by the height map's slope.
// Taken from the height map rather than the neighbouring triangles, so it is
// the same on both sides of every edge - no facets, no seams.
static void DisplacedNormal(const D3D12Raytracer::RTHeightMap& hm, const float* dPdu, const float* dPdv,
	const float* out, float amount, const float* uv, float* n, bool randomTile, int level)
{
	const float eu = (float)(1 << level) / hm.w, ev = (float)(1 << level) / hm.h;
	const float ddu = amount * (SampleHeight(hm, uv[0] + eu, uv[1], randomTile, level) - SampleHeight(hm, uv[0] - eu, uv[1], randomTile, level)) / (2 * eu);
	const float ddv = amount * (SampleHeight(hm, uv[0], uv[1] + ev, randomTile, level) - SampleHeight(hm, uv[0], uv[1] - ev, randomTile, level)) / (2 * ev);
	float su[3], sv[3];
	for (int a = 0; a < 3; a++)
	{
		su[a] = dPdu[a] + out[a] * ddu;
		sv[a] = dPdv[a] + out[a] * ddv;
	}
	n[0] = su[1] * sv[2] - su[2] * sv[1];
	n[1] = su[2] * sv[0] - su[0] * sv[2];
	n[2] = su[0] * sv[1] - su[1] * sv[0];
	const float len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
	if (len < 1e-12f) { n[0] = out[0]; n[1] = out[1]; n[2] = out[2]; return; }
	const float s = (n[0] * out[0] + n[1] * out[1] + n[2] * out[2]) < 0 ? -1.0f / len : 1.0f / len;
	for (int a = 0; a < 3; a++) n[a] *= s;
}

// World-space tangents of a planar, affinely textured triangle: how far the
// surface moves per unit of u and of v. False when the mapping is degenerate.
static bool TextureTangents(const float* p0, const float* p1, const float* p2,
	const float* t0, const float* t1, const float* t2, float* dPdu, float* dPdv)
{
	const float du1 = t1[0] - t0[0], dv1 = t1[1] - t0[1], du2 = t2[0] - t0[0], dv2 = t2[1] - t0[1];
	const float det = du1 * dv2 - du2 * dv1;
	if (fabsf(det) < 1e-12f) return false;
	for (int a = 0; a < 3; a++)
	{
		const float e1 = p1[a] - p0[a], e2 = p2[a] - p0[a];
		dPdu[a] = (e1 * dv2 - e2 * dv1) / det;
		dPdv[a] = (e2 * du1 - e1 * du2) / det;
	}
	return true;
}


// One vertex's share of the scene checksum (see DispatchAndComposite): the
// same mix and quarter-unit quantisation it always used, summed per vertex so
// the order of capture does not matter.
static uint64_t RTVertexHash(const float* p)
{
	// Truncation after the half, not llround: that was a library call per
	// component, 4% of the frame. Only frame-to-frame consistency matters.
	auto quant = [](float f) -> uint64_t { f *= 4.0f; return (uint64_t)(int64_t)(f + (f < 0 ? -0.5f : 0.5f)); };
	uint64_t v = quant(p[0]) * 3 + quant(p[1]) * 5 + quant(p[2]) * 7;
	v ^= v >> 33; v *= 0xff51afd7ed558ccdull;
	v ^= v >> 33; v *= 0xc4ceb9fe1a85ec53ull;
	return v ^ (v >> 33);
}

static const uint64_t kMotionSurface = 1ull << 47;	// above any user-space pointer

// attrs: where the draw's attributes are staged; by default the mapped buffer.
void D3D12Raytracer::NoteDrawMotion(uint64_t key, uint32_t vertexFirst, uint32_t posFirst, RTAttrCPU* attrs)
{
	const uint32_t count = mNumVertices - vertexFirst;
	const float* cur = mMotionPos.data() + posFirst;
	const float* from = nullptr;
	float best = d3d12_rt_dlss_cut * d3d12_rt_dlss_cut;
	// Every draw of the same thing last frame (an enemy's surfaces, a wall's parts).
	auto it = std::lower_bound(mMotionPrevDraws.begin(), mMotionPrevDraws.end(), key,
		[](const RTMotionDraw& d, uint64_t k) { return d.key < k; });
	for (; it != mMotionPrevDraws.end() && it->key == key; ++it)
	{
		if (it->count != count) continue;
		const float* prev = mMotionPrevPos.data() + it->first;
		if (memcmp(prev, cur, count * 12) == 0)
		{
			from = nullptr;		// the usual answer: it did not move
			break;
		}
		float worst = 0;
		for (uint32_t i = 0; i < count * 3; i += 3)
		{
			const float dx = cur[i] - prev[i], dy = cur[i + 1] - prev[i + 1], dz = cur[i + 2] - prev[i + 2];
			worst = (std::max)(worst, dx * dx + dy * dy + dz * dz);
		}
		if (worst < best)
		{
			best = worst;
			from = prev;
		}
	}

	mMotionDraws.push_back({ key, posFirst, count });

	if (!from) return;
	if (!attrs) attrs = (RTAttrCPU*)mAttrsMap + vertexFirst;
	for (uint32_t v = 0; v < count; v++)
		for (int c = 0; c < 3; c++)
			attrs[v].motion[c] = cur[v * 3 + c] - from[v * 3 + c];
}

void D3D12Raytracer::CaptureDraw(const void* vertices, size_t stride, size_t posOffset, size_t uvOffset,
	int dt, int first, int count, const RTCaptureMaterial& material, uint32_t shadeColor,
	const char* materialName, const float* drawNormal, bool isSpriteDraw,
	bool isViewOwnedSprite, uint32_t surfaceId, const char* spriteClass, const void* spriteOwner,
	const uint32_t* modelNormals, const uint8_t* modelEmitters, bool hudModel)
{
	struct Timed { uint64_t& total; uint64_t start; ~Timed() { total += __rdtsc() - start; } } timed{ mCaptureDrawTicks, __rdtsc() };
	if (count < 3) return;

	int numTris;
	switch (dt)
	{
	case DT_Triangles: numTris = count / 3; break;
	case DT_TriangleFan:
	case DT_TriangleStrip: numTris = count - 2; break;
	default: return;
	}
	if (numTris <= 0) return;

	EnsureGeometryCapacity(numTris * 3);

	const char* name = materialName ? materialName : "";

	// editor overrides + hover/selection highlight are applied here so the
	// emissive persistence cache can store the pristine material
	RTCaptureMaterial applied = material;
	ApplyMaterialOverride(name, applied, mDevice->GetWhiteSrvSlot());
	// This level's own setting for the texture ("@SHRAPNEL:#00217"): a texture
	// that is a lamp in one map can be a building's wall in another.
	if (!mMapTexOverrides.empty())
	{
		auto m = mMapTexOverrides.find(name);
		if (m != mMapTexOverrides.end()) ApplyMaterialOverride(m->second.c_str(), applied, mDevice->GetWhiteSrvSlot());
	}
	// A polygon's own setting wins over the one shared by everything using the
	// same texture, so one wall can be lit without lighting all its siblings.
	FString surfaceKey;
	if (surfaceId != RTX_SURF_NONE && mOverriddenSurfaces.count(surfaceId))
	{
		surfaceKey = SurfaceKeyName(surfaceId);
		ApplyMaterialOverride(surfaceKey.GetChars(), applied, mDevice->GetWhiteSrvSlot());
		if (name[0]) mOverriddenSurfaceTex[surfaceKey.GetChars()] = name;
	}
	// Rain rings only where rain falls: on a floor under the open sky. Set on a
	// texture, they also reached every indoor pool drawn with it (the water
	// tile). A polygon's own ripples are kept wherever it is.
	if (applied.ripples > 0 && (surfaceId & RTX_SURF_KIND) == RTX_SURF_FLAT && !(surfaceId & 1u))
	{
		extern bool RTXSectorRainedOn(int sectnum);
		auto own = surfaceKey.IsNotEmpty() ? mOverrides.find(surfaceKey.GetChars()) : mOverrides.end();
		if ((own == mOverrides.end() || own->second.ripples <= 0) && !RTXSectorRainedOn((int)((surfaceId & RTX_SURF_INDEX) / 2u)))
			applied.ripples = 0;
	}
	if (surfaceId != RTX_SURF_NONE && name[0] && EditorActive()) mTexSurfacesBuild[name].insert(surfaceId);
	// Only the selection is tinted. Hovering still reports the material in the
	// panel, but tinting on hover repaints whatever the crosshair crosses,
	// which makes it hard to judge the lighting you are actually editing.
	if (surfaceId != RTX_SURF_NONE && surfaceKey.IsEmpty() && EditorActive())
		surfaceKey = SurfaceKeyName(surfaceId);
	const bool surfaceSelected = surfaceKey.IsNotEmpty() &&
		GetHighlightFor(surfaceKey.GetChars()) == 2;
	const bool inScope = mScopeTexture.IsNotEmpty() && EditorActive() && mScopeTexture.Compare(name) == 0;
	if (GetHighlightFor(name) == 2 || surfaceSelected || inScope)
		applied.emissiveTint = (applied.emissiveTint & 0x00FFFFFFu) | (0xFDu << 24);
	// Note what a selected polygon is actually made of, so it can be reported
	// alongside the selection - the key alone does not say.
	if (surfaceSelected && name && name[0])
		mSelectedSurfaceTex[surfaceKey.GetChars()] = name;
	// Only while the editor is open: this is a map insert per sprite draw.
	if (spriteClass && spriteClass[0] && name && name[0] && EditorActive())
	{
		mSpriteClassOf[name] = spriteClass;
		// Learn which materials this class is actually drawn with. An effect
		// declares one tile and animates through many, so this is the only
		// thing that relates the frames - and it is remembered, so an
		// explosion only has to happen once.
		extern void RTXNoteClassMaterial(const char*, const char*);
		RTXNoteClassMaterial(spriteClass, name);
	}

	// Sprite emission is rescaled to the sprite budget: the shader multiplies
	// by the global emissive scale, so divide it back out first. This covers
	// wall- and floor-aligned sprites too, which the engine draws through the
	// wall and flat paths rather than as a 4-vertex strip.
	bool isSprite = isSpriteDraw;
	if (isSprite)
	{
		applied.emissiveScale *= d3d12_rt_sprite_emissive / (std::max)((float)d3d12_rt_emissive, 1e-6f);
		applied.glowScale *= d3d12_rt_sprite_emissive / (std::max)((float)d3d12_rt_emissive, 1e-6f);

		// Effects the player's own weapon throws off - the muzzle flash and
		// its spark - are spawned on the camera and ride with it, so treating
		// them as world lights washes out whatever the player faces. The
		// engine tells us who owns each sprite, so they are named outright
		// rather than guessed at by distance: a fire the player is standing
		// next to is just as close to the camera as a muzzle flash, and a
		// radius cannot tell the two apart.
		if (isViewOwnedSprite)
		{
			// The weapon's own lamps are still drawn lit.
			if (hudModel && applied.glowScale <= 0) applied.glowScale = applied.emissiveScale;
			applied.emissiveScale = 0.0f;
		}
	}

	uint32_t matIndex = (uint32_t)mMaterials.size();
	mMaterials.push_back(applied);
	mMaterialNames.push_back(name);
	mMaterialViewOwned.push_back(isViewOwnedSprite ? 1 : 0);
	bool emissive = applied.brightSlot >= 0 && applied.emissiveScale > 0;

	// A model is a sprite in what it belongs to and how bright it may glow,
	// and real geometry in everything else: no decal offset, no billboard
	// emission, its own triangles cast the shadow.
	const bool isModel = modelNormals != nullptr;
	const uint32_t drawFirstTri = mNumTriangles;

	// A model's lights. Its lit triangles can run into thousands, and every
	// one went into the light tree - 9000 emitters where there had been 200,
	// rebuilt every frame. A model that gives off almost nothing (a fire
	// extinguisher at 0.01) keeps its glow but lights nothing; the rest put
	// only a sample of their lit triangles in the tree, each carrying the
	// light of the ones left out, so the total is the same.
	const uint8_t* lightMask = modelEmitters;
	static std::vector<uint8_t> sampledMask;
	if (isModel && emissive && dt == DT_Triangles)
	{
		const float meanMax = (std::max)((std::max)(applied.meanEmission[0], applied.meanEmission[1]), applied.meanEmission[2]);
		int lit = 0;
		for (int t = 0; t < numTris; t++) lit += (!modelEmitters || modelEmitters[t]) ? 1 : 0;
		if (applied.emissiveScale * meanMax < (float)d3d12_rt_model_light_min || lit == 0)
		{
			sampledMask.assign(numTris, 0);
			lightMask = sampledMask.data();
		}
		else if (lit > (int)d3d12_rt_model_light_tris)
		{
			const int k = (lit + (int)d3d12_rt_model_light_tris - 1) / (int)d3d12_rt_model_light_tris;
			sampledMask.assign(numTris, 0);
			int seen = 0;
			for (int t = 0; t < numTris; t++)
				if ((!modelEmitters || modelEmitters[t]) && (seen++ % k) == 0) sampledMask[t] = 1;
			lightMask = sampledMask.data();
			RTCaptureMaterial& m = mMaterials.back();
			if (m.glowScale <= 0) m.glowScale = m.emissiveScale;		// looks as before
			m.emissiveScale *= (float)k;								// lights as before
		}
	}

	// The engine supplies the true surface orientation per draw (plane normal
	// for flats - correctly down for ceilings - seg normal for walls, zero for
	// billboard sprites). Each triangle's winding is compared against it and
	// the result stored in the material index high bits, so the shader can
	// emit light one-sided. (Build stacks rooms with coplanar floor/ceiling
	// pairs; double-sided emission shines straight through those.)
	// Billboard sprites always emit from both faces. Fire and explosions are
	// flat quads standing in for volumes of glowing gas, so lighting only the
	// side the quad happens to face leaves half the room dark. This is forced
	// rather than inferred: uVertexNormal persists between draws, so a sprite
	// that never sets one would otherwise inherit the previous wall's normal
	// and emit one-sided in an arbitrary direction.
	bool haveNormal = !isSprite && drawNormal &&
		(fabsf(drawNormal[0]) + fabsf(drawNormal[1]) + fabsf(drawNormal[2]) > 0.001f);

	// ponytail: the static cache keeps old vertices with their old motion, so
	// map surfaces report none while it is on. It is off and unfinished.
	uint64_t motionKey = 0;
	if (d3d12_rt_dlss > 0 && d3d12_rt_motion)
	{
		if (isSprite && spriteOwner) motionKey = (uint64_t)(uintptr_t)spriteOwner;
		else if (surfaceId != RTX_SURF_NONE && !d3d12_rt_static_cache) motionKey = kMotionSurface | surfaceId;
	}
	const uint32_t motionVertexFirst = mNumVertices;
	const uint32_t motionPosFirst = (uint32_t)mMotionPos.size();

	// Wall- and floor-aligned sprites - switches, signs, posters, stains -
	// lie exactly in the plane of the surface they decorate. A ray then finds
	// both at the same distance and takes either, a different one every
	// frame, so the decal flickers. The original renderer draws them with a
	// depth bias; here they are moved a hair towards the camera instead.
	float decalOffset[3] = { 0, 0, 0 };
	if (isSprite && count == 4 && (dt == DT_TriangleFan || dt == DT_TriangleStrip))
	{
		const int order[4] = { 0, 1, dt == DT_TriangleFan ? 2 : 3, dt == DT_TriangleFan ? 3 : 2 };
		float c[4][3];
		for (int k = 0; k < 4; k++)
			memcpy(c[k], (const uint8_t*)vertices + (size_t)(first + order[k]) * stride + posOffset, 12);
		RTDecalQuad q;
		for (int a = 0; a < 3; a++)
		{
			q.c0[a] = c[0][a];
			q.e1[a] = c[1][a] - c[0][a];
			q.e2[a] = c[3][a] - c[0][a];
			q.bmin[a] = (std::min)((std::min)(c[0][a], c[1][a]), (std::min)(c[2][a], c[3][a]));
			q.bmax[a] = (std::max)((std::max)(c[0][a], c[1][a]), (std::max)(c[2][a], c[3][a]));
		}
		q.n[0] = q.e1[1] * q.e2[2] - q.e1[2] * q.e2[1];
		q.n[1] = q.e1[2] * q.e2[0] - q.e1[0] * q.e2[2];
		q.n[2] = q.e1[0] * q.e2[1] - q.e1[1] * q.e2[0];
		const float len = sqrtf(q.n[0] * q.n[0] + q.n[1] * q.n[1] + q.n[2] * q.n[2]);
		if (len > 1e-6f)
		{
			for (int a = 0; a < 3; a++) q.n[a] /= len;
			mDecals.push_back(q);
		}
	}
	if (isSprite && !isModel && d3d12_rt_decal_offset > 0)
	{
		float p[3][3];
		for (int k = 0; k < 3; k++)
			memcpy(p[k], (const uint8_t*)vertices + (size_t)(first + k) * stride + posOffset, 12);
		const float e1[3] = { p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2] };
		const float e2[3] = { p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2] };
		float n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
		const float len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
		if (len > 1e-8f)
		{
			const float toCamera = n[0] * (mCameraWorld[0] - p[0][0]) + n[1] * (mCameraWorld[1] - p[0][1])
				+ n[2] * (mCameraWorld[2] - p[0][2]);
			const float s = (toCamera < 0 ? -1.0f : 1.0f) * d3d12_rt_decal_offset / len;
			for (int a = 0; a < 3; a++) decalOffset[a] = n[a] * s;
		}
	}

	auto vertex = [&](int i) -> const uint8_t*
	{
		return (const uint8_t*)vertices + (size_t)(first + i) * stride;
	};
	// Which way a triangle faces against the engine's normal for the draw.
	auto triFacing = [&](const float* pos) -> uint32_t
	{
		if (!haveNormal) return isSprite && !isModel ? (RT_TRIMAT_TWOSIDED | RT_TRIMAT_SPRITE) : RT_TRIMAT_TWOSIDED;
		const float e1[3] = { pos[3] - pos[0], pos[4] - pos[1], pos[5] - pos[2] };
		const float e2[3] = { pos[6] - pos[0], pos[7] - pos[1], pos[8] - pos[2] };
		const float nx = e1[1] * e2[2] - e1[2] * e2[1];
		const float ny = e1[2] * e2[0] - e1[0] * e2[2];
		const float nz = e1[0] * e2[1] - e1[1] * e2[0];
		return nx * drawNormal[0] + ny * drawNormal[1] + nz * drawNormal[2] < 0 ? RT_TRIMAT_FLIP : 0;
	};
	// The draw's vertices are gathered here and written to the mapped
	// buffers in one block at the end (flushStaged): the buffers are
	// write-combined upload memory, and a few bytes at a time into it - two
	// small copies per vertex - was the single biggest cost of the capture.
	static std::vector<float> stagedPos;
	static std::vector<RTAttrCPU> stagedAttrs;
	stagedPos.clear();
	stagedAttrs.clear();
	uint32_t stagedBase = UINT32_MAX;
	auto flushStaged = [&]()
	{
		if (stagedBase == UINT32_MAX || stagedAttrs.empty()) return;
		memcpy(mPositionsMap + (size_t)stagedBase * 12, stagedPos.data(), stagedPos.size() * sizeof(float));
		memcpy(mAttrsMap + (size_t)stagedBase * sizeof(RTAttrCPU), stagedAttrs.data(), stagedAttrs.size() * sizeof(RTAttrCPU));
		stagedPos.clear();
		stagedAttrs.clear();
		stagedBase = UINT32_MAX;
	};
	// A world surface being recorded for the resident region (see below).
	RTDisplaced* recordInto = nullptr;
	// Writes one triangle into the scene buffers.
	auto emitTriangle = [&](const float* pos, const float* uvs, const float* normals = nullptr)
	{
		uint32_t base = mNumVertices;
		if (stagedBase != UINT32_MAX && stagedBase + (uint32_t)stagedAttrs.size() != base) flushStaged();
		if (stagedBase == UINT32_MAX) stagedBase = base;
		stagedPos.insert(stagedPos.end(), pos, pos + 9);
		for (int k = 0; k < 3; k++)
		{
			RTAttrCPU a = { uvs[k * 2], uvs[k * 2 + 1], shadeColor, normals ? PackNormal(&normals[k * 3]) : 0u };
			stagedAttrs.push_back(a);
		}
		// Kept in ordinary memory: the mapped buffer is slow to read back.
		if (motionKey) mMotionPos.insert(mMotionPos.end(), pos, pos + 9);
		for (int k = 0; k < 3; k++) mGeomChecksum += RTVertexHash(&pos[k * 3]);
		if (recordInto)
		{
			recordInto->facing.push_back(triFacing(pos));
			for (int k = 0; k < 3; k++) recordInto->checksum += RTVertexHash(&pos[k * 3]);
			recordInto->pos.insert(recordInto->pos.end(), pos, pos + 9);
			recordInto->uv.insert(recordInto->uv.end(), uvs, uvs + 6);
			recordInto->smooth = normals != nullptr;
			if (normals) recordInto->nrm.insert(recordInto->nrm.end(), normals, normals + 9);
		}
		((uint32_t*)mTriMatsMap)[mNumTriangles] = matIndex | triFacing(pos);
		if (mTriSurface.size() <= mNumTriangles) mTriSurface.resize(mNumTriangles + 1024, RTX_SURF_NONE);
		mTriSurface[mNumTriangles] = surfaceId;
		if (emissive && (!lightMask || lightMask[mNumTriangles - drawFirstTri]))
			mEmissiveTris.push_back(mNumTriangles);
		mNumVertices += 3;
		mNumTriangles++;
	};
	// Tri-planar mapping, from the texture (or this surface's own setting).
	// The polygon's real plane. The engine's normal for a flat is straight up
	// even when the sector is sloped, so on a steep slope the relief was pushed
	// sideways into spikes and the tri-planar texture was smeared along it.
	float planeN[3] = { 0, 1, 0 };
	if (haveNormal)
	{
		const float dl = sqrtf(drawNormal[0] * drawNormal[0] + drawNormal[1] * drawNormal[1] + drawNormal[2] * drawNormal[2]);
		for (int a = 0; a < 3; a++) planeN[a] = drawNormal[a] / dl;
		const int tries[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
		for (const auto& t : tries)
		{
			if (t[2] >= count) break;
			const float* p0 = (const float*)(vertex(t[0]) + posOffset);
			const float* p1 = (const float*)(vertex(t[1]) + posOffset);
			const float* p2 = (const float*)(vertex(t[2]) + posOffset);
			const float e1[3] = { p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] }, e2[3] = { p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
			float n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
			const float len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
			if (len < 1e-4f) continue;
			const float side = (n[0] * planeN[0] + n[1] * planeN[1] + n[2] * planeN[2]) < 0 ? -1.0f : 1.0f;
			for (int a = 0; a < 3; a++) planeN[a] = n[a] * side / len;
			break;
		}
	}
	float triplanar = 0;
	if (!isSprite && haveNormal)
	{
		auto ovIt = mOverrides.find(name);
		if (ovIt != mOverrides.end()) triplanar = ovIt->second.triplanar;
		if (surfaceId != RTX_SURF_NONE && mOverriddenSurfaces.count(surfaceId))
		{
			auto sIt = mOverrides.find(SurfaceKeyName(surfaceId).GetChars());
			if (sIt != mOverrides.end() && sIt->second.triplanar > 0) triplanar = sIt->second.triplanar;
		}
	}
	// The texture coordinate of a vertex. With tri-planar mapping it comes
	// from the world position projected along the surface's main axis, one
	// texel per world unit at scale 1 (Duke's own floor scale): no more walls
	// whose texture the map stretched across forty units, and the relief
	// that is cut from the texture is not stretched either.
	int planarAxis = 1;
	if (triplanar > 0)
	{
		const float ax = fabsf(planeN[0]), ay = fabsf(planeN[1]), az = fabsf(planeN[2]);
		planarAxis = ay >= ax && ay >= az ? 1 : (ax >= az ? 0 : 2);
	}
	const float planarU = triplanar / mDrawTileSize[0], planarV = triplanar / mDrawTileSize[1];
	auto uvOf = [&](int i, float* uv)
	{
		const uint8_t* v = vertex(i);
		if (triplanar <= 0) { memcpy(uv, v + uvOffset, 8); return; }
		const float* p = (const float*)(v + posOffset);
		if (fabsf(planeN[1]) > 0.95f) { uv[0] = p[0] * planarU; uv[1] = p[2] * planarV; }	// level floor, ceiling: world-aligned, continuous across sectors
		else
		{
			// Walls and slopes: along the plane itself - level across it, and up
			// it - so an angled wall or a steep slope is not stretched.
			float t[3] = { -planeN[2], 0.0f, planeN[0] };
			const float tl = sqrtf(t[0] * t[0] + t[2] * t[2]);
			t[0] /= tl; t[2] /= tl;
			float b[3] = { planeN[1] * t[2], planeN[2] * t[0] - planeN[0] * t[2], -planeN[1] * t[0] };
			if (b[1] < 0) { b[0] = -b[0]; b[1] = -b[1]; b[2] = -b[2]; }
			uv[0] = (p[0] * t[0] + p[2] * t[2]) * planarU;
			uv[1] = -(p[0] * b[0] + p[1] * b[1] + p[2] * b[2]) * planarV;
		}
	};
	// One triangle of the draw, by vertex index.
	auto emit = [&](int i0, int i1, int i2)
	{
		float pos[9], uvs[6];
		const int idx[3] = { i0, i1, i2 };
		for (int k = 0; k < 3; k++)
		{
			const uint8_t* v = vertex(idx[k]);
			memcpy(&pos[k * 3], v + posOffset, 12);
			uvOf(idx[k], &uvs[k * 2]);
			for (int a = 0; a < 3; a++) pos[k * 3 + a] += decalOffset[a];
		}
		if (!isModel) { emitTriangle(pos, uvs); return; }
		float nrm[9];
		for (int k = 0; k < 3; k++) memcpy(&nrm[k * 3], modelNormals + (size_t)idx[k] * 3, 12);
		emitTriangle(pos, uvs, nrm);
	};

	// DISPLACEMENT: a wall, floor or ceiling whose texture (or surface)
	// carries a "displace" amount has every triangle split into a grid of
	// small ones, and each grid point is pushed out into the room by the
	// texture's brightness there (HeightMapFor). The shading normal comes from
	// the triangles, so the lighting and the shadows follow the new shape with
	// nothing else to do.
	//
	// No cracks, by construction:
	//  - every triangle of the draw is split equally finely, so two triangles
	//    of one polygon put identical points along the edge they share;
	//  - points on the polygon's OUTER edge (an edge only one triangle of the
	//    draw uses) are not moved, so it still meets the next sector or wall
	//    exactly, whatever that is made of.
	float displaceAmount = 0, displaceDetail = 0;
	if (d3d12_rt_displace && !isSprite && haveNormal)
	{
		auto ovIt = mOverrides.find(name);
		if (ovIt != mOverrides.end())
		{
			displaceAmount = ovIt->second.displace;
			displaceDetail = ovIt->second.displaceDetail;
		}
		if (surfaceId != RTX_SURF_NONE && mOverriddenSurfaces.count(surfaceId))
		{
			auto sIt = mOverrides.find(SurfaceKeyName(surfaceId).GetChars());
			if (sIt != mOverrides.end() && sIt->second.displace > 0) displaceAmount = sIt->second.displace;
			if (sIt != mOverrides.end() && sIt->second.displaceDetail > 0) displaceDetail = sIt->second.displaceDetail;
		}
	}
	const float displaceCell = (std::max)(displaceDetail > 0 ? displaceDetail : (float)d3d12_rt_displace_detail, 1.0f);
	const bool raised = d3d12_rt_displace_floor_out && planeN[1] > 0.7f;	// a floor: stones stand up from it
	// The point's offset along the surface's normal: raised by the height, or
	// carved in so the brightest parts stay where the surface is.
	auto reliefOffset = [&](float height, float allowed)
	{
		return raised ? displaceAmount * height * allowed : -displaceAmount * (1.0f - height) * allowed;
	};
	const RTHeightMap* heights = displaceAmount > 0 ? HeightMapFor(name) : nullptr;
	// Only near the camera: the path tracer takes in the whole level every
	// frame, and on a big map of rock walls cutting all of them up made 760k
	// triangles and 60 ms of CPU. Beyond d3d12_rt_displace_distance a surface
	// stays flat - its relief would be a few pixels high anyway. The distance
	// is to the polygon's nearest corner, with a margin so a long wall whose
	// corners are far but that passes close by still gets it.
	if (heights && d3d12_rt_displace_distance > 0)
	{
		float nearest = FLT_MAX, bmin[3] = { FLT_MAX, FLT_MAX, FLT_MAX }, bmax[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
		for (int i = 0; i < count; i++)
		{
			const float* p = (const float*)((const uint8_t*)vertices + (size_t)(first + i) * stride + posOffset);
			for (int a = 0; a < 3; a++) { bmin[a] = (std::min)(bmin[a], p[a]); bmax[a] = (std::max)(bmax[a], p[a]); }
		}
		// distance from the camera to the polygon's bounding box
		float d2 = 0;
		for (int a = 0; a < 3; a++)
		{
			const float c = mCameraWorld[a];
			const float d = c < bmin[a] ? bmin[a] - c : (c > bmax[a] ? c - bmax[a] : 0.0f);
			d2 += d * d;
		}
		nearest = sqrtf(d2);
		if (nearest > (float)d3d12_rt_displace_distance) heights = nullptr;
	}
	const bool randomTile = applied.randomTile > 0;
	// How much of the relief is allowed at a point: 0 under a flat sprite lying
	// on this surface, rising to 1 one grid cell away from it. Only sprites
	// whose box touches this draw are looked at.
	std::vector<const RTDecalQuad*> nearDecals;
	if (heights && !mDecalsPrev.empty())
	{
		float bmin[3] = { FLT_MAX, FLT_MAX, FLT_MAX }, bmax[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
		for (int i = 0; i < count; i++)
		{
			const float* p = (const float*)(vertex(i) + posOffset);
			for (int a = 0; a < 3; a++) { bmin[a] = (std::min)(bmin[a], p[a]); bmax[a] = (std::max)(bmax[a], p[a]); }
		}
		for (const auto& q : mDecalsPrev)
		{
			bool touches = true;
			for (int a = 0; a < 3; a++)
				touches = touches && q.bmax[a] >= bmin[a] - 2.0f && q.bmin[a] <= bmax[a] + 2.0f;
			if (!touches) continue;
			// Only sprites lying ON this surface: parallel to it and within two
			// units of its plane. A billboard standing nearby turns with the
			// camera or animates, and counting it changed this surface's cache
			// key every frame - it was cut up again each time.
			const float* p0 = (const float*)(vertex(0) + posOffset);
			const float along = fabsf(q.n[0] * planeN[0] + q.n[1] * planeN[1] + q.n[2] * planeN[2]);
			const float dist = fabsf((q.c0[0] - p0[0]) * planeN[0] + (q.c0[1] - p0[1]) * planeN[1] + (q.c0[2] - p0[2]) * planeN[2]);
			if (along > 0.95f && dist < 2.0f) nearDecals.push_back(&q);
		}
	}
	const float decalFeather = displaceCell;
	// The relief fades out towards the polygon's edge instead of stopping at
	// it. The edge itself must stay put (it meets the next wall or sector), and
	// with only that row pinned the next row was already carved the full depth
	// in: every seam between two stacked walls became a groove a single cell
	// wide and as deep as the relief - dark slits that looked like holes.
	// Fading over half the relief's depth keeps slopes under about 65 degrees.
	const float rimWidth = (std::max)(displaceCell, displaceAmount * 0.5f);
	auto rimFade = [&](float dist)
	{
		const float t = std::clamp(dist / rimWidth, 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	};
	auto reliefAllowed = [&](const float* p) -> float
	{
		float allowed = 1.0f;
		for (const RTDecalQuad* q : nearDecals)
		{
			const float d[3] = { p[0] - q->c0[0], p[1] - q->c0[1], p[2] - q->c0[2] };
			if (fabsf(d[0] * q->n[0] + d[1] * q->n[1] + d[2] * q->n[2]) > 2.0f) continue;	// not lying on this surface
			const float l1 = q->e1[0] * q->e1[0] + q->e1[1] * q->e1[1] + q->e1[2] * q->e1[2];
			const float l2 = q->e2[0] * q->e2[0] + q->e2[1] * q->e2[1] + q->e2[2] * q->e2[2];
			if (l1 < 1e-6f || l2 < 1e-6f) continue;
			const float u = (d[0] * q->e1[0] + d[1] * q->e1[1] + d[2] * q->e1[2]) / l1;
			const float v = (d[0] * q->e2[0] + d[1] * q->e2[1] + d[2] * q->e2[2]) / l2;
			const float du = (std::max)((std::max)(-u, u - 1.0f), 0.0f) * sqrtf(l1);
			const float dv = (std::max)((std::max)(-v, v - 1.0f), 0.0f) * sqrtf(l2);
			allowed = (std::min)(allowed, std::clamp(sqrtf(du * du + dv * dv) / decalFeather, 0.0f, 1.0f));
		}
		return allowed;
	};
	const float outLen = drawNormal ? sqrtf(drawNormal[0] * drawNormal[0] + drawNormal[1] * drawNormal[1] + drawNormal[2] * drawNormal[2]) : 0;
	// Everything the displaced result depends on, hashed: the draw's corners,
	// the settings, the height map and the sprites lying on it.
	RTDisplaced* record = nullptr;
	bool replay = false;
	uint64_t displaceKey = 0;
	// Every static world surface goes through the same cache as the displaced
	// ones: once it has been drawn twice unchanged, its triangles stay in the
	// resident region and a frame only writes its material - the copy of the
	// level was most of the CPU's frame. Keyed on what it is made of, not on
	// its shade, so flickering sector lights do not throw it out (the old
	// whole-level cache was thrown out every frame by those and by scrolling
	// textures). A moving or scrolling surface changes its key and is simply
	// copied as before.
	double genStart = 0;		// a surface being cut: its time counts against the budget
	struct GenTimer { double& start; double& total; ~GenTimer() { if (start > 0) total += I_msTimeF() - start; } } genTimer{ genStart, mDisplaceGenMs };
	const bool worldCacheable = !heights && WorldResident() && d3d12_rt_displace_resident
		&& !isSprite && !isModel && surfaceId != RTX_SURF_NONE && haveNormal;
	if (heights || worldCacheable)
	{
		uint64_t h = 1469598103934665603ull;
		// A word at a time: byte-wise FNV over every world vertex was the
		// biggest cost of the whole capture.
		auto mix = [&](const void* data, size_t n)
		{
			const uint8_t* b = (const uint8_t*)data;
			size_t i = 0;
			for (; i + 4 <= n; i += 4)
			{
				uint32_t w;
				memcpy(&w, b + i, 4);
				h = (h ^ w) * 0x100000001b3ull;
				h ^= h >> 29;
			}
			for (; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
		};
		for (int i = 0; i < count; i++)
		{
			mix(vertex(i) + posOffset, 12);
			mix(vertex(i) + uvOffset, 8);
		}
		const float settings[9] = { displaceAmount, displaceCell, triplanar, mDrawTileSize[0], mDrawTileSize[1], (float)dt, (float)randomTile, (float)(bool)d3d12_rt_displace_corners, (float)raised };
		// ponytail: which edges turn (RTXEdgeTurns) is not in the key - a door or lift moving beside a
		// displaced floor keeps the old answer until the floor is cut again.
		mix(settings, sizeof settings);
		mix(drawNormal, 12);
		mix(&heights, sizeof heights);
		// Not the shade: it only feeds debug views and the ambient crutch, and
		// lightning flashing a sector's shade re-cut its whole floor every frame.
		for (const RTDecalQuad* q : nearDecals) mix(q->c0, sizeof q->c0 + sizeof q->e1 + sizeof q->e2);
		// A displaced surface whose key changes frame after frame - a panning
		// or scrolling texture, water - would be cut up again on every frame
		// (on E1L4 that was most of the CPU's frame). After a few changes in a
		// row it is drawn flat instead; it is moving anyway.
		bool animated = false;
		if (heights && surfaceId != RTX_SURF_NONE)
		{
			auto& a = mDisplaceAnim[surfaceId];
			if (a.key != h)
			{
				a.changes = (a.frame + 1 >= mCaptureFrame && a.key != 0) ? a.changes + 1 : 0;
				a.key = h;
			}
			else if (a.frame != mCaptureFrame) a.changes = 0;
			a.frame = mCaptureFrame;
			animated = a.changes >= 3;
		}
		// Cutting a surface up is dear, and walking into a new area asked for
		// hundreds at once: E1L5 stopped for 300 ms. Past this frame's budget a
		// new surface is drawn flat, and cut in one of the next frames.
		const bool overBudget = heights && d3d12_rt_displace_budget > 0 && mDisplaceGenMs > d3d12_rt_displace_budget
			&& !mDisplaceCache.count(h);
		if (animated || overBudget)
		{
			heights = nullptr;
			record = nullptr;
			replay = false;
		}
		else
		{
		auto found = mDisplaceCache.try_emplace(h);
		record = &found.first->second;
		record->lastUse = mCaptureFrame;
		replay = !found.second;
		if (!replay && heights) genStart = I_msTimeF();
		if (!replay)
		{
			record->pos.clear(); record->uv.clear(); record->nrm.clear(); record->facing.clear();
			record->checksum = 0;
			record->shade = shadeColor;
			record->plain = heights == nullptr;
		}
		displaceKey = h;
		}
	}
	const bool resident = record && replay && record->regionFirst != UINT32_MAX && mRegionTris > 0;
	mCacheStats.draws++;
	{
		const uint32_t nt = (uint32_t)numTris;
		if (isModel) { mCacheStats.modelDraws++; mCacheStats.modelTris += nt; if (emissive) mCacheStats.emissiveModel += nt; }
		else if (isSprite) { mCacheStats.spriteDraws++; mCacheStats.spriteTris += nt; if (emissive) mCacheStats.emissiveSprite += nt; }
		else if (worldCacheable) { mCacheStats.worldTris += nt; if (emissive) mCacheStats.emissiveWorld += nt; }
		else mCacheStats.otherTris += nt;
	}
	if (worldCacheable) mCacheStats.cacheable++;
	if (resident) mCacheStats.resident++;
	else if (replay) mCacheStats.replay++;
	else if (record) mCacheStats.fresh++;
	// A displaced surface becomes resident at once (cutting it up is dear);
	// a plain one only when seen a second time unchanged, so a scrolling
	// texture - a new key every frame - does not churn the region.
	if (record && !resident && d3d12_rt_displace_resident && (heights || replay)) mRegionPending.push_back(displaceKey);
	if (worldCacheable && record && !replay) recordInto = record;
	// Emits a displaced triangle, and keeps it for the frames after.
	auto emitDisplaced = [&](const float* pos, const float* uvs, const float* nrm)
	{
		emitTriangle(pos, uvs, nrm);
		record->facing.push_back(triFacing(pos));
		for (int k = 0; k < 3; k++) record->checksum += RTVertexHash(&pos[k * 3]);
		record->pos.insert(record->pos.end(), pos, pos + 9);
		record->uv.insert(record->uv.end(), uvs, uvs + 6);
		record->smooth = nrm != nullptr;
		if (nrm) record->nrm.insert(record->nrm.end(), nrm, nrm + 9);
	};
	// Closes the gap between a carved edge (a1-b1) and where the edge was
	// (a0-b0) with a strip in the turning surface's plane; it faces `inward`,
	// back over the displaced surface, where it is seen from. Its texture goes
	// on from the edge as if the surface were folded down over it (uvOut: the
	// change of uv per unit going outward), not one row of texels stretched.
	auto emitSkirt = [&](const float* a0, const float* b0, const float* a1, const float* b1, const float* uva, const float* uvb, const float* inward, const float* uvOut, bool smooth)
	{
		float gap = 0;
		for (int k = 0; k < 3; k++) gap = (std::max)({ gap, fabsf(a1[k] - a0[k]), fabsf(b1[k] - b0[k]) });
		if (gap < 0.01f) return;
		auto depth = [](const float* x, const float* y) { return sqrtf((x[0] - y[0]) * (x[0] - y[0]) + (x[1] - y[1]) * (x[1] - y[1]) + (x[2] - y[2]) * (x[2] - y[2])); };
		const float da = depth(a0, a1), db = depth(b0, b1);
		const float uva1[2] = { uva[0] + uvOut[0] * da, uva[1] + uvOut[1] * da };
		const float uvb1[2] = { uvb[0] + uvOut[0] * db, uvb[1] + uvOut[1] * db };
		const float* quad[4] = { a0, b0, b1, a1 };
		const float* quv[4] = { uva, uvb, uvb1, uva1 };
		const int tris[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
		for (const auto& t : tris)
		{
			float pos[9], uvs[6], nrm[9];
			for (int k = 0; k < 3; k++)
			{
				memcpy(&pos[k * 3], quad[t[k]], 12);
				memcpy(&uvs[k * 2], quv[t[k]], 8);
				memcpy(&nrm[k * 3], inward, 12);
			}
			emitDisplaced(pos, uvs, smooth ? nrm : nullptr);
		}
	};
	// uv per unit of distance along the direction d lying in the surface, from
	// the texture's tangents (d = a dPdu + b dPdv, solved for a and b).
	auto uvAlong = [](const float* d, const float* dPdu, const float* dPdv, bool haveTangents, float* duv)
	{
		duv[0] = duv[1] = 0;
		if (!haveTangents) return;
		const float uu = dPdu[0] * dPdu[0] + dPdu[1] * dPdu[1] + dPdu[2] * dPdu[2];
		const float vv = dPdv[0] * dPdv[0] + dPdv[1] * dPdv[1] + dPdv[2] * dPdv[2];
		const float uv = dPdu[0] * dPdv[0] + dPdu[1] * dPdv[1] + dPdu[2] * dPdv[2];
		const float du = d[0] * dPdu[0] + d[1] * dPdu[1] + d[2] * dPdu[2];
		const float dv = d[0] * dPdv[0] + d[1] * dPdv[1] + d[2] * dPdv[2];
		const float det = uu * vv - uv * uv;
		if (fabsf(det) < 1e-12f) return;
		duv[0] = (du * vv - dv * uv) / det;
		duv[1] = (dv * uu - du * uv) / det;
	};
	if (resident)
	{
		// Already in the buffers: only this frame's material per triangle.
		const uint32_t tris = (uint32_t)(record->pos.size() / 9), first = record->regionFirst;
		uint32_t* mats = (uint32_t*)mTriMatsMap + first;
		for (uint32_t t = 0; t < tris; t++) mats[t] = matIndex | record->facing[t];
		std::fill(mTriSurface.begin() + first, mTriSurface.begin() + first + tris, surfaceId);
		if (emissive)
			for (uint32_t t = 0; t < tris; t++) mEmissiveTris.push_back(first + t);
		mGeomChecksum += record->checksum;
		record->drawnFrame = mCaptureFrame;
		// Kept so a later frame can write this again without the draw.
		// Not one that could be displaced: that depends on where the camera is.
		record->replayable = record->plain && !isSprite && !isModel && !lightMask && displaceAmount <= 0;
		record->emissive = emissive;
		record->surfaceId = surfaceId;
		record->mat = mMaterials[matIndex];
		record->matName = mMaterialNames[matIndex];
	}
	else if (replay)
	{
		const size_t tris = record->pos.size() / 9;
		EnsureGeometryCapacity((uint32_t)tris * 3);
		for (size_t t = 0; t < tris; t++)
			emitTriangle(&record->pos[t * 9], &record->uv[t * 6], record->smooth ? &record->nrm[t * 9] : nullptr);
	}
	else if (heights && count == 4 && (dt == DT_TriangleFan || dt == DT_TriangleStrip))
	{
		// A wall: one rectangle, so a rectangular grid - about half the
		// triangles the general split below would spend on it.
		const int order[4] = { 0, 1, dt == DT_TriangleFan ? 2 : 3, dt == DT_TriangleFan ? 3 : 2 };
		float cp[4][3], cuv[4][2];
		for (int c = 0; c < 4; c++)
		{
			const uint8_t* v = vertex(order[c]);
			memcpy(cp[c], v + posOffset, 12);
			uvOf(order[c], cuv[c]);
		}
		auto edgeLen = [&](int a, int b)
		{
			const float dx = cp[b][0] - cp[a][0], dy = cp[b][1] - cp[a][1], dz = cp[b][2] - cp[a][2];
			return sqrtf(dx * dx + dy * dy + dz * dz);
		};
		const float cell = displaceCell;
		const int nu = std::clamp((int)ceilf((std::max)(edgeLen(0, 1), edgeLen(3, 2)) / cell), 1, 64);
		const int nv = std::clamp((int)ceilf((std::max)(edgeLen(1, 2), edgeLen(0, 3)) / cell), 1, 64);
		const float out[3] = { planeN[0], planeN[1], planeN[2] };
		float dPdu[3], dPdv[3];
		const bool smooth = TextureTangents(cp[0], cp[1], cp[2], cuv[0], cuv[1], cuv[2], dPdu, dPdv);
		const int hlevel = smooth ? HeightLevelFor(*heights, cell, dPdu, dPdv) : 0;
		std::vector<float> gp((size_t)(nu + 1) * (nv + 1) * 3), guv((size_t)(nu + 1) * (nv + 1) * 2);
		std::vector<float> gn(smooth ? gp.size() : 0);
		// Sides 0..3: corner 0-1 (row j = 0), 1-2 (column nu), 2-3 (row nv), 3-0
		// (column 0). Where the next surface turns away the relief runs up to
		// the side and a strip closes it; elsewhere it fades out.
		bool turns[4] = {};
		if (d3d12_rt_displace_corners)
			for (int sd = 0; sd < 4; sd++) turns[sd] = RTXEdgeTurns(surfaceId, cp[sd], cp[(sd + 1) % 4], planeN);
		const float lenU = (std::max)(edgeLen(0, 1), edgeLen(3, 2)), lenV = (std::max)(edgeLen(1, 2), edgeLen(0, 3));
		std::vector<float> g0(gp.size());	// where each point was before it was carved
		for (int j = 0; j <= nv; j++)
			for (int i = 0; i <= nu; i++)
			{
				const float u = (float)i / nu, t = (float)j / nv;
				const float w0 = (1 - u) * (1 - t), w1 = u * (1 - t), w2 = u * t, w3 = (1 - u) * t;
				float* p = &gp[((size_t)j * (nu + 1) + i) * 3];
				float* uv = &guv[((size_t)j * (nu + 1) + i) * 2];
				for (int a = 0; a < 3; a++) p[a] = w0 * cp[0][a] + w1 * cp[1][a] + w2 * cp[2][a] + w3 * cp[3][a];
				for (int a = 0; a < 2; a++) uv[a] = w0 * cuv[0][a] + w1 * cuv[1][a] + w2 * cuv[2][a] + w3 * cuv[3][a];
				// distance to the nearest side the relief fades out at
				float edgeDist = FLT_MAX;
				if (!turns[3]) edgeDist = (std::min)(edgeDist, (float)i * lenU / nu);
				if (!turns[1]) edgeDist = (std::min)(edgeDist, (float)(nu - i) * lenU / nu);
				if (!turns[0]) edgeDist = (std::min)(edgeDist, (float)j * lenV / nv);
				if (!turns[2]) edgeDist = (std::min)(edgeDist, (float)(nv - j) * lenV / nv);
				memcpy(&g0[((size_t)j * (nu + 1) + i) * 3], p, 12);
				const float allowed = edgeDist <= 0 ? 0.0f : reliefAllowed(p) * rimFade(edgeDist);
				// Carved INTO the surface: the brightest parts stay where the wall or
				// floor is, the cracks go in. Pushed out, the relief stood up to its
				// full amount in front of a wall the player collides with flat - the
				// camera went into the rock.
				const float d = reliefOffset(SampleHeight(*heights, uv[0], uv[1], randomTile, hlevel), allowed);
				if (smooth)
					DisplacedNormal(*heights, dPdu, dPdv, out, displaceAmount * allowed, uv, &gn[((size_t)j * (nu + 1) + i) * 3], randomTile, hlevel);
				for (int a = 0; a < 3; a++) p[a] += out[a] * d;
			}
		EnsureGeometryCapacity(nu * nv * 6 + (nu + nv) * 12);
		for (int j = 0; j < nv; j++)
			for (int i = 0; i < nu; i++)
			{
				const size_t q[4] = { (size_t)j * (nu + 1) + i, (size_t)j * (nu + 1) + i + 1,
					(size_t)(j + 1) * (nu + 1) + i + 1, (size_t)(j + 1) * (nu + 1) + i };
				const int tris[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
				for (const auto& tri : tris)
				{
					float pos[9], uvs[6], nrm[9];
					for (int k = 0; k < 3; k++)
					{
						memcpy(&pos[k * 3], &gp[q[tri[k]] * 3], 12);
						memcpy(&uvs[k * 2], &guv[q[tri[k]] * 2], 8);
						if (smooth) memcpy(&nrm[k * 3], &gn[q[tri[k]] * 3], 12);
					}
					emitDisplaced(pos, uvs, smooth ? nrm : nullptr);
				}
			}
		for (int sd = 0; sd < 4; sd++)
		{
			if (!turns[sd] || raised) continue;	// raised: the wall on the edge covers it
			float inward[3], len = 0;
			for (int a = 0; a < 3; a++)
				inward[a] = (cp[0][a] + cp[1][a] + cp[2][a] + cp[3][a]) * 0.25f - (cp[sd][a] + cp[(sd + 1) % 4][a]) * 0.5f;
			const float along = inward[0] * out[0] + inward[1] * out[1] + inward[2] * out[2];
			for (int a = 0; a < 3; a++) { inward[a] -= out[a] * along; len += inward[a] * inward[a]; }
			len = sqrtf(len);
			if (len < 1e-6f) continue;
			for (int a = 0; a < 3; a++) inward[a] /= len;
			const int n = (sd & 1) ? nv : nu;
			auto at = [&](int k) -> size_t
			{
				switch (sd)
				{
				case 0: return (size_t)k;
				case 1: return (size_t)k * (nu + 1) + nu;
				case 2: return (size_t)nv * (nu + 1) + (nu - k);
				default: return (size_t)(nv - k) * (nu + 1);
				}
			};
			const float outward[3] = { -inward[0], -inward[1], -inward[2] };
			float uvOut[2];
			uvAlong(outward, dPdu, dPdv, smooth, uvOut);
			for (int k = 0; k < n; k++)
			{
				const size_t a = at(k), b = at(k + 1);
				emitSkirt(&g0[a * 3], &g0[b * 3], &gp[a * 3], &gp[b * 3], &guv[a * 2], &guv[b * 2], inward, uvOut, smooth);
			}
		}
	}
	else if (heights)
	{
		// Floors, ceilings and anything else that is not a plain rectangle.
		//
		// A sector floor comes triangulated as long thin fans across the whole
		// room, so cutting every triangle into the same number of pieces left
		// pieces as long and thin as the fan - the stretched streaks. Instead
		// every EDGE longer than the cell is halved, again and again, until no
		// edge is: the pieces end up about one cell across wherever they are.
		//
		// No cracks, by construction: whether an edge is halved depends on that
		// edge alone, and its midpoint is made once and shared, so the two
		// triangles on either side of it always agree. Points on the polygon's
		// outer edge (an edge only one triangle of the draw uses) do not move,
		// so it still meets the next sector or wall exactly.
		std::vector<int> tri;
		tri.reserve((size_t)numTris * 3);
		for (int t = 0; t < numTris; t++)
		{
			const int a = dt == DT_Triangles ? t * 3 : (dt == DT_TriangleFan ? 0 : t);
			const int b = dt == DT_Triangles ? t * 3 + 1 : t + 1;
			const int c = dt == DT_Triangles ? t * 3 + 2 : t + 2;
			if (dt == DT_TriangleStrip && (t & 1)) { tri.push_back(b); tri.push_back(a); tri.push_back(c); }
			else { tri.push_back(a); tri.push_back(b); tri.push_back(c); }
		}
		// Corners, deduplicated by position (to a sixteenth of a unit): the
		// same corner can come under several indices.
		std::vector<float> vp, vuv;
		std::vector<uint32_t> id(count);
		{
			std::unordered_map<uint64_t, uint32_t> byKey;
			for (int i = 0; i < count; i++)
			{
				float p[3], uv[2];
				memcpy(p, vertex(i) + posOffset, 12);
				uvOf(i, uv);
				auto q = [](float f) { return (uint64_t)((int64_t)llround(f * 16.0f) & 0x1FFFFF); };
				const uint64_t key = q(p[0]) | (q(p[1]) << 21) | (q(p[2]) << 42);
				auto added = byKey.try_emplace(key, (uint32_t)(vp.size() / 3));
				if (added.second)
				{
					vp.insert(vp.end(), p, p + 3);
					vuv.insert(vuv.end(), uv, uv + 2);
				}
				id[i] = added.first->second;
			}
		}
		auto edgeKey = [](uint32_t a, uint32_t b) { return a < b ? ((uint64_t)a << 32) | b : ((uint64_t)b << 32) | a; };
		// Zero-area triangles out first. A wall the engine draws as a fan with a
		// corner lying on one of its own edges (where a neighbour's step meets
		// it) has a flat sliver along that edge; it made the real outer edge
		// count as shared, so the edge was displaced and the wall pulled away
		// from the next one - a crack you could see the sky through.
		{
			std::vector<int> kept;
			kept.reserve(tri.size());
			for (size_t t = 0; t < tri.size(); t += 3)
			{
				const uint32_t a = id[tri[t]], b = id[tri[t + 1]], c = id[tri[t + 2]];
				if (a == b || b == c || c == a) continue;
				const float* pa = &vp[(size_t)a * 3];
				const float* pb = &vp[(size_t)b * 3];
				const float* pc = &vp[(size_t)c * 3];
				const float e1[3] = { pb[0] - pa[0], pb[1] - pa[1], pb[2] - pa[2] }, e2[3] = { pc[0] - pa[0], pc[1] - pa[1], pc[2] - pa[2] };
				const float n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
				const float l1 = e1[0] * e1[0] + e1[1] * e1[1] + e1[2] * e1[2], l2 = e2[0] * e2[0] + e2[1] * e2[1] + e2[2] * e2[2];
				if (n[0] * n[0] + n[1] * n[1] + n[2] * n[2] <= 1e-8f * l1 * l2) continue;		// collinear
				kept.insert(kept.end(), { tri[t], tri[t + 1], tri[t + 2] });
			}
			tri.swap(kept);
		}
		std::unordered_map<uint64_t, int> edgeUse;
		for (size_t t = 0; t < tri.size(); t += 3)
			for (int e = 0; e < 3; e++)
				edgeUse[edgeKey(id[tri[t + e]], id[tri[t + (e + 1) % 3]])]++;
		std::unordered_set<uint64_t> rimEdge;
		std::vector<uint8_t> vflat(vp.size() / 3, 0);
		for (const auto& eu : edgeUse)
			if (eu.second == 1)
			{
				rimEdge.insert(eu.first);
				vflat[eu.first >> 32] = 1;
				vflat[(uint32_t)eu.first] = 1;
			}
		// The outer edges: where the next surface turns away (RTXEdgeTurns) the
		// relief runs up to them and a strip closes the gap; at the others it
		// fades out.
		std::vector<std::array<float, 6>> rimSegs, turnSegs;
		for (uint64_t e : rimEdge)
		{
			std::array<float, 6> seg;
			memcpy(seg.data(), &vp[(size_t)(e >> 32) * 3], 12);
			memcpy(seg.data() + 3, &vp[(size_t)(uint32_t)e * 3], 12);
			const bool turn = d3d12_rt_displace_corners && RTXEdgeTurns(surfaceId, seg.data(), seg.data() + 3, planeN);
			(turn ? turnSegs : rimSegs).push_back(seg);
		}

		// The cell, made coarser for a huge polygon so one draw stays within
		// about 60000 triangles.
		double area = 0;
		for (size_t t = 0; t < tri.size(); t += 3)
		{
			const float* a = &vp[(size_t)id[tri[t]] * 3];
			const float* b = &vp[(size_t)id[tri[t + 1]] * 3];
			const float* c = &vp[(size_t)id[tri[t + 2]] * 3];
			const float e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, e2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
			const float n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
			area += 0.5 * sqrt((double)n[0] * n[0] + (double)n[1] * n[1] + (double)n[2] * n[2]);
		}
		const float cell = (std::max)(displaceCell, (float)sqrt(2.5 * area / 60000.0));
		// A grid laid over the polygon, aligned to the world (or to the plane of
		// a wall or slope), each cell clipped to the polygon's triangles.
		//
		// Splitting the engine's own triangles instead - even edge by edge -
		// kept their shape: a sector floor is a fan of long thin triangles,
		// and their slivers showed as streaks and hairlines down the middle of
		// a path. Square cells look the same everywhere, and the grid lines of
		// neighbouring sectors meet.
		//
		// No cracks: every point is identified by its position in the plane
		// (to 1/256 of a unit), so where two triangles of the polygon meet they
		// share the very same points.
		struct Tri { uint32_t v[3]; };
		std::vector<Tri> done;
		std::vector<float> gp2, guv2;
		{
			float ax[3], ay[3];
			if (fabsf(planeN[1]) > 0.95f) { ax[0] = 1; ax[1] = 0; ax[2] = 0; ay[0] = 0; ay[1] = 0; ay[2] = 1; }
			else
			{
				const float tl = sqrtf(planeN[0] * planeN[0] + planeN[2] * planeN[2]);
				ax[0] = -planeN[2] / tl; ax[1] = 0; ax[2] = planeN[0] / tl;
				ay[0] = planeN[1] * ax[2] - planeN[2] * ax[1];
				ay[1] = planeN[2] * ax[0] - planeN[0] * ax[2];
				ay[2] = planeN[0] * ax[1] - planeN[1] * ax[0];
			}
			auto to2 = [&](const float* q, float* o) { o[0] = q[0] * ax[0] + q[1] * ax[1] + q[2] * ax[2]; o[1] = q[0] * ay[0] + q[1] * ay[1] + q[2] * ay[2]; };
			std::unordered_map<uint64_t, uint32_t> byPos;
			size_t cellsLeft = 400000;		// ponytail: a broken cell size stops here instead of hanging
			for (size_t t = 0; t < tri.size(); t += 3)
			{
				const float* P[3] = { &vp[(size_t)id[tri[t]] * 3], &vp[(size_t)id[tri[t + 1]] * 3], &vp[(size_t)id[tri[t + 2]] * 3] };
				const float* U[3] = { &vuv[(size_t)id[tri[t]] * 2], &vuv[(size_t)id[tri[t + 1]] * 2], &vuv[(size_t)id[tri[t + 2]] * 2] };
				float q[3][2];
				for (int k = 0; k < 3; k++) to2(P[k], q[k]);
				const float den = (q[1][1] - q[2][1]) * (q[0][0] - q[2][0]) + (q[2][0] - q[1][0]) * (q[0][1] - q[2][1]);
				if (fabsf(den) < 1e-9f) continue;
				const float orient = den > 0 ? 1.0f : -1.0f;	// clip with the inside on the left
				auto vertexAt = [&](float u, float v) -> uint32_t
				{
					const uint64_t key = ((uint64_t)(uint32_t)(int32_t)llroundf(u * 256.0f) << 32) | (uint32_t)(int32_t)llroundf(v * 256.0f);
					auto found = byPos.find(key);
					if (found != byPos.end()) return found->second;
					const float wa = ((q[1][1] - q[2][1]) * (u - q[2][0]) + (q[2][0] - q[1][0]) * (v - q[2][1])) / den;
					const float wb = ((q[2][1] - q[0][1]) * (u - q[2][0]) + (q[0][0] - q[2][0]) * (v - q[2][1])) / den;
					const float wc = 1.0f - wa - wb;
					const uint32_t index = (uint32_t)(gp2.size() / 3);
					for (int k = 0; k < 3; k++) gp2.push_back(wa * P[0][k] + wb * P[1][k] + wc * P[2][k]);
					for (int k = 0; k < 2; k++) guv2.push_back(wa * U[0][k] + wb * U[1][k] + wc * U[2][k]);
					byPos.emplace(key, index);
					return index;
				};
				const float minU = (std::min)({ q[0][0], q[1][0], q[2][0] }), maxU = (std::max)({ q[0][0], q[1][0], q[2][0] });
				const float minV = (std::min)({ q[0][1], q[1][1], q[2][1] }), maxV = (std::max)({ q[0][1], q[1][1], q[2][1] });
				const int i0 = (int)floorf(minU / cell), i1 = (int)floorf(maxU / cell);
				const int j0 = (int)floorf(minV / cell), j1 = (int)floorf(maxV / cell);
				std::vector<std::array<float, 2>> poly, next;
				for (int j = j0; j <= j1; j++)
					for (int i = i0; i <= i1; i++)
					{
						if (cellsLeft == 0) break;
						cellsLeft--;
						const float u0 = i * cell, u1 = (i + 1) * cell, v0 = j * cell, v1 = (j + 1) * cell;
						poly = { { u0, v0 }, { u1, v0 }, { u1, v1 }, { u0, v1 } };
						// Sutherland-Hodgman against the triangle's three edges.
						for (int e = 0; e < 3 && poly.size() >= 3; e++)
						{
							const float* a = q[e];
							const float* b = q[(e + 1) % 3];
							auto side = [&](const std::array<float, 2>& x)
							{
								return orient * ((b[0] - a[0]) * (x[1] - a[1]) - (b[1] - a[1]) * (x[0] - a[0]));
							};
							next.clear();
							for (size_t k = 0; k < poly.size(); k++)
							{
								const auto& S = poly[k];
								const auto& E = poly[(k + 1) % poly.size()];
								const float ds = side(S), de = side(E);
								if ((ds >= 0) != (de >= 0))
								{
									const float tt = ds / (ds - de);
									next.push_back({ S[0] + (E[0] - S[0]) * tt, S[1] + (E[1] - S[1]) * tt });
								}
								if (de >= 0) next.push_back(E);
							}
							poly.swap(next);
						}
						if (poly.size() < 3) continue;
						uint32_t ids[16];
						int n = 0;
						for (const auto& x : poly)
						{
							const uint32_t v = vertexAt(x[0], x[1]);
							if (n == 0 || ids[n - 1] != v) { if (n < 16) ids[n++] = v; }
						}
						while (n > 1 && ids[n - 1] == ids[0]) n--;
						for (int k = 1; k + 1 < n; k++)
							if (ids[0] != ids[k] && ids[k] != ids[k + 1] && ids[0] != ids[k + 1])
								done.push_back({ { ids[0], ids[k], ids[k + 1] } });
					}
			}
		}

		// Move every point once, then emit.
		const float out[3] = { planeN[0], planeN[1], planeN[2] };
		float dPdu[3], dPdv[3];
		bool smooth = false;
		for (size_t t = 0; t < tri.size() && !smooth; t += 3)
			smooth = TextureTangents(&vp[(size_t)id[tri[t]] * 3], &vp[(size_t)id[tri[t + 1]] * 3], &vp[(size_t)id[tri[t + 2]] * 3],
				&vuv[(size_t)id[tri[t]] * 2], &vuv[(size_t)id[tri[t + 1]] * 2], &vuv[(size_t)id[tri[t + 2]] * 2], dPdu, dPdv);
		const int hlevel = smooth ? HeightLevelFor(*heights, cell, dPdu, dPdv) : 0;
		vp.swap(gp2);
		vuv.swap(guv2);
		vflat.assign(vp.size() / 3, 0);	// the outer edge is held by the fade (zero at the rim)
		const size_t points = vp.size() / 3;
		std::vector<float> gn(points * 3);
		const std::vector<float> vp0 = turnSegs.empty() ? std::vector<float>() : vp;	// before carving, for the strips
		for (size_t i = 0; i < points; i++)
		{
			float* p = &vp[i * 3];
			const float* uv = &vuv[i * 2];
			float rimDist = FLT_MAX;
			if (!vflat[i])
				for (const auto& seg : rimSegs)
				{
					const float* a = seg.data();
					const float* b = seg.data() + 3;
					const float ab[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, ap[3] = { p[0] - a[0], p[1] - a[1], p[2] - a[2] };
					const float l2 = ab[0] * ab[0] + ab[1] * ab[1] + ab[2] * ab[2];
					const float t = l2 > 1e-12f ? std::clamp((ap[0] * ab[0] + ap[1] * ab[1] + ap[2] * ab[2]) / l2, 0.0f, 1.0f) : 0.0f;
					const float d[3] = { ap[0] - ab[0] * t, ap[1] - ab[1] * t, ap[2] - ab[2] * t };
					rimDist = (std::min)(rimDist, d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
				}
			const float allowed = vflat[i] ? 0.0f : reliefAllowed(p) * rimFade(sqrtf(rimDist));
			const float d = reliefOffset(SampleHeight(*heights, uv[0], uv[1], randomTile, hlevel), allowed);	// see the wall grid
			if (smooth)
				DisplacedNormal(*heights, dPdu, dPdv, out, displaceAmount * allowed, uv, &gn[i * 3], randomTile, hlevel);
			for (int k = 0; k < 3; k++) p[k] += out[k] * d;
		}
		// The edges of the cut that lie on a turning edge, each with the point
		// of its triangle across from it (which way is inward).
		struct Skirt { uint32_t a, b, c; };
		std::vector<Skirt> skirts;
		if (!turnSegs.empty() && !raised)	// raised: the wall on the edge covers it
		{
			auto onTurn = [&](const float* p)
			{
				for (const auto& seg : turnSegs)
				{
					const float* a = seg.data();
					const float* b = seg.data() + 3;
					const float ab[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, ap[3] = { p[0] - a[0], p[1] - a[1], p[2] - a[2] };
					const float l2 = ab[0] * ab[0] + ab[1] * ab[1] + ab[2] * ab[2];
					const float t = l2 > 1e-12f ? std::clamp((ap[0] * ab[0] + ap[1] * ab[1] + ap[2] * ab[2]) / l2, 0.0f, 1.0f) : 0.0f;
					const float d[3] = { ap[0] - ab[0] * t, ap[1] - ab[1] * t, ap[2] - ab[2] * t };
					if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < 1.0f / 256.0f) return true;
				}
				return false;
			};
			std::unordered_map<uint64_t, int> cutUse;
			for (const Tri& t : done)
				for (int e = 0; e < 3; e++) cutUse[edgeKey(t.v[e], t.v[(e + 1) % 3])]++;
			for (const Tri& t : done)
				for (int e = 0; e < 3; e++)
				{
					const uint32_t a = t.v[e], b = t.v[(e + 1) % 3];
					if (cutUse[edgeKey(a, b)] == 1 && onTurn(&vp0[(size_t)a * 3]) && onTurn(&vp0[(size_t)b * 3]))
						skirts.push_back({ a, b, t.v[(e + 2) % 3] });
				}
		}
		EnsureGeometryCapacity((uint32_t)(done.size() + skirts.size() * 2) * 3);
		for (const Tri& t : done)
		{
			float pos[9], uvs[6], nrm[9];
			for (int k = 0; k < 3; k++)
			{
				memcpy(&pos[k * 3], &vp[(size_t)t.v[k] * 3], 12);
				memcpy(&uvs[k * 2], &vuv[(size_t)t.v[k] * 2], 8);
				memcpy(&nrm[k * 3], &gn[(size_t)t.v[k] * 3], 12);
			}
			emitDisplaced(pos, uvs, smooth ? nrm : nullptr);
		}
		for (const Skirt& sk : skirts)
		{
			const float* a0 = &vp0[(size_t)sk.a * 3];
			const float* b0 = &vp0[(size_t)sk.b * 3];
			const float* c0 = &vp0[(size_t)sk.c * 3];
			float inward[3], len = 0;
			for (int k = 0; k < 3; k++) inward[k] = c0[k] - (a0[k] + b0[k]) * 0.5f;
			const float along = inward[0] * out[0] + inward[1] * out[1] + inward[2] * out[2];
			for (int k = 0; k < 3; k++) { inward[k] -= out[k] * along; len += inward[k] * inward[k]; }
			len = sqrtf(len);
			if (len < 1e-6f) continue;
			for (int k = 0; k < 3; k++) inward[k] /= len;
			const float outward[3] = { -inward[0], -inward[1], -inward[2] };
			float uvOut[2];
			uvAlong(outward, dPdu, dPdv, smooth, uvOut);
			emitSkirt(a0, b0, &vp[(size_t)sk.a * 3], &vp[(size_t)sk.b * 3], &vuv[(size_t)sk.a * 2], &vuv[(size_t)sk.b * 2], inward, uvOut, smooth);
		}
	}
	else if (dt == DT_Triangles && isModel)
	{
		// A posed model: thousands of triangles, every frame. Written in blocks
		// rather than one triangle at a time through emitTriangle - all of a
		// model's triangles share one material and face both ways, so there is
		// nothing per triangle to work out but its normals.
		static std::vector<float> pos;
		static std::vector<RTAttrCPU> attrs;
		pos.resize((size_t)count * 3);
		attrs.resize(count);
		for (int i = 0; i < count; i++)
		{
			const uint8_t* v = vertex(i);
			memcpy(&pos[(size_t)i * 3], v + posOffset, 12);
			RTAttrCPU& a = attrs[i];
			memcpy(&a.u, v + uvOffset, 8);
			a.color = shadeColor;
			a.pad = modelNormals[i];
			a.motion[0] = a.motion[1] = a.motion[2] = 0;
			a.pad2 = 0;
		}
		const uint32_t base = mNumVertices, firstTri = mNumTriangles;
		// Motion into the staged attributes before they are copied: written
		// into the mapped (write-combined) buffer afterwards, 12 bytes every 32,
		// it cost as much as the rest of the model.
		if (motionKey)
		{
			mMotionPos.insert(mMotionPos.end(), pos.begin(), pos.end());
			mNumVertices += count;
			NoteDrawMotion(motionKey, motionVertexFirst, motionPosFirst, attrs.data());
			mNumVertices -= count;
			motionKey = 0;		// noted
		}
		memcpy(mPositionsMap + (size_t)base * 12, pos.data(), (size_t)count * 12);
		memcpy(mAttrsMap + (size_t)base * sizeof(RTAttrCPU), attrs.data(), (size_t)count * sizeof(RTAttrCPU));
		uint32_t* mats = (uint32_t*)mTriMatsMap + firstTri;
		const uint32_t packed = matIndex | RT_TRIMAT_TWOSIDED | (hudModel ? RT_TRIMAT_HUD : 0);
		for (int t = 0; t < numTris; t++) mats[t] = packed;
		if (mTriSurface.size() < (size_t)firstTri + numTris) mTriSurface.resize((size_t)firstTri + numTris + 1024, RTX_SURF_NONE);
		std::fill(mTriSurface.begin() + firstTri, mTriSurface.begin() + firstTri + numTris, surfaceId);
		if (emissive)
			for (int t = 0; t < numTris; t++)
				if (!lightMask || lightMask[t]) mEmissiveTris.push_back(firstTri + t);
		// The scene checksum only has to notice that the model moved: a sample
		// of its vertices does that.
		for (int i = 0; i < count; i += 17) mGeomChecksum += RTVertexHash(&pos[(size_t)i * 3]);
		mNumVertices += count;
		mNumTriangles += numTris;
	}
	else if (dt == DT_Triangles)
	{
		for (int t = 0; t < numTris; t++) emit(t * 3, t * 3 + 1, t * 3 + 2);
	}
	else if (dt == DT_TriangleFan)
	{
		for (int t = 0; t < numTris; t++) emit(0, t + 1, t + 2);
	}
	else // strip
	{
		for (int t = 0; t < numTris; t++)
		{
			if (t & 1) emit(t + 1, t, t + 2);
			else emit(t, t + 1, t + 2);
		}
	}
	flushStaged();
	if (motionKey && mNumVertices > motionVertexFirst)
		NoteDrawMotion(motionKey, motionVertexFirst, motionPosFirst);
	// Which resident surfaces the engine's current wall or plane made: all of
	// its draws have to be, or it is drawn again next frame.
	if (worldCacheable && record) mWorldChecksum += record->checksum;	// to check reuse against drawing
	extern uint64_t gRTXItem;
	if (gRTXItem && mItemsOn)
	{
		RTItem& it = mItems[gRTXItem];
		if (it.frame != mCaptureFrame) { it.frame = mCaptureFrame; it.recs.clear(); it.ptrs.clear(); it.ok = true; it.eraseGen = mDisplaceEraseGen; }
		if (resident && record->replayable) { it.recs.push_back(displaceKey); it.ptrs.push_back(record); }
		else it.ok = false;
	}

	// Camera-facing sprites are near-invisible to shadow rays edge-on; add a
	// perpendicular shadow-proxy quad (visible only to occlusion rays).
	//
	// Emitters get no proxy. Occlusion rays use mask 0x3, which includes
	// proxies, so a burning sprite's own proxy stands between it and anything
	// behind it and blocks its light into the whole back half-space - fire
	// lighting only the side it faces. A light source should not shadow
	// itself, and fire casting a shadow of itself is not a thing anyway.
	if (dt == DT_TriangleStrip && count == 4 && !emissive)
	{
		float p[4][3], u[4][2];
		for (int i = 0; i < 4; i++)
		{
			const uint8_t* v = vertex(i);
			memcpy(p[i], v + posOffset, 12);
			memcpy(u[i], v + uvOffset, 8);
		}
		float cx = 0, cz = 0;
		for (int i = 0; i < 4; i++) { cx += p[i][0]; cz += p[i][2]; }
		cx *= 0.25f;
		cz *= 0.25f;
		float q[4][3];
		for (int i = 0; i < 4; i++)
		{
			// 90 degrees about the vertical axis (position component 1)
			float dx = p[i][0] - cx, dz = p[i][2] - cz;
			q[i][0] = cx + dz;
			q[i][1] = p[i][1];
			q[i][2] = cz - dx;
		}
		auto pushShadow = [&](int a, int b, int c2)
		{
			ShadowTri st;
			const int idx[3] = { a, b, c2 };
			for (int k = 0; k < 3; k++)
			{
				memcpy(&st.pos[k * 3], q[idx[k]], 12);
				st.uv[k * 2] = u[idx[k]][0];
				st.uv[k * 2 + 1] = u[idx[k]][1];
			}
			st.shade = shadeColor;
			st.matIndex = matIndex;
			mShadowTris.push_back(st);
		};
		pushShadow(0, 1, 2);
		pushShadow(2, 1, 3);
	}
}

void D3D12Raytracer::CaptureSkyTriangle(const float* p0, const float* p1, const float* p2)
{
	if (mSkyMatIndex < 0)
	{
		RTCaptureMaterial m = {};
		m.textureSlot = -1;
		m.brightSlot = -1;
		m.emissiveTint = 0xFFFFFFFFu;
		m.emissiveScale = 0.0f;
		m.roughness = 1.0f;
		mSkyMatIndex = (int)mMaterials.size();
		mMaterials.push_back(m);
		mMaterialNames.push_back("SKY");
		mMaterialViewOwned.push_back(0);
	}

	EnsureGeometryCapacity(3);
	uint32_t base = mNumVertices;
	const float* pts[3] = { p0, p1, p2 };
	for (int k = 0; k < 3; k++)
	{
		memcpy(mPositionsMap + (size_t)(base + k) * 12, pts[k], 12);
		RTAttrCPU a = { 0.0f, 0.0f, 0xFFFFFFFFu, 0 };
		memcpy(mAttrsMap + (size_t)(base + k) * sizeof(RTAttrCPU), &a, sizeof a);
	}
	((uint32_t*)mTriMatsMap)[mNumTriangles] = (uint32_t)mSkyMatIndex | RT_TRIMAT_SKY;
	mNumVertices += 3;
	mNumTriangles++;
}

// Free-function hooks for the core renderer (which cannot include D3D12
// headers): sky-surface capture during the full-map pass.
void RTXCaptureSkyTri(const float* p0, const float* p1, const float* p2)
{
	if (!d3d12_rt_skyseal) return;
	auto device = D3D12RenderDevice::Instance();
	if (!device || !device->RTActive()) return;
	device->GetRaytracer()->CaptureSkyTriangle(p0, p1, p2);
}

void RTXCaptureSkyQuad(float x1, float y1, float x2, float y2,
	float t1, float t2, float b1, float b2)
{
	// wall-space quad: (x, height, y) matching the captured vertex layout
	float c0[3] = { x1, b1, y1 };
	float c1[3] = { x2, b2, y2 };
	float c2[3] = { x2, t2, y2 };
	float c3[3] = { x1, t1, y1 };
	RTXCaptureSkyTri(c0, c1, c2);
	RTXCaptureSkyTri(c0, c2, c3);
}

//==========================================================================
//
// Per-frame assembly helpers: cached emissive injection (lights stay lit
// when the camera looks away), sprite shadow proxies, editor light list.
//
//==========================================================================

struct MapRecord;
extern MapRecord* currentLevel;

void D3D12Raytracer::InjectCachedEmissives()
{
	if ((const void*)currentLevel != mCacheLevel)
	{
		mEmissiveCache.clear();
		mCacheLevel = currentLevel;
		mOverriddenSurfaceTex.clear();
		mSlimPending = true;
		return;
	}

	int whiteSlot = mDevice->GetWhiteSrvSlot();
	for (auto& pair : mEmissiveCache)
	{
		if (mFrameEmissiveKeys.count(pair.first)) continue;
		auto& e = pair.second;

		RTCaptureMaterial mat = e.material;
		ApplyMaterialOverride(e.name.GetChars(), mat, whiteSlot);
		if (mat.brightSlot < 0 || mat.emissiveScale <= 0) continue;

		EnsureGeometryCapacity(3);
		uint32_t base = mNumVertices;
		for (int k = 0; k < 3; k++)
		{
			memcpy(mPositionsMap + (size_t)(base + k) * 12, &e.pos[k * 3], 12);
			RTAttrCPU a = { e.uv[k * 2], e.uv[k * 2 + 1], e.shade, 0 };
			memcpy(mAttrsMap + (size_t)(base + k) * sizeof(RTAttrCPU), &a, sizeof a);
		}
		uint32_t matIndex = (uint32_t)mMaterials.size();
		mMaterials.push_back(mat);
		mMaterialNames.push_back(e.name);
		mMaterialViewOwned.push_back(0);
		((uint32_t*)mTriMatsMap)[mNumTriangles] = matIndex | RT_TRIMAT_TWOSIDED;
		mEmissiveTris.push_back(mNumTriangles);
		mNumVertices += 3;
		mNumTriangles++;
	}
}

//---------------------------------------------------------------------------
//
// The player's own shadow.
//
// Every other caster arrives through the draw capture, and in first person the
// player's sprite is never drawn - so the one body always standing in the
// light was the only thing in the level not casting anything. This builds it
// directly: two quads crossed at right angles, in the shadow-only mask, so it
// is invisible to primary rays and blocks light like any other sprite proxy.
//
// A cross rather than a single billboard because a flat quad vanishes edge-on,
// which is exactly what a shadow proxy must not do - the shadow would blink
// out whenever a light lined up with it.
//
//---------------------------------------------------------------------------

void D3D12Raytracer::AppendPlayerShadow()
{
	if (!d3d12_rt_player_shadow) return;

	extern bool RTXPlayerShadowBody(float*, float*, float*, float*, float*);
	float gx, gy, zFeet, zHead, radius;
	if (!RTXPlayerShadowBody(&gx, &gy, &zFeet, &zHead, &radius)) return;

	// Game space to the space the captured vertices live in.
	const float cx = gx, cz = -gy;
	// The ray tracer's y is up (-z): with y = z the box stood upside down,
	// from the feet down into the floor.
	const float yFeet = -zFeet, yHead = -zHead;

	// Solid white, so the occlusion ray's alpha test always passes: this is a
	// silhouette, not a texture.
	RTCaptureMaterial mat = {};
	mat.textureSlot = mDevice->GetWhiteSrvSlot();
	mat.brightSlot = -1;
	mat.emissiveScale = 0.0f;
	mat.emissiveTint = 0xFFFFFFFF;
	mat.metallic = 0.0f;
	mat.roughness = 1.0f;
	mat.surfaceSet = 0.0f;
	const uint32_t matIndex = (uint32_t)mMaterials.size();
	mMaterials.push_back(mat);
	mMaterialNames.push_back(FString("PlayerShadow"));
	mMaterialViewOwned.push_back(0);

	// The HD pack's Duke when it is loaded: a body-shaped shadow, animated
	// with his walk, instead of two crossed boards.
	extern bool RTXPlayerModelTris(std::vector<float>& out);
	static std::vector<float> body;
	body.clear();
	if (d3d12_rt_player_model && RTXPlayerModelTris(body))
	{
		for (size_t t = 0; t + 9 <= body.size(); t += 9)
		{
			ShadowTri st;
			memcpy(st.pos, &body[t], sizeof st.pos);
			for (int k = 0; k < 6; k++) st.uv[k] = 0.5f;
			st.shade = 0xFFFFFFFF;
			st.matIndex = matIndex;
			mShadowTris.push_back(st);
		}
		return;
	}
	auto quad = [&](float dx, float dz)
	{
		const float corner[4][3] = {
			{ cx - dx, yFeet, cz - dz }, { cx - dx, yHead, cz - dz },
			{ cx + dx, yHead, cz + dz }, { cx + dx, yFeet, cz + dz },
		};
		const float uv[4][2] = { {0, 1}, {0, 0}, {1, 0}, {1, 1} };
		auto tri = [&](int a, int b, int c)
		{
			ShadowTri st;
			const int idx[3] = { a, b, c };
			for (int k = 0; k < 3; k++)
			{
				memcpy(&st.pos[k * 3], corner[idx[k]], 12);
				st.uv[k * 2] = uv[idx[k]][0];
				st.uv[k * 2 + 1] = uv[idx[k]][1];
			}
			st.shade = 0xFFFFFFFF;
			st.matIndex = matIndex;
			mShadowTris.push_back(st);
		};
		tri(0, 1, 2);
		tri(0, 2, 3);
	};
	quad(radius, 0.0f);
	quad(0.0f, radius);
}

void D3D12Raytracer::AppendShadowProxies()
{
	{
		const double t0 = I_msTimeF();
		FinishDisplacedRegion();
		mCacheStats.finishMs = I_msTimeF() - t0;
	}
	AppendPlayerShadow();
	mMainTriangles = mNumTriangles;
	if (mShadowTris.empty()) return;

	EnsureGeometryCapacity((uint32_t)mShadowTris.size() * 3);
	for (const auto& t : mShadowTris)
	{
		uint32_t base = mNumVertices;
		for (int k = 0; k < 3; k++)
		{
			memcpy(mPositionsMap + (size_t)(base + k) * 12, &t.pos[k * 3], 12);
			RTAttrCPU a = { t.uv[k * 2], t.uv[k * 2 + 1], t.shade, 0 };
			memcpy(mAttrsMap + (size_t)(base + k) * sizeof(RTAttrCPU), &a, sizeof a);
		}
		((uint32_t*)mTriMatsMap)[mNumTriangles] = t.matIndex | RT_TRIMAT_TWOSIDED;
		mNumVertices += 3;
		mNumTriangles++;
	}
}

RTMaterialDebug D3D12Raytracer::DebugForMaterial(const char* name) const
{
	RTMaterialDebug d;
	if (!name || !name[0] || !mTriMatsMap || !mPositionsMap) return d;

	const uint32_t* trimats = (const uint32_t*)mTriMatsMap;
	float nearest = FLT_MAX;
	for (uint32_t tri = 0; tri < mNumTriangles; tri++)
	{
		uint32_t packed = trimats[tri];
		uint32_t index = packed & RT_TRIMAT_INDEX;
		if (index >= mMaterialNames.size()) continue;
		if (mMaterialNames[index].Compare(name) != 0) continue;

		d.triangles++;
		if (packed & RT_TRIMAT_SPRITE) d.sprite = true;
		if (packed & RT_TRIMAT_TWOSIDED) d.twoSided = true;
		if (packed & RT_TRIMAT_FLIP) d.flipped = true;
		if (index < mMaterialViewOwned.size() && mMaterialViewOwned[index]) d.viewOwned = true;
		const auto& mat = mMaterials[index];
		d.emissiveScale = mat.emissiveScale;
		d.brightSlot = mat.brightSlot;
		if (mat.brightSlot >= 0 && mat.emissiveScale > 0) d.emissiveTris++;

		const float* p = (const float*)(mPositionsMap + (size_t)tri * 3 * 12);
		for (int v = 0; v < 3; v++)
		{
			float dx = p[v * 3 + 0] - mCameraWorld[0];
			float dy = p[v * 3 + 1] - mCameraWorld[1];
			float dz = p[v * 3 + 2] - mCameraWorld[2];
			nearest = (std::min)(nearest, dx * dx + dy * dy + dz * dz);
		}
	}
	if (nearest < FLT_MAX) d.nearestDist = sqrtf(nearest);
	return d;
}

void D3D12Raytracer::BuildLightListForEditor()
{
	mLightList.clear();
	if (!EditorActive()) return;

	std::unordered_map<std::string, int> index;
	const uint32_t* trimats = (const uint32_t*)mTriMatsMap;
	for (uint32_t tri : mEmissiveTris)
	{
		const auto& mat = mMaterials[trimats[tri] & RT_TRIMAT_INDEX];
		const FString& name = mMaterialNames[trimats[tri] & RT_TRIMAT_INDEX];
		auto it = index.find(name.GetChars());
		if (it == index.end())
		{
			index[name.GetChars()] = (int)mLightList.size();
			mLightList.push_back({ name, 1, mat.emissiveScale });
		}
		else
		{
			mLightList[it->second].triangles++;
		}
	}
}

//==========================================================================
//
// Light tree: binary BVH over emissive triangles, built per frame. Leaves
// store one triangle; nodes store bounds + total power. The shader picks
// a light by stochastic traversal weighted with power / distance^2.
//
//==========================================================================

uint32_t D3D12Raytracer::BuildLightNode(std::vector<uint32_t>& items, size_t begin, size_t end)
{
	uint32_t nodeIndex = (uint32_t)mLightNodes.size();
	mLightNodes.push_back(RTLightNode{});

	float bmin[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
	float bmax[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
	double power = 0;
	// Orientation cone over the emitters below this node: the average facing,
	// and the widest angle any of them departs from it.
	double axisAcc[3] = { 0, 0, 0 };
	bool anyTwoSided = false;
	// Area, emission, facing are the triangle's own and were worked out once in
	// BuildLightTree: here they are only summed, at every level of the tree.
	for (size_t i = begin; i < end; i++)
	{
		const RTLightBuildTri& lt = mLightBuild[items[i]];
		const float* p = lt.p;
		for (int v = 0; v < 3; v++)
		{
			for (int a = 0; a < 3; a++)
			{
				bmin[a] = (std::min)(bmin[a], p[v * 3 + a]);
				bmax[a] = (std::max)(bmax[a], p[v * 3 + a]);
			}
		}
		power += lt.power;
		if (lt.twoSided) anyTwoSided = true;
		if (lt.hasNormal) { axisAcc[0] += lt.n[0]; axisAcc[1] += lt.n[1]; axisAcc[2] += lt.n[2]; }
	}

	// The cone: mean direction, and the cosine of the widest departure from it.
	float coneAxis[3] = { 0, 1, 0 };
	float cosThetaO = -1.0f;			// -1 = no useful bound, treat as all directions
	{
		XMVECTOR a = XMVectorSet((float)axisAcc[0], (float)axisAcc[1], (float)axisAcc[2], 0);
		if (XMVectorGetX(XMVector3LengthSq(a)) > 1e-12f)
		{
			a = XMVector3Normalize(a);
			XMStoreFloat3((XMFLOAT3*)coneAxis, a);
			float worst = 1.0f;
			for (size_t i = begin; i < end; i++)
			{
				const RTLightBuildTri& lt = mLightBuild[items[i]];
				if (lt.hasNormal) worst = (std::min)(worst, coneAxis[0] * lt.n[0] + coneAxis[1] * lt.n[1] + coneAxis[2] * lt.n[2]);
			}
			cosThetaO = worst;
		}
	}

	if (end - begin == 1)
	{
		auto& node = mLightNodes[nodeIndex];
		memcpy(node.bmin, bmin, sizeof bmin);
		memcpy(node.bmax, bmax, sizeof bmax);
		memcpy(node.axis, coneAxis, sizeof coneAxis);
		node.cosThetaO = cosThetaO;
		node.emitTwoSided = anyTwoSided ? 1.0f : 0.0f;
		node.power = (float)power;
		node.params = 0x80000000u | mLightBuild[items[begin]].tri;
		return nodeIndex;
	}

	// split at the centroid median of the largest axis
	int axis = 0;
	float extent = bmax[0] - bmin[0];
	for (int a = 1; a < 3; a++)
	{
		if (bmax[a] - bmin[a] > extent) { extent = bmax[a] - bmin[a]; axis = a; }
	}
	size_t mid = (begin + end) / 2;
	std::nth_element(items.begin() + begin, items.begin() + mid, items.begin() + end,
		[this, axis](uint32_t a, uint32_t b)
		{
			return mLightBuild[a].centroid[axis] < mLightBuild[b].centroid[axis];
		});

	BuildLightNode(items, begin, mid);					// left child = nodeIndex + 1 (preorder)
	uint32_t right = BuildLightNode(items, mid, end);

	auto& node = mLightNodes[nodeIndex];
	memcpy(node.bmin, bmin, sizeof bmin);
	memcpy(node.bmax, bmax, sizeof bmax);
	memcpy(node.axis, coneAxis, sizeof coneAxis);
	node.cosThetaO = cosThetaO;
	node.emitTwoSided = anyTwoSided ? 1.0f : 0.0f;
	node.power = (float)power;
	node.params = right;
	return nodeIndex;
}

void D3D12Raytracer::BuildLightTree()
{
	if (mEmissiveTris.empty() || !mPositionsMap || !mTriMatsMap)
	{
		mLightNodes.clear();
		mLightBuildPrev.clear();
		return;
	}
	mLightBuild.resize(mEmissiveTris.size());
	mLightBuildOrder.resize(mEmissiveTris.size());
	for (size_t i = 0; i < mEmissiveTris.size(); i++)
	{
		RTLightBuildTri& lt = mLightBuild[i];
		lt = {};
		lt.tri = mEmissiveTris[i];
		memcpy(lt.p, mPositionsMap + (size_t)lt.tri * 3 * 12, sizeof lt.p);
		lt.packed = ((const uint32_t*)mTriMatsMap)[lt.tri];
		for (int a = 0; a < 3; a++) lt.centroid[a] = lt.p[a] + lt.p[3 + a] + lt.p[6 + a];
		mLightBuildOrder[i] = (uint32_t)i;

		const float* p = lt.p;
		XMVECTOR e0 = XMVectorSet(p[3] - p[0], p[4] - p[1], p[5] - p[2], 0);
		XMVECTOR e1 = XMVectorSet(p[6] - p[0], p[7] - p[1], p[8] - p[2], 0);
		const float area = XMVectorGetX(XMVector3Length(XMVector3Cross(e0, e1))) * 0.5f;

		// Weight by how much light the triangle actually emits, not by how big
		// it is. Area alone made the tree blind to brightness: a large dim
		// surface outranked a small bright lamp, and since the traversal
		// probabilities come from these weights, turning one emitter off
		// reshaped the tree and changed which lights every other surface
		// sampled - a light across the room could start contributing for no
		// visible reason.
		float radiance = 1.0f;
		const uint32_t mi = lt.packed & RT_TRIMAT_INDEX;
		if (mi < mMaterials.size())
		{
			const auto& m = mMaterials[mi];
			const uint32_t t = m.emissiveTint;
			// Weighted by what the material actually emits, texture and all:
			// scale x tint alone counted a lamp that is 95% black as a full-
			// strength emitter, picked far more often than it deserved.
			const float mr = m.meanEmission[0] * ((t & 0xFF) / 255.0f);
			const float mg = m.meanEmission[1] * (((t >> 8) & 0xFF) / 255.0f);
			const float mb = m.meanEmission[2] * (((t >> 16) & 0xFF) / 255.0f);
			radiance = m.emissiveScale * (0.2126f * mr + 0.7152f * mg + 0.0722f * mb);
		}
		lt.power = area * (std::max)(radiance, 1e-6f);

		// A sprite radiates the same in every direction, and a two-sided
		// surface emits from both faces - neither can be bounded by a cone, so
		// one of them below makes the whole node directionless.
		lt.twoSided = (lt.packed & (RT_TRIMAT_SPRITE | RT_TRIMAT_TWOSIDED)) ? 1 : 0;
		XMVECTOR nrm = XMVector3Normalize(XMVector3Cross(e0, e1));
		if (lt.packed & RT_TRIMAT_FLIP) nrm = XMVectorNegate(nrm);
		XMStoreFloat3((XMFLOAT3*)lt.n, nrm);
		lt.hasNormal = (isfinite(lt.n[0]) && isfinite(lt.n[1]) && isfinite(lt.n[2])) ? 1 : 0;
	}
	// The tree is a function of these alone (positions, materials and their
	// emission included), so when not one of them changed - every frame with
	// nothing glowing on the move - last frame's tree is this frame's.
	if (!mLightNodes.empty() && mLightBuildPrev.size() == mLightBuild.size() &&
		!memcmp(mLightBuildPrev.data(), mLightBuild.data(), mLightBuild.size() * sizeof(RTLightBuildTri)))
		return;
	mLightNodes.clear();
	mLightNodes.reserve(mEmissiveTris.size() * 2);
	BuildLightNode(mLightBuildOrder, 0, mLightBuildOrder.size());
	mLightBuildPrev = mLightBuild;
}

//==========================================================================
//
// Acceleration structure + dispatch
//
//==========================================================================

void D3D12Raytracer::EnsureResourceBuffer(ComPtr<ID3D12Resource>& buffer, UINT64& capacity, UINT64 needed,
	D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags)
{
	if (needed <= capacity) return;
	UINT64 newCapacity = 65536;
	while (newCapacity < needed) newCapacity *= 2;

	if (buffer) mDevice->DeferRelease(buffer);

	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = heapType;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = newCapacity;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Flags = flags;

	HRESULT hr = mDevice->GetDevice()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&buffer));
	if (FAILED(hr))
	{
		mDevice->DumpDebugMessages();
		I_FatalError("D3D12: RT buffer allocation failed (0x%08x), device removed reason 0x%08x", (unsigned)hr, (unsigned)mDevice->GetDevice()->GetDeviceRemovedReason());
	}
	capacity = newCapacity;
}

void D3D12Raytracer::EnsureOutputTextures(int renderW, int renderH, int targetW, int targetH)
{
	if (renderW == mRenderWidth && renderH == mRenderHeight && targetW == mTargetWidth && targetH == mTargetHeight && mOutput)
		return;

	ComPtr<ID3D12Resource>* textures[] =
	{
		std::addressof(mOutput), std::addressof(mAccum), std::addressof(mGBColor), std::addressof(mGBAlbedo),
		std::addressof(mGBSpec), std::addressof(mGBNormals), std::addressof(mGBRough), std::addressof(mGBDepth),
		std::addressof(mGBMotion), std::addressof(mDlssOut), std::addressof(mOverlay),
	};
	for (auto* tex : textures)
	{
		if (*tex) mDevice->DeferRelease(*tex);
		tex->Reset();
	}

	auto makeTex = [&](DXGI_FORMAT format, int w, int h) -> ComPtr<ID3D12Resource>
	{
		D3D12_HEAP_PROPERTIES heap = {};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = w;
		desc.Height = h;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = format;
		desc.SampleDesc.Count = 1;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		ComPtr<ID3D12Resource> tex;
		HRESULT hr = mDevice->GetDevice()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&tex));
		if (FAILED(hr))
			I_FatalError("D3D12: RT output texture creation failed (0x%08x)", (unsigned)hr);
		return tex;
	};

	mOutput = makeTex(DXGI_FORMAT_R8G8B8A8_UNORM, targetW, targetH);
	mAccum = makeTex(DXGI_FORMAT_R32G32B32A32_FLOAT, targetW, targetH);
	mGBColor = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, renderW, renderH);
	// 16-bit: RR divides by these, and in 8-bit linear a dark texture has only
	// a handful of levels left.
	mGBAlbedo = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, renderW, renderH);
	mGBSpec = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, renderW, renderH);
	mGBNormals = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, renderW, renderH);
	mGBRough = makeTex(DXGI_FORMAT_R8_UNORM, renderW, renderH);
	mGBDepth = makeTex(DXGI_FORMAT_R32_FLOAT, renderW, renderH);
	mGBMotion = makeTex(DXGI_FORMAT_R16G16_FLOAT, renderW, renderH);
	mDlssOut = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, targetW, targetH);
	mOverlay = makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, renderW, renderH);
	{
		D3D12_UNORDERED_ACCESS_VIEW_DESC ouav = {};
		ouav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ouav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		mDevice->GetDevice()->CreateUnorderedAccessView(mOverlay.Get(), nullptr, &ouav, mDevice->GpuHeapCpuHandle(mOutputUavSlot + 14));
	}

	// Two reservoir buffers, one per pixel, swapped every frame: this frame's
	// chosen light and last frame's. Carrying the choice forward is what lets
	// a light that failed its shadow test stop being re-picked, and a light
	// known to be visible keep being used - see the ReSTIR block in the shader.
	{
		const UINT64 bytes = (UINT64)renderW * renderH * 32;
		for (int i = 0; i < 2; i++)
		{
			if (mReservoir[i]) mDevice->DeferRelease(mReservoir[i]);
			D3D12_HEAP_PROPERTIES rheap = {};
			rheap.Type = D3D12_HEAP_TYPE_DEFAULT;
			D3D12_RESOURCE_DESC rdesc = {};
			rdesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			rdesc.Width = bytes;
			rdesc.Height = 1;
			rdesc.DepthOrArraySize = 1;
			rdesc.MipLevels = 1;
			rdesc.SampleDesc.Count = 1;
			rdesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			rdesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			mDevice->GetDevice()->CreateCommittedResource(&rheap, D3D12_HEAP_FLAG_NONE, &rdesc,
				D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&mReservoir[i]));
		}
		for (int i = 0; i < 2; i++)
		{
			D3D12_UNORDERED_ACCESS_VIEW_DESC ruav = {};
			ruav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			ruav.Format = DXGI_FORMAT_UNKNOWN;
			ruav.Buffer.NumElements = (UINT)((UINT64)renderW * renderH);
			ruav.Buffer.StructureByteStride = 32;
			mDevice->GetDevice()->CreateUnorderedAccessView(mReservoir[i].Get(), nullptr, &ruav,
				mDevice->GpuHeapCpuHandle(mOutputUavSlot + 12 + i));
		}
		mReservoirValid = false;		// nothing to reuse until one is written
	}

	mRenderWidth = renderW;
	mRenderHeight = renderH;
	mTargetWidth = targetW;
	mTargetHeight = targetH;
	mOutputIsUavState = true;
	mAccumCount = 0;

	// UAV run in the shader-visible heap (u0..u9)
	struct { ID3D12Resource* res; DXGI_FORMAT fmt; } uavs[] =
	{
		{ mOutput.Get(), DXGI_FORMAT_R8G8B8A8_UNORM },
		{ mAccum.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT },
		{ mGBColor.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT },
		{ mGBAlbedo.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT },
		{ mGBSpec.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT },
		{ mGBNormals.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT },
		{ mGBRough.Get(), DXGI_FORMAT_R8_UNORM },
		{ mGBDepth.Get(), DXGI_FORMAT_R32_FLOAT },
		{ mGBMotion.Get(), DXGI_FORMAT_R16G16_FLOAT },
		{ mDlssOut.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT },
	};
	for (int i = 0; i < 10; i++)
	{
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		uav.Format = uavs[i].fmt;
		mDevice->GetDevice()->CreateUnorderedAccessView(uavs[i].res, nullptr, &uav, mDevice->GpuHeapCpuHandle(mOutputUavSlot + i));
	}

	// SRV for the composite blit
	D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
	srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	mDevice->GetDevice()->CreateShaderResourceView(mOutput.Get(), &srv, mDevice->SrvCpuHandle(mOutputSrvSlot));
}

// The GPU reads this frame's geometry set directly (see mPosSet).
void D3D12Raytracer::UploadGeometry()
{
	mPositionsGPU = mPositions;
	mAttrsGPU = mAttrs;
	mTriMatsGPU = mTriMats;
}

void D3D12Raytracer::BuildAccelerationStructure()
{
	auto list = mDevice->GetCommandList4();
	uint32_t shadowTris = mNumTriangles - mMainTriangles;

	// The resident region (displaced geometry, the start of the buffers) is
	// split into blocks with their own acceleration structures, built only
	// when a block changed; the rest of the main geometry is rebuilt every frame.
	const uint32_t regionTris = d3d12_rt_region_blas ? (std::min)(mRegionTris, mMainTriangles) : 0;
	const uint32_t chunks = (regionTris + kRegionChunk - 1) / kRegionChunk;
	for (size_t c = chunks; c < mRegionBlas.size(); c++)
		if (mRegionBlas[c].blas) mDevice->DeferRelease(mRegionBlas[c].blas);
	mRegionBlas.resize(chunks);
	const uint32_t dynamicTris = mMainTriangles - regionTris;

	// main geometry (primary + shadow rays)
	D3D12_RAYTRACING_GEOMETRY_DESC geom = {};
	geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	geom.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION;	// non-opaque: any-hit alpha test
	geom.Triangles.VertexBuffer.StartAddress = mPositionsGPU->GetGPUVirtualAddress() + (UINT64)regionTris * 3 * 12;
	geom.Triangles.VertexBuffer.StrideInBytes = 12;
	geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	geom.Triangles.VertexCount = dynamicTris * 3;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blasInputs = {};
	blasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	blasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
	blasInputs.NumDescs = 1;
	blasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	blasInputs.pGeometryDescs = &geom;

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blasInfo = {};
	if (dynamicTris)
		mDevice5->GetRaytracingAccelerationStructurePrebuildInfo(&blasInputs, &blasInfo);

	// The region, when it changed: built fast, as before, since walking into new
	// displaced surfaces changes it often.
	std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> chunkGeom(chunks, geom);
	std::vector<uint32_t> rebuild;
	UINT64 scratchNeeded = 0;
	for (uint32_t c = 0; c < chunks; c++)
	{
		const uint32_t first = c * kRegionChunk, tris = (std::min)(kRegionChunk, regionTris - first);
		auto& rb = mRegionBlas[c];
		chunkGeom[c].Triangles.VertexBuffer.StartAddress = mPositionsGPU->GetGPUVirtualAddress() + (UINT64)first * 3 * 12;
		chunkGeom[c].Triangles.VertexCount = tris * 3;
		if (!rb.dirty && rb.builtTris == tris && rb.blas) continue;
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in = blasInputs;
		in.pGeometryDescs = &chunkGeom[c];
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
		mDevice5->GetRaytracingAccelerationStructurePrebuildInfo(&in, &info);
		EnsureResourceBuffer(rb.blas, rb.capacity, info.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		scratchNeeded = (std::max)(scratchNeeded, info.ScratchDataSizeInBytes);
		rebuild.push_back(c);
	}

	// sprite shadow proxies (occlusion rays only, instance mask 0x2)
	D3D12_RAYTRACING_GEOMETRY_DESC geomShadow = geom;
	geomShadow.Triangles.VertexBuffer.StartAddress = mPositionsGPU->GetGPUVirtualAddress() + (UINT64)mMainTriangles * 3 * 12;
	geomShadow.Triangles.VertexCount = shadowTris * 3;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blasShadowInputs = blasInputs;
	blasShadowInputs.pGeometryDescs = &geomShadow;

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blasShadowInfo = {};
	if (shadowTris)
		mDevice5->GetRaytracingAccelerationStructurePrebuildInfo(&blasShadowInputs, &blasShadowInfo);

	// Instances: the region blocks, the rest of the main geometry, the shadow proxies.
	const UINT tlasCount = chunks + (dynamicTris ? 1 : 0) + (shadowTris ? 1 : 0);
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs = {};
	tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
	tlasInputs.NumDescs = tlasCount;
	tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasInfo = {};
	mDevice5->GetRaytracingAccelerationStructurePrebuildInfo(&tlasInputs, &tlasInfo);

	scratchNeeded = (std::max)(scratchNeeded, (std::max)(blasInfo.ScratchDataSizeInBytes, tlasInfo.ScratchDataSizeInBytes));
	scratchNeeded = (std::max)(scratchNeeded, blasShadowInfo.ScratchDataSizeInBytes);

	if (dynamicTris)
		EnsureResourceBuffer(mBlas, mBlasCapacity, blasInfo.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	if (shadowTris)
		EnsureResourceBuffer(mBlasShadow, mBlasShadowCapacity, blasShadowInfo.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	EnsureResourceBuffer(mTlas, mTlasCapacity, tlasInfo.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT,
		D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	EnsureResourceBuffer(mScratch, mScratchCapacity, scratchNeeded,
		D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

	std::vector<D3D12_RAYTRACING_INSTANCE_DESC> inst;
	inst.reserve(tlasCount);
	D3D12_RAYTRACING_INSTANCE_DESC one = {};
	one.Transform[0][0] = one.Transform[1][1] = one.Transform[2][2] = 1.0f;
	one.InstanceMask = 0x1;
	for (uint32_t c = 0; c < chunks; c++)
	{
		one.InstanceID = c * kRegionChunk;		// shader: triangle = InstanceID + PrimitiveIndex
		one.AccelerationStructure = mRegionBlas[c].blas->GetGPUVirtualAddress();
		inst.push_back(one);
	}
	if (dynamicTris)
	{
		one.InstanceID = regionTris;
		one.AccelerationStructure = mBlas->GetGPUVirtualAddress();
		inst.push_back(one);
	}
	if (shadowTris)
	{
		one.InstanceID = mMainTriangles;
		one.InstanceMask = 0x2;
		one.AccelerationStructure = mBlasShadow->GetGPUVirtualAddress();
		inst.push_back(one);
	}
	if (!mInstanceDesc || mInstanceDescCapacity < tlasCount)
	{
		if (mInstanceDesc) mDevice->DeferRelease(mInstanceDesc);
		mInstanceDescCapacity = (std::max)(64u, tlasCount * 2);
		mInstanceDesc = mDevice->CreateUploadBuffer(2 * (size_t)mInstanceDescCapacity * sizeof(D3D12_RAYTRACING_INSTANCE_DESC), &mInstanceDescMap);
	}
	const UINT64 instOffset = (UINT64)mDevice->FrameSlot() * mInstanceDescCapacity * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
	if (!inst.empty())
		memcpy((uint8_t*)mInstanceDescMap + instOffset, inst.data(), inst.size() * sizeof(D3D12_RAYTRACING_INSTANCE_DESC));

	D3D12_RESOURCE_BARRIER uavBarrier = {};
	uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	uavBarrier.UAV.pResource = nullptr;		// sync scratch reuse + BLAS builds

	for (uint32_t c : rebuild)
	{
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC b = {};
		b.Inputs = blasInputs;
		b.Inputs.pGeometryDescs = &chunkGeom[c];
		b.DestAccelerationStructureData = mRegionBlas[c].blas->GetGPUVirtualAddress();
		b.ScratchAccelerationStructureData = mScratch->GetGPUVirtualAddress();
		list->BuildRaytracingAccelerationStructure(&b, 0, nullptr);
		list->ResourceBarrier(1, &uavBarrier);
		mRegionBlas[c].dirty = false;
		mRegionBlas[c].builtTris = chunkGeom[c].Triangles.VertexCount / 3;
	}

	if (dynamicTris)
	{
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blasBuild = {};
		blasBuild.Inputs = blasInputs;
		blasBuild.DestAccelerationStructureData = mBlas->GetGPUVirtualAddress();
		blasBuild.ScratchAccelerationStructureData = mScratch->GetGPUVirtualAddress();
		list->BuildRaytracingAccelerationStructure(&blasBuild, 0, nullptr);
		list->ResourceBarrier(1, &uavBarrier);
	}

	if (shadowTris)
	{
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC shadowBuild = {};
		shadowBuild.Inputs = blasShadowInputs;
		shadowBuild.DestAccelerationStructureData = mBlasShadow->GetGPUVirtualAddress();
		shadowBuild.ScratchAccelerationStructureData = mScratch->GetGPUVirtualAddress();
		list->BuildRaytracingAccelerationStructure(&shadowBuild, 0, nullptr);
		list->ResourceBarrier(1, &uavBarrier);
	}

	tlasInputs.InstanceDescs = mInstanceDesc->GetGPUVirtualAddress() + instOffset;
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlasBuild = {};
	tlasBuild.Inputs = tlasInputs;
	tlasBuild.DestAccelerationStructureData = mTlas->GetGPUVirtualAddress();
	tlasBuild.ScratchAccelerationStructureData = mScratch->GetGPUVirtualAddress();
	list->BuildRaytracingAccelerationStructure(&tlasBuild, 0, nullptr);

	uavBarrier.UAV.pResource = mTlas.Get();
	list->ResourceBarrier(1, &uavBarrier);
}

//==========================================================================
//
// In-game editor (M6): crosshair picking + emissive/material overrides,
// persisted in rtx/materials.txt. Console commands are bindable to keys.
//
//==========================================================================

bool D3D12Raytracer::EditorActive() const
{
	return d3d12_rt_editor;
}

const FString& D3D12Raytracer::PickedMaterialName() const
{
	return !mSelected.empty() ? mSelected.front() : mPickedName;
}

bool D3D12Raytracer::IsSelected(const char* name) const
{
	if (!name || !name[0]) return false;
	for (const auto& s : mSelected)
		if (s.Compare(name) == 0) return true;
	return false;
}

void D3D12Raytracer::Select(const char* name, bool additive)
{
	if (!name || !name[0]) return;
	if (!additive)
	{
		mSelected.clear();
		mSelected.push_back(name);
		return;
	}
	for (size_t i = 0; i < mSelected.size(); i++)
	{
		if (mSelected[i].Compare(name) == 0)
		{
			mSelected.erase(mSelected.begin() + i);	// Shift-click toggles off
			return;
		}
	}
	mSelected.push_back(name);
}

void D3D12Raytracer::SetSelectedName(const char* name)
{
	mSelected.clear();
	if (name && name[0]) mSelected.push_back(name);
}

int D3D12Raytracer::GetHighlightFor(const char* name) const
{
	if (!EditorActive() || !name || !name[0]) return 0;
	if (IsSelected(name)) return 2;
	if (mPickedName.IsNotEmpty() && mPickedName.Compare(name) == 0) return 1;
	return 0;
}

//---------------------------------------------------------------------------
//
// Autodesk Standard Surface parameters.
//
// Defaults are this renderer's neutral ones, not MaterialX's (base 0.8,
// specular 1, specular_roughness 0.2): a material nobody has touched is its
// texture, diffuse, with no reflection, and the defaults have to describe
// that or every untouched surface would change.
//
//---------------------------------------------------------------------------

#define SSOFF(f) offsetof(RTXMaterialOverride, f)
const RTXSSParam kRTXStandardSurface[] =
{
	{ "base", "Base", SSOFF(base), 1, { 1 }, 0, 1, RTXSSParam::Rendered, "weight of the diffuse/metal base; multiplies base_color" },
	{ "base_color", "Base", SSOFF(baseColor), 3, { 1, 1, 1 }, 0, 1, RTXSSParam::Rendered, "multiplies the texture" },
	{ "diffuse_roughness", "Base", SSOFF(diffuseRoughness), 1, { 0 }, 0, 1, RTXSSParam::Rendered, "Oren-Nayar: 0 = Lambert, 1 = flat, dusty (moon, clay)" },
	{ "metalness", "Base", SSOFF(metallic), 1, { 0 }, 0, 1, RTXSSParam::Legacy, "0 = dielectric, 1 = metal (reflects base colour)" },
	{ "specular", "Specular", SSOFF(reflection), 1, { 0 }, 0, 1, RTXSSParam::Legacy, "how much reflection there is: 0 none, 1 the full Fresnel amount.\nAs before this renderer also scales metal reflection by it" },
	{ "specular_color", "Specular", SSOFF(specularColor), 3, { 1, 1, 1 }, 0, 1, RTXSSParam::Rendered, "tints the dielectric reflection; a metal's edge colour" },
	{ "specular_roughness", "Specular", SSOFF(roughness), 1, { 1 }, 0, 1, RTXSSParam::Legacy, "0 = mirror, 1 = fully blurred" },
	{ "specular_IOR", "Specular", SSOFF(ior), 1, { 1.5f }, 1, 5, RTXSSParam::Legacy, "1.33 water (2%), 1.5 glass/plastic (4%), 2.4 diamond (17%) head-on" },
	{ "fresnel", "Specular", SSOFF(fresnel), 1, { 1 }, 0, 1, RTXSSParam::Legacy, "on: the reflection follows specular_IOR, weak head-on, strong at grazing angles.\noff: the same at every angle (specular 1 + roughness 0 = a mirror). Not part of Standard Surface", true },
	{ "specular_anisotropy", "Specular", SSOFF(specularAnisotropy), 1, { 0 }, 0, 1, RTXSSParam::Rendered, "stretches the reflection along the texture's U direction (brushed metal)" },
	{ "specular_rotation", "Specular", SSOFF(specularRotation), 1, { 0 }, 0, 1, RTXSSParam::Rendered, "turns the anisotropy direction: 1 = 180 degrees" },
	{ "transmission", "Transmission", SSOFF(transmission), 1, { 0 }, 0, 1, RTXSSParam::Rendered, "light passes through and refracts (glass, water).\nFrom 0.5 up, shadow rays pass through it (untinted)" },
	{ "transmission_color", "Transmission", SSOFF(transmissionColor), 3, { 1, 1, 1 }, 0, 1, RTXSSParam::Rendered, "tint at the surface, or at transmission_depth inside" },
	{ "transmission_depth", "Transmission", SSOFF(transmissionDepth), 1, { 0 }, 0, 512, RTXSSParam::Rendered, "world units at which the inside reaches transmission_color (Beer-Lambert); 0 = tint at the surface" },
	{ "transmission_scatter", "Transmission", SSOFF(transmissionScatter), 3, { 0, 0, 0 }, 0, 1, RTXSSParam::StoredOnly, "scattering inside the volume" },
	{ "transmission_scatter_anisotropy", "Transmission", SSOFF(transmissionScatterAnisotropy), 1, { 0 }, -1, 1, RTXSSParam::StoredOnly, "forward/back scattering of the volume" },
	{ "transmission_dispersion", "Transmission", SSOFF(transmissionDispersion), 1, { 0 }, 0, 100, RTXSSParam::StoredOnly, "Abbe number: spectral spread of refraction" },
	{ "transmission_extra_roughness", "Transmission", SSOFF(transmissionExtraRoughness), 1, { 0 }, -1, 1, RTXSSParam::Rendered, "added to specular_roughness for the refracted light (frosted glass)" },
	{ "subsurface", "Subsurface", SSOFF(subsurface), 1, { 0 }, 0, 1, RTXSSParam::Rendered, "fast fake: diffuse light wraps past the shadow edge, tinted by subsurface_color. No random walk" },
	{ "subsurface_color", "Subsurface", SSOFF(subsurfaceColor), 3, { 1, 1, 1 }, 0, 1, RTXSSParam::Rendered, "the colour of the subsurface part (replaces base colour there; multiplies the texture)" },
	{ "subsurface_radius", "Subsurface", SSOFF(subsurfaceRadius), 3, { 1, 1, 1 }, 0, 2, RTXSSParam::Rendered, "per channel: how far each colour wraps (with scale); larger red = skin-like red edge" },
	{ "subsurface_scale", "Subsurface", SSOFF(subsurfaceScale), 1, { 1 }, 0, 2, RTXSSParam::Rendered, "multiplies the radius; radius x scale = 2 is a full wrap" },
	{ "subsurface_anisotropy", "Subsurface", SSOFF(subsurfaceAnisotropy), 1, { 0 }, -1, 1, RTXSSParam::StoredOnly, "forward/back scattering in the volume" },
	{ "sheen", "Sheen", SSOFF(sheen), 1, { 0 }, 0, 1, RTXSSParam::Rendered, "velvet/dust fuzz that brightens grazing angles" },
	{ "sheen_color", "Sheen", SSOFF(sheenColor), 3, { 1, 1, 1 }, 0, 1, RTXSSParam::Rendered, "" },
	{ "sheen_roughness", "Sheen", SSOFF(sheenRoughness), 1, { 0.3f }, 0, 1, RTXSSParam::Rendered, "low = a tight rim, high = a broad haze" },
	{ "coat", "Coat", SSOFF(coat), 1, { 0 }, 0, 1, RTXSSParam::Rendered, "clear lacquer layer on top of everything (car paint, varnish)" },
	{ "coat_color", "Coat", SSOFF(coatColor), 3, { 1, 1, 1 }, 0, 1, RTXSSParam::Rendered, "tints what is under the coat" },
	{ "coat_roughness", "Coat", SSOFF(coatRoughness), 1, { 0.1f }, 0, 1, RTXSSParam::Rendered, "" },
	{ "coat_anisotropy", "Coat", SSOFF(coatAnisotropy), 1, { 0 }, 0, 1, RTXSSParam::StoredOnly, "" },
	{ "coat_rotation", "Coat", SSOFF(coatRotation), 1, { 0 }, 0, 1, RTXSSParam::StoredOnly, "" },
	{ "coat_IOR", "Coat", SSOFF(coatIOR), 1, { 1.5f }, 1, 3, RTXSSParam::Rendered, "" },
	{ "coat_affect_color", "Coat", SSOFF(coatAffectColor), 1, { 0 }, 0, 1, RTXSSParam::Rendered, "darkens and saturates the base under the coat, as wet or varnished things look" },
	{ "coat_affect_roughness", "Coat", SSOFF(coatAffectRoughness), 1, { 0 }, 0, 1, RTXSSParam::Rendered, "the coat's roughness also roughens the specular under it" },
	{ "thin_film_thickness", "Thin film", SSOFF(thinFilmThickness), 1, { 0 }, 0, 2000, RTXSSParam::Rendered, "nanometres; 0 = off. Soap bubble / oil slick iridescence on the specular" },
	{ "thin_film_IOR", "Thin film", SSOFF(thinFilmIOR), 1, { 1.5f }, 1, 3, RTXSSParam::Rendered, "" },
	{ "emission", "Emission", SSOFF(emissiveScale), 1, { 1 }, 0, 100, RTXSSParam::Emission, "" },
	{ "emission_color", "Emission", SSOFF(tint), 3, { 1, 1, 1 }, 0, 1, RTXSSParam::Emission, "" },
	{ "opacity", "Geometry", SSOFF(opacity), 3, { 1, 1, 1 }, 0, 1, RTXSSParam::Rendered, "stochastic cut-out for every ray (camera, bounces, shadows); rendered as its average" },
	{ "thin_walled", "Geometry", SSOFF(thinWalled), 1, { 0 }, 0, 1, RTXSSParam::Rendered, "an infinitely thin sheet: transmission goes straight through without bending", true },
};
#undef SSOFF
const int kRTXStandardSurfaceCount = (int)(sizeof(kRTXStandardSurface) / sizeof(kRTXStandardSurface[0]));

int RTXParseStandardSurface(RTXMaterialOverride& ov, const char* text)
{
	int set = 0;
	while (text && *text)
	{
		while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') text++;
		const char* eq = strchr(text, '=');
		if (!*text || !eq) break;
		const std::string key(text, eq - text);
		float v[3] = { 0, 0, 0 };
		int n = 0;
		const char* p = eq + 1;
		char* end;
		for (; n < 3; n++)
		{
			v[n] = strtof(p, &end);
			if (end == p) break;
			p = end;
			if (*p != ',') { n++; break; }
			p++;
		}
		text = p;
		while (*text && *text != ' ' && *text != '\t') text++;		// skip anything unparsed
		if (n == 0) continue;
		for (int i = 0; i < kRTXStandardSurfaceCount; i++)
		{
			const auto& par = kRTXStandardSurface[i];
			if (key != par.key) continue;
			float* dst = RTXSSValue(ov, par);
			for (int c = 0; c < par.comps; c++) dst[c] = v[n == 1 ? 0 : (std::min)(c, n - 1)];
			if (par.kind == RTXSSParam::Emission) ov.hasEmissive = true;
			else ov.hasPBR = true;
			set++;
			break;
		}
	}
	return set;
}

FString RTXFormatStandardSurface(const RTXMaterialOverride& ov)
{
	FString out;
	for (int i = 0; i < kRTXStandardSurfaceCount; i++)
	{
		const auto& par = kRTXStandardSurface[i];
		if (par.kind == RTXSSParam::Emission) continue;
		const float* v = RTXSSValue(ov, par);
		bool differs = false;
		for (int c = 0; c < par.comps; c++) differs |= fabsf(v[c] - par.def[par.comps == 1 ? 0 : c]) > 1e-6f;
		if (!differs) continue;
		if (out.Len()) out += " ";
		if (par.comps == 1) out.AppendFormat("%s=%g", par.key, v[0]);
		else out.AppendFormat("%s=%g,%g,%g", par.key, v[0], v[1], v[2]);
	}
	return out;
}

bool RTXStandardSurfaceActive(const RTXMaterialOverride& ov)
{
	for (int i = 0; i < kRTXStandardSurfaceCount; i++)
	{
		const auto& par = kRTXStandardSurface[i];
		if (par.kind != RTXSSParam::Rendered) continue;
		const float* v = RTXSSValue(ov, par);
		for (int c = 0; c < par.comps; c++)
			if (fabsf(v[c] - par.def[par.comps == 1 ? 0 : c]) > 1e-6f) return true;
	}
	return false;
}

// The layered part of an override onto the GPU material. Only called when
// RTXStandardSurfaceActive: everything else keeps the original shading path,
// so an untouched or legacy material renders exactly as it did.
static void ApplyStandardSurface(const RTXMaterialOverride& ov, RTCaptureMaterial& m)
{
	m.ssActive = 1.0f;
	m.base = ov.base;
	m.diffuseRoughness = ov.diffuseRoughness;
	m.coat = ov.coat;
	m.coatRoughness = ov.coatRoughness;
	m.coatIOR = ov.coatIOR;
	m.coatAffectColor = ov.coatAffectColor;
	m.coatAffectRoughness = ov.coatAffectRoughness;
	m.sheen = ov.sheen;
	m.sheenRoughness = ov.sheenRoughness;
	m.thinFilmThickness = ov.thinFilmThickness;
	m.thinFilmIOR = ov.thinFilmIOR;
	m.specularAnisotropy = ov.specularAnisotropy;
	m.transmission = ov.transmission;
	m.transmissionDepth = ov.transmissionDepth;
	m.transmissionExtraRoughness = ov.transmissionExtraRoughness;
	m.specularRotation = ov.specularRotation;
	m.thinWalled = ov.thinWalled;
	m.subsurface = ov.subsurface;
	float meanOpacity = 0;
	for (int c = 0; c < 3; c++)
	{
		m.baseColor[c] = ov.baseColor[c];
		m.specularColor[c] = ov.specularColor[c];
		m.coatColor[c] = ov.coatColor[c];
		m.sheenColor[c] = ov.sheenColor[c];
		m.transmissionColor[c] = ov.transmissionColor[c];
		m.subsurfaceColor[c] = ov.subsurfaceColor[c];
		// ponytail: radius x scale is a wrap amount, not a distance; a real
		// diffusion profile needs a random walk, which was ruled out for speed.
		m.subsurfaceWrap[c] = (std::max)(0.0f, (std::min)(1.0f, ov.subsurfaceRadius[c] * ov.subsurfaceScale * 0.5f));
		meanOpacity += ov.opacity[c] / 3.0f;
	}
	m.transparency = 1.0f - (std::max)(0.0f, (std::min)(1.0f, meanOpacity));
	// ponytail: shadow rays are not refracted or tinted; a mostly
	// transmissive surface simply lets them through, as 'lets light through'
	// does. Tinted shadows would need a transmittance-carrying shadow ray.
	if (ov.transmission >= 0.5f) m.lightTransmit = 1.0f;
}

void D3D12Raytracer::ApplyMaterialOverride(const char* name, RTCaptureMaterial& material, int whiteSlot)
{
	if (!name || mOverrides.empty()) return;
	auto it = mOverrides.find(name);
	if (it == mOverrides.end()) return;

	const auto& ov = it->second;
	// Only ever turned on here, never off.
	//
	// This runs twice - once for the material, once for the polygon's own
	// surface override - and writing the flag unconditionally meant the second
	// call cleared what the first had set. Any wall carrying a surface
	// override for an unrelated reason silently stopped letting light through.
	if (ov.lightTransparent) material.lightTransmit = 1.0f;
	if (ov.ripples > 0) material.ripples = ov.ripples;
	if (ov.puddles > 0) material.puddles = ov.puddles;
	if (ov.randomTile) material.randomTile = 1.0f;
	if (ov.hasPBR)
	{
		material.metallic = ov.metallic;
		material.roughness = ov.roughness;
		material.reflection = ov.reflection;
		material.ior = ov.ior;
		material.noFresnel = ov.fresnel < 0.5f ? 1.0f : 0.0f;
		material.surfaceSet = 1.0f;
		// A polygon's own override replaces the texture's response whole.
		material.ssActive = 0.0f;
		if (RTXStandardSurfaceActive(ov)) ApplyStandardSurface(ov, material);
	}
	// An override that only sets the surface response must not touch
	// emission: the default scale of 1 would light the whole face.
	if (!ov.hasEmissive) return;
	// Emission 0 with a glow: seen glowing, lights nothing (rain drops, which
	// nothing at night lights enough to show). emissiveScale 0 keeps it out of
	// the light tree; the shader draws the glow.
	if (ov.emissiveScale <= 0 && ov.glow <= 0)
	{
		material.brightSlot = -1;
		material.emissiveScale = 0;
		return;
	}
	if (ov.fullEmissive || material.brightSlot < 0)
	{
		material.brightSlot = whiteSlot;	// whole surface emits
		// ...so what it emits is the texture itself, not the texture times a
		// brightmap that is no longer being sampled. Without this the light
		// tree kept the old average - near zero on any surface whose brightmap
		// was mostly black - and the surface lit nothing while looking lit.
		for (int i = 0; i < 3; i++) material.meanEmission[i] = material.meanBase[i];
	}
	material.emissiveScale = ov.emissiveScale;
	material.glowScale = ov.glow;
	auto clampByte = [](float v) -> uint32_t { return (uint32_t)((std::max)(0.0f, (std::min)(1.0f, v)) * 255.0f); };
	material.emissiveTint = clampByte(ov.tint[0]) | (clampByte(ov.tint[1]) << 8) | (clampByte(ov.tint[2]) << 16) | 0xFF000000u;
}

// A surface's name is the map plus the Build index of the wall or sector it
// belongs to. Those indices are stable for a map, unlike a triangle index
// (which moves with draw order) or a texture name (shared by every wall using
// it) - which is exactly the problem: hundreds of polygons share one texture
// and need different light levels.
FString D3D12Raytracer::SurfaceKeyName(uint32_t surfaceId)
{
	if (surfaceId == RTX_SURF_NONE) return FString();
	extern const char* RTXCurrentMapLabel();
	const char* map = RTXCurrentMapLabel();
	const uint32_t index = surfaceId & RTX_SURF_INDEX;
	FString out;
	if ((surfaceId & RTX_SURF_KIND) == RTX_SURF_WALL)
		out.Format("@%s:w%u.%u", map, index / 8u, index % 8u);
	else
		out.Format("@%s:s%u.%c", map, index / 2u, (index & 1u) ? 'c' : 'f');
	return out;
}

// Turns the key back into something readable in the editor panel.
FString D3D12Raytracer::DescribeSurfaceKey(const char* key)
{
	FString out;
	if (!key || key[0] != '@') return out;
	const char* colon = strchr(key, ':');
	if (!colon) return out;
	if (colon[1] == '#') out.Format("texture %s on this map only", colon + 1);
	else if (colon[1] == 'w') out.Format("wall %s of this map", colon + 2);
	else out.Format("sector %s of this map", colon + 2);
	return out;
}

// The capture path tests millions of triangles a frame, so it must not build a
// key string per draw. Only ids known to carry an override are looked up.
void D3D12Raytracer::RefreshOverriddenSurfaces()
{
	mOverriddenSurfaces.clear();
	mMapTexOverrides.clear();
	if (mOverrides.empty()) return;
	extern const char* RTXCurrentMapLabel();
	FString prefix;
	prefix.Format("@%s:", RTXCurrentMapLabel());
	for (const auto& pair : mOverrides)
	{
		const char* k = pair.first.c_str();
		if (strncmp(k, prefix.GetChars(), prefix.Len()) != 0) continue;
		const char* body = k + prefix.Len();
		unsigned idx = 0, part = 0;
		char kind = 0, plane = 0;
		if (body[0] == '#')
			mMapTexOverrides[body] = pair.first;	// a texture, on this level
		else if (sscanf(body, "w%u.%u", &idx, &part) == 2)
			mOverriddenSurfaces.insert(RTXWallSurface((int)idx, (int)part));
		else if (sscanf(body, "s%u.%c", &idx, &plane) == 2)
			mOverriddenSurfaces.insert(RTXFlatSurface((int)idx, plane == 'c' ? 1 : 0));
		(void)kind;
	}
}

RTXMaterialOverride* D3D12Raytracer::GetOverride(const char* name, bool create)
{
	if (!name || !name[0]) return nullptr;
	std::string key = name;
	// Every edit funnels through here, so this is where "there is unsaved work"
	// is known. Asking with create means the caller is about to write through
	// the pointer, so that counts whether or not the entry had to be made.
	//
	// It used to be marked dirty only on the branch that CREATED an entry, and
	// the lookup that found an existing one returned early past it. So the
	// first edit to a material saved and every adjustment after it did not:
	// tuning one surface's emission over and over wrote nothing, because after
	// the first touch the entry always already existed. Reported as "I'm
	// adjusting emission on the selected object for the 5th time and it's
	// always lost", which is exactly what it did.
	//
	// Not while loading or expanding rules: those create entries too, and a
	// load that read nothing would otherwise mark the set dirty and save the
	// emptiness back over the file.
	if (create) NoteEdit(name);
	auto it = mOverrides.find(key);
	RTXMaterialOverride* ov;
	if (it != mOverrides.end())
	{
		if (!create) return &it->second;
		ov = &it->second;
	}
	else
	{
		if (!create) return nullptr;
		ov = &mOverrides[key];
		if (name[0] == '@') RefreshOverriddenSurfaces();
	}
	if (mLoadingOverrides) return ov;
	TouchOverrides();
	// About to be written: a polygon's groups it does not hold itself are
	// brought up to its texture's, so taking one over starts from what was on
	// screen and only the value moved differs. The renderer ignores them
	// until then, so this changes nothing it draws.
	if (name[0] == '@')
	{
		static const RTXMaterialOverride defaults;
		const char* tex = TextureOfKey(name);
		auto t = tex[0] ? mOverrides.find(tex) : mOverrides.end();
		const RTXMaterialOverride* from = t != mOverrides.end() ? &t->second : nullptr;
		if (!ov->hasPBR) RTXCopySurfaceGroup(*ov, from && from->hasPBR ? *from : defaults);
		if (!ov->hasEmissive) RTXCopyEmissionGroup(*ov, from && from->hasEmissive ? *from : defaults);
	}
	return ov;
}

void D3D12Raytracer::RemoveOverride(const char* name)
{
	if (name) NoteEdit(name);
	if (name) mOverrides.erase(std::string(name));
	if (name && name[0] == '@') RefreshOverriddenSurfaces();
	if (!mLoadingOverrides) TouchOverrides();
}

//---------------------------------------------------------------------------
//
// Undo, and polygons inheriting from their texture.
//
//---------------------------------------------------------------------------

bool RTXSameOverride(const RTXMaterialOverride& a, const RTXMaterialOverride& b)
{
	if (a.hasEmissive != b.hasEmissive || a.fullEmissive != b.fullEmissive || a.hasPBR != b.hasPBR
		|| a.lightTransparent != b.lightTransparent || a.randomTile != b.randomTile || a.fromPattern != b.fromPattern
		|| a.displace != b.displace || a.displaceDetail != b.displaceDetail || a.ripples != b.ripples
		|| a.triplanar != b.triplanar || a.puddles != b.puddles || a.glow != b.glow)
		return false;
	// The table holds every other value, emission and its colour included.
	for (int i = 0; i < kRTXStandardSurfaceCount; i++)
	{
		const auto& par = kRTXStandardSurface[i];
		const float* x = RTXSSValue(a, par);
		const float* y = RTXSSValue(b, par);
		for (int c = 0; c < par.comps; c++) if (x[c] != y[c]) return false;
	}
	return true;
}

void RTXCopySurfaceGroup(RTXMaterialOverride& dst, const RTXMaterialOverride& src)
{
	for (int i = 0; i < kRTXStandardSurfaceCount; i++)
	{
		const auto& par = kRTXStandardSurface[i];
		if (par.kind == RTXSSParam::Emission) continue;
		memcpy(RTXSSValue(dst, par), RTXSSValue(src, par), sizeof(float) * par.comps);
	}
}

void RTXCopyEmissionGroup(RTXMaterialOverride& dst, const RTXMaterialOverride& src)
{
	dst.emissiveScale = src.emissiveScale;
	for (int c = 0; c < 3; c++) dst.tint[c] = src.tint[c];
	dst.fullEmissive = src.fullEmissive;
	dst.glow = src.glow;
}

void D3D12Raytracer::NoteEdit(const char* key)
{
	if (mLoadingOverrides || mUndoSuspended || !key || !key[0]) return;
	if (!mGestureKeys.insert(key).second) return;
	auto snap = Snapshot({ key });
	mGestureBefore.push_back(snap[0]);
}

RTXOverrideSnapshot D3D12Raytracer::Snapshot(const std::vector<std::string>& keys) const
{
	RTXOverrideSnapshot out;
	for (const auto& k : keys)
	{
		RTXOverrideState s;
		s.key = k;
		auto it = mOverrides.find(k);
		if ((s.had = it != mOverrides.end())) s.ov = it->second;
		out.push_back(s);
	}
	return out;
}

void D3D12Raytracer::Restore(const RTXOverrideSnapshot& snap)
{
	bool surfaces = false;
	for (const auto& s : snap)
	{
		if (s.had) mOverrides[s.key] = s.ov;
		else mOverrides.erase(s.key);
		surfaces |= s.key[0] == '@';
	}
	if (surfaces) RefreshOverriddenSurfaces();
	TouchOverrides();
}

// What a step changed, for the Undo button: "specular_roughness 0.6 -> 0.4 on @E1L1:w99.2".
static FString DescribeStep(const RTXOverrideSnapshot& before, const RTXOverrideSnapshot& after)
{
	static const RTXMaterialOverride none;
	FString what;
	int changed = 0;
	const char* firstKey = "";
	for (size_t i = 0; i < before.size(); i++)
	{
		const auto& b = before[i];
		const auto& a = after[i];
		if (b.had == a.had && (!b.had || RTXSameOverride(b.ov, a.ov))) continue;
		if (changed++ == 0) firstKey = b.key.c_str();
		if (what.IsNotEmpty()) continue;
		if (b.had && !a.had) { what = "cleared"; continue; }
		const RTXMaterialOverride& x = b.had ? b.ov : none;
		const RTXMaterialOverride& y = a.ov;
		for (int p = 0; p < kRTXStandardSurfaceCount && what.IsEmpty(); p++)
		{
			const auto& par = kRTXStandardSurface[p];
			const float* u = RTXSSValue(x, par);
			const float* v = RTXSSValue(y, par);
			if (memcmp(u, v, sizeof(float) * par.comps) == 0) continue;
			if (par.comps == 1) what.Format("%s %.3g -> %.3g", par.key, u[0], v[0]);
			else what.Format("%s", par.key);
		}
		if (what.IsEmpty())
			what = x.hasEmissive != y.hasEmissive || x.fullEmissive != y.fullEmissive || x.glow != y.glow ? "emission"
				: x.hasPBR != y.hasPBR ? "surface" : "relief / rain / tiling";
	}
	if (changed == 0) return FString();
	FString out = what;
	if (changed == 1) out.AppendFormat(" on %s", firstKey);
	else out.AppendFormat(" on %d materials", changed);
	return out;
}

void D3D12Raytracer::EndEditGesture()
{
	if (mGestureKeys.empty()) { mGestureLabel = ""; return; }
	std::vector<std::string> keys;
	for (const auto& b : mGestureBefore) keys.push_back(b.key);
	RTXUndoStep step;
	step.before = std::move(mGestureBefore);
	step.after = Snapshot(keys);
	mGestureBefore.clear();
	mGestureKeys.clear();
	FString described = DescribeStep(step.before, step.after);
	if (described.IsEmpty()) { mGestureLabel = ""; return; }	// touched, but nothing changed
	if (mGestureLabel.IsNotEmpty())
	{
		int n = 0;
		for (size_t i = 0; i < keys.size(); i++)
			n += !(step.before[i].had == step.after[i].had && (!step.before[i].had || RTXSameOverride(step.before[i].ov, step.after[i].ov)));
		step.label = mGestureLabel;
		if (n == 1) step.label.AppendFormat(" on %s", keys[0].c_str());
		else step.label.AppendFormat(" on %d materials", n);
	}
	else step.label = described;
	mGestureLabel = "";
	mUndo.resize(mUndoPos);			// a new step drops what was undone
	mUndo.push_back(std::move(step));
	if (mUndo.size() > 200) mUndo.erase(mUndo.begin());
	mUndoPos = mUndo.size();
}

bool D3D12Raytracer::Undo()
{
	EndEditGesture();
	if (mUndoPos == 0) return false;
	Restore(mUndo[--mUndoPos].before);
	Printf("RTX edit: undid %s\n", mUndo[mUndoPos].label.GetChars());
	return true;
}

bool D3D12Raytracer::Redo()
{
	EndEditGesture();
	if (mUndoPos >= mUndo.size()) return false;
	Restore(mUndo[mUndoPos++].after);
	Printf("RTX edit: redid %s\n", mUndo[mUndoPos - 1].label.GetChars());
	return true;
}

void D3D12Raytracer::GoToStep(int done)
{
	while ((int)mUndoPos > done && Undo()) {}
	while ((int)mUndoPos < done && Redo()) {}
}

const char* D3D12Raytracer::TextureOfKey(const char* key) const
{
	if (!key || key[0] != '@') return key ? key : "";
	auto it = mOverriddenSurfaceTex.find(key);
	if (it != mOverriddenSurfaceTex.end()) return it->second.c_str();
	return TextureOfSurface(key);
}

int D3D12Raytracer::SurfacesUsingTexture(const char* tex) const
{
	auto it = mTexSurfaces.find(tex ? tex : "");
	return it == mTexSurfaces.end() ? 0 : (int)it->second.size();
}

std::vector<std::string> D3D12Raytracer::OwnSurfacesOf(const char* tex) const
{
	std::vector<std::string> out;
	for (const auto& kv : mOverriddenSurfaceTex)
		if (kv.second == tex && mOverrides.count(kv.first)) out.push_back(kv.first);
	std::sort(out.begin(), out.end());
	return out;
}

int D3D12Raytracer::SlimSurfaceOverrides()
{
	static const RTXMaterialOverride defaults;
	int changed = 0;
	std::vector<std::string> empty;
	for (auto& kv : mOverrides)
	{
		if (kv.first[0] != '@') continue;
		auto t = mOverriddenSurfaceTex.find(kv.first);
		if (t == mOverriddenSurfaceTex.end()) continue;		// another level's, or not captured
		auto texIt = mOverrides.find(t->second);
		const RTXMaterialOverride* tex = texIt != mOverrides.end() ? &texIt->second : nullptr;
		RTXMaterialOverride& ov = kv.second;
		const RTXMaterialOverride before = ov;
		// A group is dropped when it is exactly what the texture gives: the
		// texture's own group if it sets one, the defaults if it does not.
		RTXMaterialOverride probe = ov;
		if (ov.hasPBR)
		{
			RTXCopySurfaceGroup(probe, tex && tex->hasPBR ? *tex : defaults);
			if (RTXSameOverride(probe, ov)) ov.hasPBR = false;
		}
		probe = ov;
		if (ov.hasEmissive && tex && tex->hasEmissive)
		{
			RTXCopyEmissionGroup(probe, *tex);
			if (RTXSameOverride(probe, ov)) ov.hasEmissive = false;
		}
		// relief and the rest are per value: 0 already means "the texture's"
		if (tex)
		{
			if (ov.displace == tex->displace) ov.displace = 0;
			if (ov.displaceDetail == tex->displaceDetail) ov.displaceDetail = 0;
			if (ov.ripples == tex->ripples) ov.ripples = 0;
			if (ov.puddles == tex->puddles) ov.puddles = 0;
			if (ov.triplanar == tex->triplanar) ov.triplanar = 0;
			if (ov.randomTile == tex->randomTile) ov.randomTile = false;
			if (ov.lightTransparent == tex->lightTransparent) ov.lightTransparent = false;
		}
		if (!RTXSameOverride(before, ov)) changed++;
		if (!ov.hasPBR && !ov.hasEmissive && ov.displace <= 0 && ov.ripples <= 0 && ov.puddles <= 0
			&& ov.triplanar <= 0 && !ov.randomTile && !ov.lightTransparent)
			empty.push_back(kv.first);
	}
	for (const auto& k : empty) mOverrides.erase(k);
	if (changed)
	{
		RefreshOverriddenSurfaces();
		TouchOverrides();
	}
	return changed;
}

static D3D12Raytracer* ActiveRT();

CCMD(rtx_undo)
{
	auto rt = ActiveRT();
	if (rt && !rt->Undo()) Printf("RTX edit: nothing to undo\n");
}

CCMD(rtx_redo)
{
	auto rt = ActiveRT();
	if (rt && !rt->Redo()) Printf("RTX edit: nothing to redo\n");
}

//---------------------------------------------------------------------------
//
// Marks the overrides as having unsaved changes, and writes them out shortly
// after the last one.
//
// Saving used to be entirely manual - F5, a button, or rtx_save - with no save
// on level change or exit, so an evening of marking lights was lost to a
// crash. Nothing about "I marked these panels" suggests they then have to be
// filed by hand. The delay is so that dragging a slider writes once at the end
// rather than on every frame of the drag.
//
//---------------------------------------------------------------------------

void D3D12Raytracer::TouchOverrides()
{
	mOverridesDirty = true;
	mOverridesTouched = I_msTime();
}

void D3D12Raytracer::FlushOverrides(bool force)
{
	if (!mOverridesDirty) return;
	if (!force && I_msTime() - mOverridesTouched < 2000) return;
	SaveOverrides();
	mOverridesDirty = false;
}

// Reports the live override set to the external editor. Written as the same
// commands the editor sends back, so there is one vocabulary between them and
// no second file format to keep in step.
int D3D12Raytracer::WhiteSlotForEditor() const
{
	return mDevice ? mDevice->GetWhiteSrvSlot() : -1;
}

unsigned D3D12Raytracer::DumpOverrides(FILE* f) const
{
	for (const auto& pair : mOverrides)
	{
		const auto& ov = pair.second;
		if (ov.hasEmissive)
		fprintf(f, "rtx_setmat \"%s\" %g %g %g %g %d\n", pair.first.c_str(),
			ov.emissiveScale, ov.tint[0], ov.tint[1], ov.tint[2], ov.fullEmissive ? 1 : 0);
		if (ov.hasPBR)
			fprintf(f, "rtx_setsurface \"%s\" %g %g\n", pair.first.c_str(), ov.metallic, ov.roughness);
		// All of it, not only the layered part: reflection, IOR and Fresnel
		// live in the table too, and a reader of this saw none of them.
		if (ov.hasPBR)
			fprintf(f, "rtx_setss \"%s\" %s\n", pair.first.c_str(), RTXFormatStandardSurface(ov).GetChars());
		if (ov.lightTransparent)
			fprintf(f, "rtx_lightpass \"%s\" 1\n", pair.first.c_str());
	}
	return (unsigned)mOverrides.size();
}

// Expands the authoring rules into concrete per-material overrides.
//
// Done here, once, rather than in the renderer: matching a string per draw
// would cost the hot path dearly, and a rule evaluated at render time would
// mean the set of lights could change without anyone editing anything.
void D3D12Raytracer::ExpandPatterns()
{
	if (mPatterns.empty()) return;
	OverrideLoadGuard guard(this);
	extern void RTXForEachTileName(void* ctx, void (*fn)(void*, int, const char*));

	struct Ctx { D3D12Raytracer* self; };
	Ctx ctx{ this };
	RTXForEachTileName(&ctx, [](void* c, int tile, const char* name)
	{
		auto* self = ((Ctx*)c)->self;
		for (const auto& pat : self->mPatterns)
		{
			if (pat.glob.IsEmpty()) continue;
			if (!CheckWildcards(pat.glob.GetChars(), name)) continue;
			FString key;
			key.Format("#%05d", tile);
			// An explicit edit wins over a pattern.
			auto* existing = self->GetOverride(key.GetChars(), false);
			if (existing && !existing->fromPattern) continue;
			auto* ov = self->GetOverride(key.GetChars(), true);
			if (!ov) continue;
			ov->fromPattern = true;
			if (pat.setsEmissive)
			{
				ov->emissiveScale = pat.values.emissiveScale;
				ov->tint[0] = pat.values.tint[0];
				ov->tint[1] = pat.values.tint[1];
				ov->tint[2] = pat.values.tint[2];
				ov->fullEmissive = pat.values.fullEmissive;
				ov->hasEmissive = true;
			}
			if (pat.setsSurface)
			{
				ov->metallic = pat.values.metallic;
				ov->roughness = pat.values.roughness;
				ov->reflection = 1.0f;		// patterns predate the setting and always reflected
				ov->hasPBR = true;
			}
		}
	});
	RefreshOverriddenSurfaces();

	// Classes as well as names. An effect animates through frames that have no
	// name of their own - DukeFire is drawn with fourteen tiles and only one of
	// them is called FIRE - so matching names alone authors one frame in
	// fourteen, and the light flickers as the animation plays. The class is the
	// only thing that relates the frames.
	extern void RTXForEachClassMaterial(void*, void (*)(void*, const char*, const char*));
	RTXForEachClassMaterial(&ctx, [](void* c, const char* cls, const char* material)
	{
		auto* self = ((Ctx*)c)->self;
		for (const auto& pat : self->mPatterns)
		{
			if (pat.glob.IsEmpty()) continue;
			if (!CheckWildcards(pat.glob.GetChars(), cls)) continue;
			auto* existing = self->GetOverride(material, false);
			if (existing && !existing->fromPattern) continue;
			auto* ov = self->GetOverride(material, true);
			if (!ov) continue;
			ov->fromPattern = true;
			if (pat.setsEmissive)
			{
				ov->emissiveScale = pat.values.emissiveScale;
				ov->tint[0] = pat.values.tint[0];
				ov->tint[1] = pat.values.tint[1];
				ov->tint[2] = pat.values.tint[2];
				ov->fullEmissive = pat.values.fullEmissive;
				ov->hasEmissive = true;
			}
			if (pat.setsSurface)
			{
				ov->metallic = pat.values.metallic;
				ov->roughness = pat.values.roughness;
				ov->reflection = 1.0f;		// patterns predate the setting and always reflected
				ov->hasPBR = true;
			}
		}
	});
	RefreshOverriddenSurfaces();
}

void D3D12Raytracer::DumpEmitters()
{
	if (!mDumpEmittersPending) return;
	mDumpEmittersPending = false;
	FString dir = progdir + "rtx";
	CreatePath(dir.GetChars());
	FString path = dir + "/emitters.txt";
	FILE* f = fopen(path.GetChars(), "wb");
	if (!f) { Printf("rtx_dumpemitters: cannot write the file\n"); return; }

	fprintf(f, "# %u emissive triangles, %u light nodes\n",
		(unsigned)mEmissiveTris.size(), (unsigned)mLightNodes.size());
	for (uint32_t tri : mEmissiveTris)
	{
		const uint32_t packed = mTriMatsMap ? ((const uint32_t*)mTriMatsMap)[tri] : 0;
		const uint32_t mi = packed & RT_TRIMAT_INDEX;
		const char* name = mi < mMaterialNames.size() ? mMaterialNames[mi].GetChars() : "?";
		const uint32_t surf = tri < mTriSurface.size() ? mTriSurface[tri] : RTX_SURF_NONE;
		FString key = surf != RTX_SURF_NONE ? SurfaceKeyName(surf) : FString("-");
		// Centroid, so a surface is recognisable between two dumps - triangle
		// indices are rebuilt every frame and mean nothing across them.
		double c[3] = { 0, 0, 0 };
		if (mPositionsMap)
		{
			const float* p = (const float*)mPositionsMap + (size_t)tri * 9;
			for (int v = 0; v < 3; v++)
				for (int a = 0; a < 3; a++) c[a] += p[v * 3 + a] / 3.0;
		}
		float scale = 0, mean[3] = { 0, 0, 0 };
		if (mi < mMaterials.size())
		{
			scale = mMaterials[mi].emissiveScale;
			for (int a = 0; a < 3; a++) mean[a] = mMaterials[mi].meanEmission[a];
		}
		fprintf(f, "%-28s %-18s at %9.1f %9.1f %9.1f  scale %-10.4f mean %.3f %.3f %.3f%s\n",
			name, key.GetChars(), c[0], c[1], c[2], scale, mean[0], mean[1], mean[2],
			(packed & RT_TRIMAT_SPRITE) ? "  SPRITE" : "");
	}
	fclose(f);
	Printf("rtx_dumpemitters: %u emitters -> rtx/emitters.txt\n", (unsigned)mEmissiveTris.size());
}

void D3D12Raytracer::SaveOverrides()
{
	mOverridesDirty = false;
	FString dir = progdir + "rtx";
	CreatePath(dir.GetChars());
	FString path = dir + "/materials.txt";
	// Keep the previous file. A save writes whatever is in memory, so a load
	// that silently read nothing - as happened - turns the next save into a
	// deletion. One copy is enough to get the work back.
	{
		unsigned existing = 0;
		if (FILE* old = fopen(path.GetChars(), "rb"))
		{
			FString backup = dir + "/materials.bak";
			FILE* bak = fopen(backup.GetChars(), "wb");
			char buf[4096];
			size_t got;
			while ((got = fread(buf, 1, sizeof buf, old)) > 0)
			{
				for (size_t k = 0; k < got; k++) if (buf[k] == 10) existing++;
				if (bak) fwrite(buf, 1, got, bak);
			}
			if (bak) fclose(bak);
			fclose(old);
		}
		const unsigned writing = (unsigned)(mOverrides.size() + mPatterns.size());
		if (existing > writing + 4)
			Printf(TEXTCOLOR_ORANGE "RTX edit: saving %u entries over a file that had %u lines - "
				"the previous one is in rtx/materials.bak\n", writing, existing);
	}
	FILE* f = fopen(path.GetChars(), "w");
	if (!f)
	{
		Printf("RTX edit: cannot write %s\n", path.GetChars());
		return;
	}
	fprintf(f, "// Raze RTX material overrides\n");
	fprintf(f, "//   emissive \"<texture>\" <scale> <r> <g> <b> <full>\n");
	fprintf(f, "//   surface  \"<texture>\" <metallic> <roughness> [<reflection> <ior>]   (0 rough = mirror; read, no longer written)\n");
	fprintf(f, "//   standard_surface \"<texture>\" key=value ...   (Autodesk Standard Surface inputs that differ from\n");
	fprintf(f, "//            the defaults; a colour is r,g,b. Defaults are this renderer's: base 1, base_color 1,\n");
	fprintf(f, "//            specular 0, specular_roughness 1. Emission stays on the emissive line)\n");
	fprintf(f, "//   displace \"<texture>\" <world units> [<detail: units per triangle edge, 0 = global>]\n");
	fprintf(f, "//   glow     \"<texture>\" <scale>   (how bright it looks; emissive = the light it throws)\n");
	// Rules first, so a reader sees what was intended before the entries they
	// generated. They are kept so they can be edited later; the expansion is
	// what the renderer actually uses.
	fprintf(f, "//   pattern  \"<glob>\" <emissive> <r> <g> <b> <full> <metallic> <roughness> <sets>\n");
	for (const auto& p : mPatterns)
	{
		fprintf(f, "pattern \"%s\" %g %g %g %g %d %g %g %d\n", p.glob.GetChars(),
			p.values.emissiveScale, p.values.tint[0], p.values.tint[1], p.values.tint[2],
			p.values.fullEmissive ? 1 : 0, p.values.metallic, p.values.roughness,
			(p.setsEmissive ? 1 : 0) | (p.setsSurface ? 2 : 0));
	}
	for (const auto& pair : mOverrides)
	{
		const auto& ov = pair.second;
		// Only what a person set. Pattern-derived entries are rebuilt on load,
		// and writing them made them look explicit next time round - which is
		// how an explicit value that disagreed with a pattern got buried.
		if (ov.fromPattern) continue;
		if (ov.hasEmissive)
		fprintf(f, "emissive \"%s\" %g %g %g %g %d\n", pair.first.c_str(),
			ov.emissiveScale, ov.tint[0], ov.tint[1], ov.tint[2], ov.fullEmissive ? 1 : 0);
		if (ov.hasPBR)
			fprintf(f, "standard_surface \"%s\" %s\n", pair.first.c_str(), RTXFormatStandardSurface(ov).GetChars());
		if (ov.lightTransparent)
			fprintf(f, "lightpass \"%s\" 1\n", pair.first.c_str());
		if (ov.displace > 0)
			fprintf(f, "displace \"%s\" %g %g\n", pair.first.c_str(), ov.displace, ov.displaceDetail);
		if (ov.glow > 0)
			fprintf(f, "glow \"%s\" %g\n", pair.first.c_str(), ov.glow);
		if (ov.ripples > 0)
			fprintf(f, "ripples \"%s\" %g\n", pair.first.c_str(), ov.ripples);
		if (ov.triplanar > 0)
			fprintf(f, "triplanar \"%s\" %g\n", pair.first.c_str(), ov.triplanar);
		if (ov.puddles > 0)
			fprintf(f, "puddles \"%s\" %g\n", pair.first.c_str(), ov.puddles);
		if (ov.randomTile)
			fprintf(f, "randomtile \"%s\" 1\n", pair.first.c_str());
	}
	fclose(f);
	// Persist what has been learned about classes alongside the edits.
	extern void RTXSaveClassMaterials();
	RTXSaveClassMaterials();
	Printf("RTX edit: saved %u overrides to %s\n", (unsigned)mOverrides.size(), path.GetChars());
}

void D3D12Raytracer::LoadOverrides()
{
	OverrideLoadGuard guard(this);
	FString path = progdir + "rtx/materials.txt";
	FILE* f = fopen(path.GetChars(), "r");
	if (!f) return;
	mOverrides.clear();
	mPatterns.clear();
	char line[4096];
	unsigned lines = 0;
	while (fgets(line, sizeof line, f))
	{
		lines++;
		char name[256];
		RTXMaterialOverride ov;
		int full = 0;
		float metallic, roughness;
		if (sscanf(line, "emissive \"%255[^\"]\" %f %f %f %f %d", name,
			&ov.emissiveScale, &ov.tint[0], &ov.tint[1], &ov.tint[2], &full) == 6)
		{
			// Edited in place: replacing the entry dropped whatever an earlier
			// line had set (it carried fields across by hand, missed reflection
			// and ior, and would have missed every Standard Surface value).
			auto& entry = mOverrides[name];
			entry.hasEmissive = true;
			entry.fullEmissive = full != 0;
			entry.emissiveScale = ov.emissiveScale;
			for (int c = 0; c < 3; c++) entry.tint[c] = ov.tint[c];
		}
		else if (sscanf(line, "randomtile \"%255[^\"]\" %f", name, &metallic) == 2)
		{
			mOverrides[name].randomTile = metallic > 0;
		}
		else if (sscanf(line, "puddles \"%255[^\"]\" %f", name, &metallic) == 2)
		{
			mOverrides[name].puddles = metallic;
		}
		else if (sscanf(line, "triplanar \"%255[^\"]\" %f", name, &metallic) == 2)
		{
			mOverrides[name].triplanar = metallic;
		}
		else if (sscanf(line, "ripples \"%255[^\"]\" %f", name, &metallic) == 2)
		{
			mOverrides[name].ripples = metallic;
		}
		else if (sscanf(line, "glow \"%255[^\"]\" %f", name, &metallic) == 2)
		{
			mOverrides[name].glow = metallic;
		}
		else if (float detail = 0.0f; sscanf(line, "displace \"%255[^\"]\" %f %f", name, &metallic, &detail) >= 2)
		{
			mOverrides[name].displace = metallic;
			mOverrides[name].displaceDetail = detail;
		}
		else if (sscanf(line, "lightpass \"%255[^\"]\" %d", name, &full) == 2)
		{
			mOverrides[name].lightTransparent = full != 0;
		}
		else if (sscanf(line, "standard_surface \"%255[^\"]\"", name) == 1)
		{
			auto& entry = mOverrides[name];
			entry.hasPBR = true;		// even with no values: the line says it was authored
			const char* q = strchr(line, '"');
			q = q ? strchr(q + 1, '"') : nullptr;
			if (q) RTXParseStandardSurface(entry, q + 1);
		}
		else if (float reflection = 1.0f, ior = 1.5f;
			sscanf(line, "surface \"%255[^\"]\" %f %f %f %f", name, &metallic, &roughness, &reflection, &ior) >= 3)
		{
			auto& entry = mOverrides[name];		// default-constructs if new
			entry.metallic = metallic;
			entry.roughness = roughness;
			entry.reflection = reflection;		// older files have neither: 1 and 1.5 are what they meant
			entry.ior = ior;
			entry.hasPBR = true;
		}
		else
		{
			RTXMaterialPattern pat;
			int sets = 0;
			if (sscanf(line, "pattern \"%255[^\"]\" %f %f %f %f %d %f %f %d", name,
				&pat.values.emissiveScale, &pat.values.tint[0], &pat.values.tint[1],
				&pat.values.tint[2], &full, &pat.values.metallic, &pat.values.roughness,
				&sets) == 9)
			{
				pat.glob = name;
				pat.values.fullEmissive = full != 0;
				pat.setsEmissive = (sets & 1) != 0;
				pat.setsSurface = (sets & 2) != 0;
				pat.values.hasEmissive = pat.setsEmissive;
				pat.values.hasPBR = pat.setsSurface;
				mPatterns.push_back(pat);
			}
		}
	}
	if (mOverrides.empty() && mPatterns.empty() && lines > 3)
	{
		Printf(TEXTCOLOR_RED "RTX edit: rtx/materials.txt has %u lines but none could be read.\n"
			TEXTCOLOR_RED "Do not save over it - the edits are still in the file.\n", lines);
	}
	fclose(f);
	Printf("RTX edit: loaded %u material overrides, %u patterns\n",
		(unsigned)mOverrides.size(), (unsigned)mPatterns.size());
	// Rules are applied over whatever was read, so a pattern wins where it
	// overlaps entries it generated on a previous save.
	ExpandPatterns();
	RefreshOverriddenSurfaces();
}

void D3D12Raytracer::DrawEditorOverlay()
{
	// superseded by the ImGui panel (d3d12_editor.cpp)
}

static D3D12Raytracer* ActiveRT()
{
	auto device = D3D12RenderDevice::Instance();
	auto rt = device ? device->GetRaytracer() : nullptr;
	return (rt && rt->Available()) ? rt : nullptr;
}

FString RTXCanonicalMaterialName(const char* name);

// Queried by the sprite code: a texture tagged as a light keeps its model.
// By the animation's base name, as the tags are: the atomic health cycles
// #00100..#00103 and only #00100 is tagged, so it was a model one frame in
// four and its sprite the rest - every atomic health in the level lit up
// together, the light tree swung with it, and the whole picture flickered.
bool RTXTextureEmits(FTextureID id)
{
	auto rt = ActiveRT();
	auto tex = rt ? TexMan.GetGameTexture(id) : nullptr;
	if (!tex) return false;
	// Asked for every model sprite every frame, and the name lookup builds
	// strings: remembered per texture for the frame (edits apply next frame).
	// Kept until the overrides or material settings change (MaterialEpoch).
	static std::vector<int8_t> known;		// -1 unknown, 0 no, 1 yes
	static uint64_t knownEpoch = 0;
	if (knownEpoch != rt->MaterialEpoch()) { known.clear(); knownEpoch = rt->MaterialEpoch(); }
	const int idx = id.GetIndex();
	if (idx < 0) return false;
	if ((size_t)idx >= known.size()) known.resize(idx + 1024, -1);
	if (known[idx] >= 0) return known[idx] != 0;
	const auto& ov = rt->Overrides();
	auto it = ov.find(RTXCanonicalMaterialName(tex->GetName().GetChars()).GetChars());
	known[idx] = it != ov.end() && it->second.hasEmissive && it->second.emissiveScale > 0;
	return known[idx] != 0;
}

// Queried by HWDrawInfo::CreateScene: while the path tracer captures the
// scene, the draw lists must contain the full map, not the culled view.
bool RTXWantsGlobalGeometry()
{
	auto device = D3D12RenderDevice::Instance();
	return device && device->RTActive();
}

CCMD(rtx_edit)
{
	d3d12_rt_editor = !d3d12_rt_editor;
	Printf("RTX edit mode %s\n", d3d12_rt_editor ? "ON" : "off");
}

CCMD(rtx_emissive)
{
	auto rt = ActiveRT();
	if (!rt) return;
	if (argv.argc() < 2) { Printf("usage: rtx_emissive <scale>  (0 disables)\n"); return; }
	if (rt->PickedMaterialName().IsEmpty()) { Printf("nothing picked\n"); return; }
	auto ov = rt->GetOverride(rt->PickedMaterialName().GetChars(), true);
	ov->emissiveScale = (float)atof(argv[1]);
	ov->hasEmissive = true;
	Printf("%s emissive = %g\n", rt->PickedMaterialName().GetChars(), ov->emissiveScale);
}

CCMD(rtx_emissive_adj)
{
	auto rt = ActiveRT();
	if (!rt) return;
	if (argv.argc() < 2) { Printf("usage: rtx_emissive_adj <delta>\n"); return; }
	if (rt->PickedMaterialName().IsEmpty()) { Printf("nothing picked\n"); return; }
	auto ov = rt->GetOverride(rt->PickedMaterialName().GetChars(), true);
	ov->emissiveScale = (std::max)(0.0f, ov->emissiveScale + (float)atof(argv[1]));
	ov->hasEmissive = true;
	Printf("%s emissive = %g\n", rt->PickedMaterialName().GetChars(), ov->emissiveScale);
}

CCMD(rtx_tint)
{
	auto rt = ActiveRT();
	if (!rt) return;
	if (argv.argc() < 4) { Printf("usage: rtx_tint <r> <g> <b>\n"); return; }
	if (rt->PickedMaterialName().IsEmpty()) { Printf("nothing picked\n"); return; }
	auto ov = rt->GetOverride(rt->PickedMaterialName().GetChars(), true);
	ov->tint[0] = (float)atof(argv[1]);
	ov->tint[1] = (float)atof(argv[2]);
	ov->tint[2] = (float)atof(argv[3]);
}

CCMD(rtx_full)
{
	auto rt = ActiveRT();
	if (!rt) return;
	if (rt->PickedMaterialName().IsEmpty()) { Printf("nothing picked\n"); return; }
	auto ov = rt->GetOverride(rt->PickedMaterialName().GetChars(), true);
	ov->fullEmissive = !ov->fullEmissive;
	Printf("%s full emissive %s\n", rt->PickedMaterialName().GetChars(), ov->fullEmissive ? "ON" : "off");
}

CCMD(rtx_clear)
{
	auto rt = ActiveRT();
	if (!rt) return;
	// A name may be given, and it may be a glob. An animated effect is dozens
	// of materials - clearing them one at a time by pointing at each frame is
	// not a thing anyone can do, and while any of them carries an explicit
	// override the pattern that should govern them is ignored.
	if (argv.argc() > 1)
	{
		unsigned n = 0;
		std::vector<FString> doomed;
		for (const auto& pair : rt->Overrides())
			if (CheckWildcards(argv[1], pair.first.c_str())) doomed.push_back(pair.first.c_str());
		for (const auto& k : doomed) { rt->RemoveOverride(k.GetChars()); n++; }
		rt->ExpandPatterns();		// hand them back to whatever rule covers them
		Printf("rtx_clear: removed %u override(s) matching %s\n", n, argv[1]);
		return;
	}
	if (rt->PickedMaterialName().IsEmpty()) { Printf("nothing picked\n"); return; }
	rt->RemoveOverride(rt->PickedMaterialName().GetChars());
	Printf("%s override removed\n", rt->PickedMaterialName().GetChars());
}

// Marks a material as letting light through - windows, grates, railings.
// With no value it toggles, so it can be bound to a key.
// Sets the point that "what lights this point" measures, in world space.
// With no arguments it takes wherever the crosshair is pointing.
CCMD(rtx_probeat)
{
	auto dev = D3D12RenderDevice::Instance();
	auto rt = dev ? dev->GetRaytracer() : nullptr;
	if (!rt) return;
	if (argv.argc() >= 4)
	{
		const float nx = argv.argc() > 6 ? (float)atof(argv[4]) : 0.0f;
		const float ny = argv.argc() > 6 ? (float)atof(argv[5]) : 1.0f;
		const float nz = argv.argc() > 6 ? (float)atof(argv[6]) : 0.0f;
		rt->SetProbeAnchor((float)atof(argv[1]), (float)atof(argv[2]), (float)atof(argv[3]), nx, ny, nz);
	}
	else if (rt->HoverHasPoint())
	{
		const float* p = rt->HoverPos();
		const float* n = rt->HoverNormal();
		rt->SetProbeAnchor(p[0], p[1], p[2], n[0], n[1], n[2]);
	}
	else
	{
		Printf("rtx_probeat [x y z [nx ny nz]]: nothing under the crosshair\n");
		return;
	}
	const float* p = rt->ProbeAnchorPos();
	Printf("rtx_probeat: measuring %.2f %.2f %.2f\n", p[0], p[1], p[2]);
}

// rtx_setdisplace "<texture or @surface>" <world units>: real relief on a
// texture, made from its own brightness. 0 makes it flat again.
// rtx_setglow "<texture or @surface>" <scale>: how bright it looks, apart from
// the light it throws (rtx_setmat). 0 = the same as its emissive scale.
CCMD(rtx_setglow)
{
	auto dev = D3D12RenderDevice::Instance();
	auto rt = dev ? dev->GetRaytracer() : nullptr;
	if (!rt) return;
	if (argv.argc() < 3)
	{
		Printf("rtx_setglow <material> <scale>: how bright it looks; 0 = same as its emissive scale\n");
		return;
	}
	auto ov = rt->GetOverride(argv[1], true);
	ov->glow = (std::max)(0.0f, (float)atof(argv[2]));
	Printf("rtx_setglow: %s %.4f\n", argv[1], ov->glow);
}

CCMD(rtx_setdisplace)
{
	auto dev = D3D12RenderDevice::Instance();
	auto rt = dev ? dev->GetRaytracer() : nullptr;
	if (!rt) return;
	if (argv.argc() < 3)
	{
		Printf("rtx_setdisplace <material> <world units> [detail]: relief (0 = flat); detail = units per triangle edge (0 = global)\n");
		return;
	}
	auto ov = rt->GetOverride(argv[1], true);
	ov->displace = (std::max)(0.0f, (float)atof(argv[2]));
	if (argv.argc() > 3) ov->displaceDetail = (std::max)(0.0f, (float)atof(argv[3]));
	Printf("rtx_setdisplace: %s %.2f detail %.2f\n", argv[1], ov->displace, ov->displaceDetail);
}

CCMD(rtx_lightpass)
{
	auto dev = D3D12RenderDevice::Instance();
	auto rt = dev ? dev->GetRaytracer() : nullptr;
	if (!rt) return;
	FString target = argv.argc() > 1 ? FString(argv[1]) : rt->PickedMaterialName();
	if (target.IsEmpty())
	{
		Printf("rtx_lightpass [material] [0|1]: point at a surface, or name one\n");
		return;
	}
	auto ov = rt->GetOverride(target.GetChars(), true);
	if (argv.argc() > 2) ov->lightTransparent = atoi(argv[2]) != 0;
	else ov->lightTransparent = !ov->lightTransparent;
	Printf("rtx_lightpass: %s %s light through\n", target.GetChars(),
		ov->lightTransparent ? "lets" : "blocks");
}

//==========================================================================
//
// rtx_dumpemitters - every emitter currently in the acceleration structure.
//
// Written because an emitter was measurably entering and leaving the scene
// with the player's position: 179 emissive triangles standing outside a room,
// 181 standing inside it, reproducibly three times out of three. Nothing said
// WHICH two, and no reasoning about light sampling matters when the light is
// not in the structure being sampled.
//
//==========================================================================

CCMD(rtx_dumpemitters)
{
	// Requests; the file is written from inside the frame.
	//
	// A console command runs between frames, and the emitter list is
	// cleared at BeginFrame and refilled during capture - so dumping from
	// here reported zero emitters while the light tree plainly held 337.
	auto rt = ActiveRT();
	if (rt) rt->RequestEmitterDump();
}

CCMD(rtx_save)
{
	auto rt = ActiveRT();
	if (rt) rt->SaveOverrides();
}

CCMD(rtx_load)
{
	auto rt = ActiveRT();
	if (rt) rt->LoadOverrides();
}

CCMD(d3d12_rt_info)
{
	auto device = D3D12RenderDevice::Instance();
	auto rt = device ? device->GetRaytracer() : nullptr;
	if (!rt || !rt->Available())
	{
		Printf("path tracer not active\n");
		return;
	}
	rt->PrintStats();
}

void D3D12Raytracer::PrintStats()
{
	Printf("RT frame: %u triangles, %u materials, %u emissive tris, %u light-tree nodes, sky tex %d\n",
		mNumTriangles, (unsigned)mMaterials.size(), (unsigned)mEmissiveTris.size(), (unsigned)mLightNodes.size(), mSkyTexSlot);
}

bool D3D12Raytracer::DispatchAndComposite()
{
	if (!mAvailable || !mHasViewpoint || mNumTriangles == 0) return false;

	// The sky belongs to the level, so it is looked at again when the level
	// changes; once that is settled this returns at once.
	TryLoadSkyHDRI();

	auto list = mDevice->GetCommandList();

	// GPU time per stage, from timestamps. Every frame ends with the CPU
	// waiting for the GPU, so last frame's are complete by now.
	if (!mTimerHeap)
	{
		D3D12_QUERY_HEAP_DESC qd = {};
		qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		qd.Count = 5;
		D3D12_HEAP_PROPERTIES heap = {};
		heap.Type = D3D12_HEAP_TYPE_READBACK;
		D3D12_RESOURCE_DESC desc = {};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = 5 * sizeof(uint64_t);
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		void* map = nullptr;
		if (SUCCEEDED(mDevice->GetDevice()->CreateQueryHeap(&qd, IID_PPV_ARGS(&mTimerHeap)))
			&& SUCCEEDED(mDevice->GetDevice()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&mTimerReadback)))
			&& SUCCEEDED(mTimerReadback->Map(0, nullptr, &map)))
			mTimerMap = (const uint64_t*)map;
		else
			mTimerHeap.Reset();
	}
	UINT64 timerFreq = 0;
	if (mTimerPending && mTimerMap && SUCCEEDED(mDevice->GetQueue()->GetTimestampFrequency(&timerFreq)) && timerFreq)
	{
		for (int i = 0; i < 4; i++)
		{
			const float ms = (float)((double)(mTimerMap[i + 1] - mTimerMap[i]) * 1000.0 / (double)timerFreq);
			mGpuStageMs[i] = mGpuStageMs[i] > 0 ? mGpuStageMs[i] * 0.9f + ms * 0.1f : ms;
		}
	}
	mTimerPending = false;
	{
		const double now = I_msTimeF();
		if (mLastDispatchMs > 0)
		{
			const float ms = (float)(now - mLastDispatchMs);
			mFrameMs = mFrameMs > 0 ? mFrameMs * 0.9f + ms * 0.1f : ms;
		}
		mLastDispatchMs = now;
	}
	auto cpuStage = [&](int i)
	{
		const double now = I_msTimeF();
		if (i == 1)		// ticks to ms by the frame's own ratio
		{
			const uint64_t tsc = __rdtsc();
			mCaptureDrawMs = tsc > mTscMark ? mCaptureDrawTicks * (now - mCpuMark) / double(tsc - mTscMark) : 0.0;
		}
		const float ms = i == 1 ? (float)mCaptureDrawMs : (float)(now - mCpuMark);
		mCpuStageMs[i] = mCpuStageMs[i] > 0 ? mCpuStageMs[i] * 0.9f + ms * 0.1f : ms;
		if (i != 1) mCpuMark = now;
	};
	cpuStage(0);
	cpuStage(1);
	auto stamp = [&](UINT i) { if (mTimerMap) list->EndQuery(mTimerHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i); };
	stamp(0);
	int targetW = mDevice->GetSwapWidth();
	int targetH = mDevice->GetSwapHeight();

	// resolve last frame's editor pick (the readback is a frame behind)
	if ((EditorActive() || d3d12_rt_probe) && mPickReadbackMap)
	{
		const uint32_t* pick = (const uint32_t*)mPickReadbackMap;
		if (pick[0] > 0 && pick[0] <= mPrevMaterialNames.size())
			mPickedName = mPrevMaterialNames[pick[0] - 1];
		else
			mPickedName = "";

		// The surface under the pick pixel, in world space. Kept every frame
		// so that arming the measure button and clicking has something to
		// latch onto.
		{
			const float* f = (const float*)mPickReadbackMap;
			mHoverHasPoint = f[7] > 0.5f;
			for (int i = 0; i < 3; i++)
			{
				mHoverPos[i] = f[4 + i];
				mHoverNormal[i] = f[8 + i];
				mHoverAlbedo[i] = f[12 + i];
			}
		}
		// Decode the light probe into names. A triangle index means nothing to
		// anyone; "blocked by #00346" is the answer being looked for.
		// Gated on the cvar as well: with the probe off the shader never
		// writes the buffer, so decoding it reads whatever was there.
		if ((EditorActive() || d3d12_rt_probe) && mProbeReadbackMap && mPrevTriMat)
		{
			struct GpuProbe { uint32_t light, blocker; float contribution, dist; float dir[3], cosAtLight; };
			const GpuProbe* g = (const GpuProbe*)mProbeReadbackMap;
			const uint32_t n = (std::min)(g[0].light, 511u);
			mProbeMissed = g[0].blocker;
			mProbeDegenerate = (unsigned)g[0].dist;
			mProbeSky = g[0].contribution;
			mProbeIndirect = g[0].cosAtLight;
			mProbe.clear();
			auto nameOfTri = [&](uint32_t tri) -> FString
			{
				if (tri >= mPrevTriCount) return FString();
				const uint32_t mi = mPrevTriMat[tri] & RT_TRIMAT_INDEX;
				return mi < mPrevMaterialNames.size() ? mPrevMaterialNames[mi] : FString();
			};
			for (uint32_t i = 1; i <= n; i++)
			{
				RTProbeResult r;
				r.light = nameOfTri(g[i].light);
				r.blocker = g[i].blocker == 0xffffffffu ? FString() : nameOfTri(g[i].blocker);
				r.contribution = g[i].contribution;
				r.distance = g[i].dist;
				r.cosAtLight = g[i].cosAtLight;
				r.facingAway = g[i].cosAtLight <= 0;
				mProbe.push_back(r);
			}
		}

		// Which surface of the map it is, so a single polygon can be edited
		// rather than every polygon sharing its texture.
		if (pick[2] > 0 && pick[2] <= mPrevTriSurface.size())
			mPickedSurface = mPrevTriSurface[pick[2] - 1];
		else
			mPickedSurface = 0;
	}

	// DLSS Ray Reconstruction: denoise + upscale in one pass. Falls back to
	// the accumulation path when unavailable or disabled.
	const bool dlssWasActive = mDlssActive;
	mDlssActive = false;
	int renderW = targetW, renderH = targetH;
	if (d3d12_rt_dlss > 0 && mDLSS && (d3d12_rt_mode == 0 || d3d12_rt_mode == 5))
	{
		if (mDLSS->EnsureFeature(list, targetW, targetH, d3d12_rt_dlss - 1, renderW, renderH))
			mDlssActive = true;
		else
		{
			renderW = targetW;
			renderH = targetH;
		}
	}

	EnsureOutputTextures(renderW, renderH, targetW, targetH);

	// assemble the final frame geometry: sprite shadow proxies, then the
	// editor's light list. (The emissive persistence cache is obsolete: the
	// scene traversal now feeds the FULL map every frame - see
	// HWDrawInfo::CreateGlobalScene - so off-screen emitters are always
	// present natively.)
	AppendShadowProxies();
	BuildLightListForEditor();

	// upload material table
	UINT64 matBytes = std::max<UINT64>(mMaterials.size() * sizeof(RTCaptureMaterial), 16);
	const int fs = mDevice->FrameSlot();
	if (!mMaterialsGPU[fs] || matBytes > mMaterialsCapacity[fs])
	{
		if (mMaterialsGPU[fs]) mDevice->DeferRelease(mMaterialsGPU[fs]);
		mMaterialsGPU[fs] = mDevice->CreateUploadBuffer(matBytes * 2, &mMaterialsMap[fs]);
		mMaterialsCapacity[fs] = matBytes * 2;
	}
	memcpy(mMaterialsMap[fs], mMaterials.data(), mMaterials.size() * sizeof(RTCaptureMaterial));

	// build + upload the light BVH over this frame's emissive triangles
	cpuStage(2);
	BuildLightTree();
	cpuStage(3);
	DumpEmitters();		// no-op unless rtx_dumpemitters asked for one
	if (mFrameIndex % 512 == 0)
		PrintStats();
	UINT64 treeBytes = std::max<UINT64>(mLightNodes.size() * sizeof(RTLightNode), 16);
	if (!mLightTreeGPU[fs] || treeBytes > mLightTreeCapacity[fs])
	{
		if (mLightTreeGPU[fs]) mDevice->DeferRelease(mLightTreeGPU[fs]);
		mLightTreeGPU[fs] = mDevice->CreateUploadBuffer(treeBytes * 2, &mLightTreeMap[fs]);
		mLightTreeCapacity[fs] = treeBytes * 2;
	}
	if (!mLightNodes.empty())
		memcpy(mLightTreeMap[fs], mLightNodes.data(), mLightNodes.size() * sizeof(RTLightNode));

	UploadGeometry();
	BuildAccelerationStructure();
	cpuStage(4);
	stamp(1);

	// ---- frame constants ----
	// Engine matrices are GL-convention column-major; loading them into
	// XMMATRIX yields the transpose, which matches XM's row-vector maths.
	XMMATRIX viewT = XMMatrixSet(
		mViewMatrix[0], mViewMatrix[1], mViewMatrix[2], mViewMatrix[3],
		mViewMatrix[4], mViewMatrix[5], mViewMatrix[6], mViewMatrix[7],
		mViewMatrix[8], mViewMatrix[9], mViewMatrix[10], mViewMatrix[11],
		mViewMatrix[12], mViewMatrix[13], mViewMatrix[14], mViewMatrix[15]);
	XMMATRIX projT = XMMatrixSet(
		mProjMatrix[0], mProjMatrix[1], mProjMatrix[2], mProjMatrix[3],
		mProjMatrix[4], mProjMatrix[5], mProjMatrix[6], mProjMatrix[7],
		mProjMatrix[8], mProjMatrix[9], mProjMatrix[10], mProjMatrix[11],
		mProjMatrix[12], mProjMatrix[13], mProjMatrix[14], mProjMatrix[15]);

	XMMATRIX viewProj = XMMatrixMultiply(viewT, projT);
	XMVECTOR det;
	XMMATRIX invViewProj = XMMatrixInverse(&det, viewProj);
	XMMATRIX invView = XMMatrixInverse(&det, viewT);

	RTFrameConstants c = {};
	XMFLOAT4X4 tmp;
	XMStoreFloat4x4(&tmp, invViewProj);
	memcpy(c.invViewProj, &tmp, sizeof tmp);
	XMFLOAT4 camPos;
	XMStoreFloat4(&camPos, invView.r[3]);
	memcpy(c.cameraPos, &camPos, sizeof camPos);

	XMFLOAT4X4 viewNow, vpNow;
	XMStoreFloat4x4(&viewNow, viewT);
	XMStoreFloat4x4(&vpNow, viewProj);
	memcpy(mStoredView, &viewNow, sizeof mStoredView);
	XMFLOAT4X4 projNow;
	XMStoreFloat4x4(&projNow, projT);
	memcpy(mStoredProj, &projNow, sizeof mStoredProj);
	memcpy(c.viewMatrix, &viewNow, sizeof c.viewMatrix);

	// A cut: this image has nothing to do with the last one - a teleport, a new
	// map, or the denoiser coming back on after frames it did not see. Only
	// these reset Ray Reconstruction's history. Ordinary camera and object
	// movement must not: carrying history across motion is what it is for, and
	// the guide warns that needless resets cause flicker and aliasing. The
	// previous camera is replaced too, so the vectors say "nothing moved"
	// instead of spanning the jump.
	const float camStep[3] = { camPos.x - mPrevCameraPos[0], camPos.y - mPrevCameraPos[1], camPos.z - mPrevCameraPos[2] };
	const bool historyCut = !mHavePrevVP || mDlssHistoryCut || mDlssActive != dlssWasActive
		|| camStep[0] * camStep[0] + camStep[1] * camStep[1] + camStep[2] * camStep[2]
			> d3d12_rt_dlss_cut * d3d12_rt_dlss_cut;
	mDlssHistoryCut = false;
	mPrevCameraPos[0] = camPos.x;
	mPrevCameraPos[1] = camPos.y;
	mPrevCameraPos[2] = camPos.z;
	if (historyCut)
	{
		memcpy(mPrevVP, &vpNow, sizeof mPrevVP);
		mHavePrevVP = true;
	}
	memcpy(c.prevViewProj, mPrevVP, sizeof c.prevViewProj);
	memcpy(c.curViewProj, &vpNow, sizeof c.curViewProj);

	// Accumulation reset (fallback path only). The camera is not the only
	// thing that invalidates history: with a still camera, animated fire and
	// moving actors would otherwise smear across the accumulated frames. The
	// checksum is deliberately order-independent - capture order varies
	// between frames even when nothing has moved - and folds in the texture
	// slots so a sprite's animation counts as a change even though its
	// geometry has not moved.
	// Integer arithmetic, not floating point.
	//
	// This was a sum of doubles, compared against a small tolerance. Capture
	// order varies between frames even when nothing has moved - which the sum
	// was chosen to survive - but floating point addition is not associative,
	// so the same geometry summed in a different order gives a different
	// answer. Every frame looked like the scene had moved, accumulation reset
	// every frame, and the image never converged: the whole picture sat at
	// permanent single-sample noise. Adding hashes as uint64 is exactly
	// order-independent, so identical geometry gives an identical checksum.
	auto mixhash = [](uint64_t v) -> uint64_t
	{
		v ^= v >> 33; v *= 0xff51afd7ed558ccdull;
		v ^= v >> 33; v *= 0xc4ceb9fe1a85ec53ull;
		return v ^ (v >> 33);
	};
	auto quant = [](float f) -> uint64_t
	{
		// A quarter of a world unit: below anything that can move a surface,
		// above the rounding the geometry pipeline introduces.
		return (uint64_t)(int64_t)llround(f * 4.0f);
	};
	// The vertices were hashed as they were captured (RTVertexHash): reading
	// them back here came from the mapped upload buffer, which the CPU reads
	// uncached - a few milliseconds every frame for a value it already had.
	uint64_t checksum = mGeomChecksum;
	for (const auto& m : mMaterials)
		checksum += mixhash((uint64_t)(uint32_t)m.textureSlot * 31
			+ (uint64_t)(uint32_t)m.brightSlot * 131 + quant(m.emissiveScale) * 8191);

	// The set of lights, explicitly.
	//
	// A muzzle flash is a light that exists for a frame or two. The geometry
	// sum above can miss that: it is a sum, so a small quad appearing among
	// thousands of vertices can fall inside the tolerance, and then the frames
	// lit by the flash get averaged into the history instead of replacing it -
	// the flash smears, and its light lingers after it is gone. Counting the
	// emitters and the tree built from them makes any light appearing or
	// disappearing an unambiguous change.
	checksum += mEmissiveTris.size() * 7919.0 + mLightNodes.size() * 6151.0;
	for (uint32_t tri : mEmissiveTris)
		checksum += tri * 0.3183099;

	// Exact: identical geometry gives an identical checksum, so this is a
	// straight comparison rather than a tolerance. A relative tolerance used
	// to let a whole muzzle flash pass as "nothing changed"; an absolute one
	// on a float sum reset every frame instead.
	bool sceneMoved = checksum != mSceneChecksum;
	mSceneChecksum = checksum;

	bool same = memcmp(mPrevVP, &vpNow, sizeof vpNow) == 0;
	// With DLSS on this drives the average of its output: each evaluation
	// invents slightly different low-frequency detail, so a still image boils
	// unless they are averaged. Something in a whole map is always animating,
	// so sceneMoved would keep that from ever starting; CSToneMap decides per
	// pixel instead.
	// The reference mode is compared still and frozen: something in the map always
	// animates a little, and restarting on it kept the brute-force image from ever converging.
	if (d3d12_rt_reference || d3d12_rt_accum_still) sceneMoved = false;
	if (historyCut || !same || (sceneMoved && !mDlssActive) || !d3d12_rt_accum) mAccumCount = 0;
	memcpy(mPrevVP, &vpNow, sizeof mPrevVP);

	if (mSkyHdriSlot >= 0)
	{
		c.skyParams[0] = (float)mSkyHdriSlot;
		c.skyParams[1] = d3d12_rt_sky * d3d12_rt_hdri_scale;
		c.skyMode = 1;
	}
	else
	{
		c.skyParams[0] = (float)mSkyTexSlot;
		c.skyParams[1] = d3d12_rt_sky;
		c.skyMode = 0;
	}
	c.skyParams[2] = d3d12_rt_ambient;
	c.skyParams[3] = d3d12_rt_emissive;
	c.skySealed = d3d12_rt_skyseal ? 1u : 0u;
	c.emitFacing = (uint32_t)d3d12_rt_emit_facing;
	c.skyDistValid = mSkyDistValid ? 1u : 0u;
	c.skyDistIntegral = mSkyDistIntegral;
	c.skyImportance = d3d12_rt_sky_importance ? 1u : 0u;
	c.emitterMean = d3d12_rt_emitter_mean ? 1u : 0u;
	c.risCandidates = (uint32_t)(std::max)(1, (std::min)(32, (int)d3d12_rt_ris_candidates));
	c.restirEnabled = d3d12_rt_restir ? 1u : 0u;
	c.restirHistory = (d3d12_rt_restir && mReservoirValid) ? 1u : 0u;
	c.renderSize[0] = (uint32_t)mRenderWidth;
	c.renderSize[1] = (uint32_t)mRenderHeight;
	c.numTrianglesCB = mNumTriangles;
	c.probeAnchored = mProbeAnchorValid ? 1u : 0u;
	for (int i = 0; i < 3; i++)
	{
		c.probeAnchorPos[i] = mProbeAnchorPos[i];
		c.probeAnchorNormal[i] = mProbeAnchorNormal[i];
		c.probeAnchorAlbedo[i] = mProbeAnchorAlbedo[i];
	}
	c.probeAnchorPos[3] = c.probeAnchorNormal[3] = c.probeAnchorAlbedo[3] = 0.0f;
	// The rain's own clock, so its pace can be set without a jump: rings at
	// full speed ran much faster than the game's falling rain.
	{
		static double last = I_msTimeF(), rainClock = 0;
		const double now = I_msTimeF();
		rainClock = fmod(rainClock + (now - last) / 1000.0 * (std::max)(0.0f, (float)d3d12_rt_rain_speed), 3600.0);
		last = now;
		// A recording renders each frame for much longer than it shows it, so
		// it gives the time itself: on a real clock the rings and the fires
		// would jump between frames.
		c.timeSeconds = d3d12_rt_clock >= 0 ? (float)fmod(d3d12_rt_clock * (std::max)(0.0f, (float)d3d12_rt_rain_speed), 3600.0) : (float)rainClock;
	}
	c.timePad[0] = (float)fmod(d3d12_rt_clock >= 0 ? (double)d3d12_rt_clock : I_msTimeF() / 1000.0, 3600.0);	// seconds (fire flicker)
	c.timePad[1] = std::clamp((float)d3d12_rt_fire_flicker, 0.0f, 1.0f);
	c.timePad[2] = (std::max)(0.0f, (float)d3d12_rt_hud_fill);
	{
		const float cone = std::clamp((float)d3d12_rt_flashlight_cone, 2.0f, 80.0f) * 3.14159265f / 180.0f;
		c.flashParams[0] = d3d12_rt_flashlight ? (std::max)(0.0f, (float)d3d12_rt_flashlight_power) : 0.0f;
		c.flashParams[1] = cosf(cone);
		c.flashParams[2] = cosf(cone * 0.6f);
		c.flashParams[3] = d3d12_rt_emit_texels ? 1.0f : 0.0f;	// lights follow their texture (animated fire)
		c.stillParams[0] = (float)std::clamp((int)d3d12_rt_still_frames, 1, 64);
		c.stillParams[1] = std::clamp((float)d3d12_rt_still_change, 0.01f, 1.0f);
		c.stillParams[2] = d3d12_rt_reference ? 1.0f : 0.0f;	// no light sampling: a check on it
		c.stillParams[3] = d3d12_rt_sprite_card ? 1.0f : 0.0f;	// sprites emit as flat cards, not as volumes
		const float sl = (std::max)(0.0f, (float)d3d12_rt_sky_light);
		c.skyLightOverride[0] = d3d12_rt_sky_light_r * sl;
		c.skyLightOverride[1] = d3d12_rt_sky_light_g * sl;
		c.skyLightOverride[2] = d3d12_rt_sky_light_b * sl;
		c.skyLightOverride[3] = d3d12_rt_sky_light_on ? 1.0f : 0.0f;
	}
	c.outputSize[0] = renderW;
	c.outputSize[1] = renderH;
	c.frameIndex = mFrameIndex;
	c.accumCount = mAccumCount;
	c.numEmissiveTris = (uint32_t)mEmissiveTris.size();
	c.mode = d3d12_rt_mode;
	c.giViewScale = (std::max)(0.0f, (float)d3d12_rt_gi_view);
	c.giBoost = (std::max)(0.0f, (float)d3d12_rt_gi_boost);
	c.dlssView = (uint32_t)(int)d3d12_rt_dlss_view;
	// The texture filter menu's "None" modes magnify pixel by pixel, the way
	// the original renderer did; the same setting does it here.
	{
		const int filter = gl_texture_filter;
		c.texPoint = (filter == 0 || filter == 1 || filter == 5 || filter == 6) ? 1u : 0u;
	}
	c.maxBounces = (std::max)(0, (std::min)(8, (int)d3d12_rt_bounces));
	c.exposure = d3d12_rt_exposure;
	c.dlssActive = mDlssActive;

	// Halton (2,3) jitter for DLSS; the fallback path jitters via RNG.
	float jitterX = 0, jitterY = 0;
	if (mDlssActive)
	{
		auto halton = [](uint32_t index, uint32_t base) -> float
		{
			float f = 1.0f, r = 0.0f;
			while (index > 0)
			{
				f /= base;
				r += f * (index % base);
				index /= base;
			}
			return r;
		};
		uint32_t phase = (mFrameIndex % 32) + 1;
		jitterX = halton(phase, 2) - 0.5f;
		jitterY = halton(phase, 3) - 0.5f;
	}
	c.jitter[0] = jitterX;
	c.jitter[1] = jitterY;
	if (EditorActive() && mPickX >= 0 && targetW > 0 && targetH > 0)
	{
		c.pickPixel[0] = (uint32_t)((int64_t)mPickX * renderW / targetW);
		c.pickPixel[1] = (uint32_t)((int64_t)mPickY * renderH / targetH);
	}
	else
	{
		c.pickPixel[0] = renderW / 2;
		c.pickPixel[1] = renderH / 2;
	}
	// Bit 1 picks, bit 2 probes. The probe walks every emitter with a shadow
	// ray each, so it is off unless asked for: a fault in it would otherwise
	// take down every session that opens the editor.
	// The probe is independent of the editor: it aims at the crosshair, not
	// at a mouse cursor, so it works while the window is unfocused.
	// The editor has a panel that shows nothing at all unless the probe is
	// running, so opening the editor runs it. It walks the light tree for a
	// single pixel; next to a frame that costs nothing. The cvar is what
	// asks for it with the editor closed.
	c.pickEnabled = (EditorActive() ? 1u : 0u)
		| ((EditorActive() || d3d12_rt_probe) ? 2u : 0u);
	c.fireflyClamp = d3d12_rt_clamp;
	// The cap was 4, which is also the thing that made a new emitter appear to
	// switch other lights off: lights are chosen stochastically by power over
	// distance squared, so a bright nearby one takes nearly all the picks and
	// with only a couple of samples the rest are effectively never consulted.
	// Unbiased over enough samples; invisible at two.
	c.lightSamples = (std::max)(1, (std::min)(32, (int)d3d12_rt_light_samples));
	c.skySamples = (std::max)(1, (std::min)(32, (int)d3d12_rt_sky_samples));
	c.emissiveDisplay = d3d12_rt_emissive_display;
	// Swap the reservoirs: what this frame chose becomes next frame's history.
	// The descriptors are rebound each frame from mReservoirIndex, so the
	// shader's gResCur/gResPrev follow the swap.
	if (mReservoir[0] && mReservoir[1])
	{
		mReservoirIndex ^= 1;
		mReservoirValid = true;
	}
	mAccumCount++;

	cpuStage(5);

	// ---- main dispatch ----
	if (!mOutputIsUavState)
	{
		D3D12_RESOURCE_BARRIER toUav = {};
		toUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toUav.Transition.pResource = mOutput.Get();
		toUav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		toUav.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		toUav.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		list->ResourceBarrier(1, &toUav);
		mOutputIsUavState = true;
	}

	auto bindComputeRoots = [&](const RTFrameConstants& constants)
	{
		list->SetComputeRootSignature(mComputeRootSig.Get());
		list->SetComputeRootConstantBufferView(0, mDevice->AllocConstants(&constants, sizeof constants));
		list->SetComputeRootShaderResourceView(1, mTlas->GetGPUVirtualAddress());
		list->SetComputeRootShaderResourceView(2, mPositionsGPU->GetGPUVirtualAddress());
		list->SetComputeRootShaderResourceView(3, mAttrsGPU->GetGPUVirtualAddress());
		list->SetComputeRootShaderResourceView(4, mTriMatsGPU->GetGPUVirtualAddress());
		list->SetComputeRootShaderResourceView(5, mMaterialsGPU[mDevice->FrameSlot()]->GetGPUVirtualAddress());
		list->SetComputeRootShaderResourceView(6, mLightTreeGPU[mDevice->FrameSlot()]->GetGPUVirtualAddress());
		// The sky CDFs never change once baked, but the root signature always
		// wants something bound, so an unlit sky still gets the buffers - the
		// shader is told not to use them through skyDistValid.
		list->SetComputeRootShaderResourceView(7, mSkyMargGPU ? mSkyMargGPU->GetGPUVirtualAddress()
			: mLightTreeGPU[mDevice->FrameSlot()]->GetGPUVirtualAddress());
		list->SetComputeRootShaderResourceView(8, mSkyCondGPU ? mSkyCondGPU->GetGPUVirtualAddress()
			: mLightTreeGPU[mDevice->FrameSlot()]->GetGPUVirtualAddress());
		// Point u12/u13 at this frame's reservoir and last frame's. The table
		// is a fixed range, so the swap happens in the descriptors.
		if (mReservoir[0] && mReservoir[1])
		{
			for (int i = 0; i < 2; i++)
			{
				D3D12_UNORDERED_ACCESS_VIEW_DESC ruav = {};
				ruav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
				ruav.Format = DXGI_FORMAT_UNKNOWN;
				ruav.Buffer.NumElements = (UINT)((UINT64)mRenderWidth * mRenderHeight);
				ruav.Buffer.StructureByteStride = 32;
				const uint32_t which = (i == 0) ? mReservoirIndex : (mReservoirIndex ^ 1);
				mDevice->GetDevice()->CreateUnorderedAccessView(mReservoir[which].Get(), nullptr,
					&ruav, mDevice->GpuHeapCpuHandle(mOutputUavSlot + 12 + i));
			}
		}
		list->SetComputeRootDescriptorTable(9, mDevice->GpuHeapGpuHandle(mOutputUavSlot));
		list->SetComputeRootDescriptorTable(10, mDevice->GpuHeapGpuHandle(0));
	};

	list->SetPipelineState(mComputePSO.Get());
	bindComputeRoots(c);
	list->Dispatch((renderW + 7) / 8, (renderH + 7) / 8, 1);
	stamp(2);

	// editor pick: copy the crosshair hit to the readback buffer
	if ((EditorActive() || d3d12_rt_probe) && mPickBuffer)
	{
		D3D12_RESOURCE_BARRIER toCopy = {};
		toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toCopy.Transition.pResource = mPickBuffer.Get();
		toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		list->ResourceBarrier(1, &toCopy);
		list->CopyResource(mPickReadback.Get(), mPickBuffer.Get());
		if (mProbeBuffer && mProbeReadback)
		{
			D3D12_RESOURCE_BARRIER pb = toCopy;
			pb.Transition.pResource = mProbeBuffer.Get();
			pb.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			pb.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
			list->ResourceBarrier(1, &pb);
			list->CopyResource(mProbeReadback.Get(), mProbeBuffer.Get());
			pb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
			pb.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			list->ResourceBarrier(1, &pb);
		}
		toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		list->ResourceBarrier(1, &toCopy);
		mPrevMaterialNames = mMaterialNames;
		mPrevTriSurface = mTriSurface;
		// The probe resolves triangles a frame later, so the mapping it used
		// has to be kept rather than re-read from a buffer that has moved on.
		// Not copied: that read every triangle back from write-combined memory,
		// 3% of the frame. The next frame captures into the other geometry set,
		// so this one still holds these until the probe is decoded; it reads a
		// few hundred entries.
		mPrevTriMat = (const uint32_t*)mTriMatsMap;
		mPrevTriCount = mTriMatsMap ? mNumTriangles : 0;
	}

	// ---- DLSS Ray Reconstruction + tonemap ----
	if (mDlssActive)
	{
		ID3D12Resource* inputs[] =
		{
			mGBColor.Get(), mGBAlbedo.Get(), mGBSpec.Get(), mGBNormals.Get(),
			mGBRough.Get(), mGBDepth.Get(), mGBMotion.Get(),
		};

		D3D12_RESOURCE_BARRIER barriers[7] = {};
		for (int i = 0; i < 7; i++)
		{
			barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barriers[i].Transition.pResource = inputs[i];
			barriers[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			barriers[i].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			barriers[i].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		}
		list->ResourceBarrier(7, barriers);

		D3D12DLSS::EvalInputs in = {};
		in.color = mGBColor.Get();
		in.output = mDlssOut.Get();
		in.depth = mGBDepth.Get();
		in.motion = mGBMotion.Get();
		in.diffuseAlbedo = mGBAlbedo.Get();
		in.specularAlbedo = mGBSpec.Get();
		in.normals = mGBNormals.Get();
		in.roughness = mGBRough.Get();
		in.jitterX = jitterX * (float)d3d12_rt_jitter_sign;
		in.jitterY = jitterY * (float)d3d12_rt_jitter_sign * (float)d3d12_rt_jitter_sign_y;
		const double nowMs = I_msTimeF();
		in.frameTimeMs = mLastFrameMs > 0 ? (float)(nowMs - mLastFrameMs) : 1000.0f / 60.0f;
		mLastFrameMs = nowMs;
		in.renderW = renderW;
		in.renderH = renderH;
		in.reset = historyCut ? 1 : 0;
		in.worldToView = mStoredView;
		in.viewToClip = mStoredProj;

		bool evalOk = mDLSS->Evaluate(list, in);
		stamp(3);

		// NGX trashes command list state.
		mDevice->RebindDescriptorHeaps();

		for (int i = 0; i < 7; i++)
		{
			barriers[i].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			barriers[i].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		}
		list->ResourceBarrier(7, barriers);

		if (evalOk)
		{
			D3D12_RESOURCE_BARRIER uavSync[2] = {};
			uavSync[0].Type = uavSync[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			uavSync[0].UAV.pResource = mDlssOut.Get();
			uavSync[1].UAV.pResource = mOverlay.Get();
			list->ResourceBarrier(2, uavSync);

			RTFrameConstants tc = c;
			tc.outputSize[0] = targetW;
			tc.outputSize[1] = targetH;
			list->SetPipelineState(mTonemapPSO.Get());
			bindComputeRoots(tc);
			list->Dispatch((targetW + 7) / 8, (targetH + 7) / 8, 1);
		}
	}

	if (!mDlssActive) stamp(3);

	// ---- composite ----
	D3D12_RESOURCE_BARRIER toSrv = {};
	toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	toSrv.Transition.pResource = mOutput.Get();
	toSrv.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	toSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	toSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	list->ResourceBarrier(1, &toSrv);
	mOutputIsUavState = false;

	list->SetGraphicsRootSignature(mDevice->GetRootSignature());
	list->SetPipelineState(mBlitPSO.Get());
	list->SetGraphicsRootDescriptorTable(2, mDevice->BindSrvForDraw(mDevice->SrvCpuHandle(mOutputSrvSlot)));
	D3D12_VIEWPORT vp = { 0, 0, (float)targetW, (float)targetH, 0, 1 };
	D3D12_RECT sc = { 0, 0, targetW, targetH };
	list->RSSetViewports(1, &vp);
	list->RSSetScissorRects(1, &sc);
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->DrawInstanced(3, 1, 0, 0);
	if (mTimerMap)
	{
		stamp(4);
		list->ResolveQueryData(mTimerHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 5, mTimerReadback.Get(), 0);
		mTimerPending = true;
	}

	return true;
}



