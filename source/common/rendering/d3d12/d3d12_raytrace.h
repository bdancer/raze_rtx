#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <vector>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <cstdint>
#include <complex>

#include "zstring.h"
#include "d3d12_dlss.h"

class D3D12RenderDevice;
class FTexture;
struct HWViewpointUniforms;

// Per-frame scene capture and inline-raytracing renderer (RayQuery compute).
//
// Scene geometry is captured from the engine's own draw submissions (the
// buffers are CPU-mapped upload heaps): each qualifying 3D draw appends
// world-space triangles + per-draw material info. One BLAS + TLAS is rebuilt
// per frame - Duke-scale geometry makes that trivially cheap and dynamic
// sectors/sprites need no dirty tracking.

struct RTCaptureMaterial
{
	int textureSlot;		// SRV slot in the persistent descriptor region, -1 = untextured
	int brightSlot;			// emissive (brightmap) SRV slot, -1 = none
	uint32_t emissiveTint;	// packed RGBA8 tint applied to emission
	float emissiveScale;	// per-material emissive multiplier
	float metallic;			// 0 dielectric, 1 metal (tints reflection by albedo)
	float roughness;		// 0 mirror, 1 fully diffuse
	float surfaceSet;		// 1 only when the editor set metallic/roughness;
							// nothing is reflective until it is asked for
	float lightTransmit;	// 1 = shadow rays pass straight through (glass)
	float meanEmission[3];	// average of texture x brightmap; see RTXMeanEmission
	float glowScale;		// how bright it LOOKS, when that differs from the light it
							// throws (emissiveScale); 0 = the same
	float meanBase[3];		// average of the BASE texture on its own
	float randomTile;		// 1 = break up the repeat: every hex cell takes the texture at its own offset
	float reflection;		// 0..1, how much of the Fresnel reflection there is
	float ior;				// index of refraction: a dielectric's reflectance head-on
	float ripples;			// rain ripples on upward faces, 0 = none
	float ssActive = 0;		// 1 = shade with the Standard Surface layers below

	// meanBase exists for overrides that make a whole surface emit.
	//
	// Marking a surface emissive in the editor points brightSlot at the white
	// texture, so every texel emits - but meanEmission was computed before
	// that, from the texture times its ORIGINAL brightmap. On a wall whose
	// brightmap is nearly black that average is about 0.002, and the light
	// tree takes an emitter's power from it: the surface drew as albedo x
	// white and looked lit, while contributing essentially no light. Reported
	// as "why is the selected emitting surface not illuminating the room".
	//
	// With bright = 1 everywhere the correct average is the base texture's own,
	// which is what this holds.

	// Autodesk Standard Surface layers. Read by the shader only when ssActive
	// is set, so zero is a safe default everywhere a material is built. The
	// legacy fields above are its metalness (metallic), specular weight
	// (reflection), specular_roughness (roughness), specular_IOR (ior) and
	// emission/emission_color (emissiveScale/emissiveTint).
	float baseColor[3] = {};	float base = 0;
	float specularColor[3] = {};	float diffuseRoughness = 0;
	float coatColor[3] = {};	float coat = 0;
	float coatRoughness = 0, coatIOR = 0, coatAffectColor = 0, coatAffectRoughness = 0;
	float sheenColor[3] = {};	float sheen = 0;
	float sheenRoughness = 0, thinFilmThickness = 0, thinFilmIOR = 0, specularAnisotropy = 0;
	float transmissionColor[3] = {};	float transmission = 0;
	float transmissionDepth = 0, transmissionExtraRoughness = 0, specularRotation = 0, thinWalled = 0;
	float subsurfaceColor[3] = {};	float subsurface = 0;
	float subsurfaceWrap[3] = {};	// subsurface_radius x subsurface_scale, as a wrap amount
	float transparency = 0;		// 1 - mean(opacity): stochastic cut-out for every ray
	float puddles = 0;		// rain water in the low (dark) parts of upward faces, 0 = none
	float noFresnel = 0;	// 1 = reflects the same at every angle (the editor's Fresnel off)
	float pad5[2] = {};
};
// The shader's RTMaterial must match this byte for byte: the structured
// buffer's stride comes from the HLSL struct.
static_assert(sizeof(RTCaptureMaterial) == 256, "update struct RTMaterial in d3d12_pathtrace.hlsl");

// High bits of the per-triangle material index encode facing, so emission
// can be one-sided (Build stacks coplanar floors/ceilings; double-sided
// emission leaks light straight through them). Mirrored in the shader.
enum : uint32_t
{
	RT_TRIMAT_FLIP = 0x80000000u,		// winding normal opposes the draw normal
	RT_TRIMAT_TWOSIDED = 0x40000000u,	// no draw normal (billboard sprites): emit both sides
	RT_TRIMAT_SKY = 0x20000000u,		// parallax-sky surface: occludes, shades as sky
	RT_TRIMAT_SPRITE = 0x10000000u,		// billboard stand-in: emits isotropically
	RT_TRIMAT_HUD = 0x08000000u,		// the player's own weapon model: seen by the camera and itself only
	RT_TRIMAT_INDEX = 0x07FFFFFFu,
};

// Editor override for one texture/material (persisted in rtx/materials.txt).
struct RTXMaterialOverride
{
	// Emission is only applied when it was actually authored. Without this an
	// override created to set metallic carried the default scale of 1 and, on a
	// surface with no emissive mask, turned the whole face into an area light.
	bool hasEmissive = false;
	float emissiveScale = 1.0f;
	float tint[3] = { 1.0f, 1.0f, 1.0f };
	bool fullEmissive = false;	// whole texture emits (white mask), not just the auto mask
	// surface response; only written to disk when it differs from the default
	float metallic = 0.0f;
	float roughness = 1.0f;
	// How much a surface reflects (0 none .. 1 the full Fresnel amount), and
	// its index of refraction, which sets how much a non-metal reflects when
	// seen head-on: 1.33 water, 1.5 glass and plastic, 2.4 diamond.
	// 0 by default: setting up a surface reflects nothing until asked to.
	float reflection = 0.0f;
	float ior = 1.5f;
	// 1: the reflection follows the IOR, weak head-on and strong at grazing
	// angles (glass, water, varnish). 0: the same at every angle, so
	// reflection 1 with roughness 0 is a mirror without making it a metal.
	float fresnel = 1.0f;
	bool hasPBR = false;
	// Lets light through without being invisible: shadow rays ignore the
	// surface while the camera still sees it. Windows, grates, railings -
	// the things that were casting a solid black shadow of a pane of glass.
	bool lightTransparent = false;
	// Real relief: how far (world units) the brightest parts of the texture
	// push the surface out into the room. 0 = flat. See CaptureDraw.
	float displace = 0.0f;
	// How fine the displaced surface is split: world units per triangle edge.
	// 0 = the global default, d3d12_rt_displace_detail.
	float displaceDetail = 0.0f;
	// Animated rain ripples (expanding rings) on upward-facing surfaces: how
	// strongly they bend the surface. 0 = none.
	float ripples = 0.0f;
	// Tri-planar mapping: the texture is laid on from the world position along
	// the surface's main axis instead of the map's own UVs, at this many
	// texels per world unit (1 = the original scale). 0 = off.
	float triplanar = 0.0f;
	// Rain water standing in the darker (lower) parts of an upward-facing
	// texture: 0 = dry, 1 = flooded. The rest of the surface is darkened wet.
	float puddles = 0.0f;
	// Random tiling: the texture is laid in small hexagons, each at a random
	// offset into it, blended softly - no visible repeat. The relief follows.
	bool randomTile = false;
	// How bright the surface looks, separately from how much light it throws
	// (emissiveScale). A red sign can light a room hard and still read red,
	// instead of washing out to white. 0 = the same as emissiveScale.
	float glow = 0.0f;
	// Generated by expanding a pattern rather than set by hand.
	//
	// A pattern must never overwrite something a person authored, and these
	// are not written to disk - they are rebuilt from the pattern every load.
	// Saving them made them indistinguishable from explicit edits on the next
	// load, so an explicit value that disagreed with a pattern was buried and
	// then overwritten again on every start.
	bool fromPattern = false;

	// Autodesk Standard Surface, the parameters the fields above do not
	// already hold (see kRTXStandardSurface for the full list, its mapping onto
	// the legacy fields and which ones are rendered). Defaults are the ones
	// that leave a surface looking exactly as it did before they existed.
	float base = 1.0f;
	float baseColor[3] = { 1, 1, 1 };
	float diffuseRoughness = 0.0f;
	float specularColor[3] = { 1, 1, 1 };
	float specularAnisotropy = 0.0f;
	float specularRotation = 0.0f;
	float transmission = 0.0f;
	float transmissionColor[3] = { 1, 1, 1 };
	float transmissionDepth = 0.0f;
	float transmissionScatter[3] = { 0, 0, 0 };
	float transmissionScatterAnisotropy = 0.0f;
	float transmissionDispersion = 0.0f;
	float transmissionExtraRoughness = 0.0f;
	float subsurface = 0.0f;
	float subsurfaceColor[3] = { 1, 1, 1 };
	float subsurfaceRadius[3] = { 1, 1, 1 };
	float subsurfaceScale = 1.0f;
	float subsurfaceAnisotropy = 0.0f;
	float sheen = 0.0f;
	float sheenColor[3] = { 1, 1, 1 };
	float sheenRoughness = 0.3f;
	float coat = 0.0f;
	float coatColor[3] = { 1, 1, 1 };
	float coatRoughness = 0.1f;
	float coatAnisotropy = 0.0f;
	float coatRotation = 0.0f;
	float coatIOR = 1.5f;
	float coatAffectColor = 0.0f;
	float coatAffectRoughness = 0.0f;
	float thinFilmThickness = 0.0f;		// nanometres
	float thinFilmIOR = 1.5f;
	float opacity[3] = { 1, 1, 1 };
	float thinWalled = 0.0f;			// 0/1
};

// One Standard Surface parameter: its MaterialX name, where it lives in
// RTXMaterialOverride, its default there, and whether the renderer uses it.
// Saving, loading, the console command and the editor panel all walk this one
// table, so a parameter cannot be saved under one name and read under another.
struct RTXSSParam
{
	const char* key;		// MaterialX input name
	const char* group;		// editor section
	size_t offset;			// into RTXMaterialOverride
	int comps;				// 1 float, 3 colour/vector
	float def[3];
	float lo, hi;			// editor range
	enum Kind { Rendered, StoredOnly, Legacy, Emission } kind;
	const char* note;		// tooltip
	bool isBool = false;
};
extern const RTXSSParam kRTXStandardSurface[];
extern const int kRTXStandardSurfaceCount;
inline float* RTXSSValue(RTXMaterialOverride& ov, const RTXSSParam& p) { return (float*)((char*)&ov + p.offset); }
inline const float* RTXSSValue(const RTXMaterialOverride& ov, const RTXSSParam& p) { return (const float*)((const char*)&ov + p.offset); }
// key=value pairs ("coat=1 coat_color=0.8,0.9,1"); returns how many were set.
int RTXParseStandardSurface(RTXMaterialOverride& ov, const char* text);
// The values that differ from the defaults, in the same form. Emission is
// left to the "emissive" line, which also carries its mask mode.
FString RTXFormatStandardSurface(const RTXMaterialOverride& ov);
// Any parameter beyond what the legacy fields hold is set: the material needs
// the layered shading path.
bool RTXStandardSurfaceActive(const RTXMaterialOverride& ov);

// A rule the author wrote, kept so it can be edited later. Patterns are
// expanded into concrete per-material overrides when they change or the tile
// table loads - the renderer never matches a string, so the hot path stays
// free of string work and a new actor cannot silently change what is lit.
// What one key held at some moment: an override, or none at all.
struct RTXOverrideState { std::string key; bool had = false; RTXMaterialOverride ov; };
using RTXOverrideSnapshot = std::vector<RTXOverrideState>;
bool RTXSameOverride(const RTXMaterialOverride& a, const RTXMaterialOverride& b);
// The two groups a polygon either takes from its texture or holds itself.
void RTXCopySurfaceGroup(RTXMaterialOverride& dst, const RTXMaterialOverride& src);
void RTXCopyEmissionGroup(RTXMaterialOverride& dst, const RTXMaterialOverride& src);

struct RTXMaterialPattern
{
	FString glob;					// shell-style, matched against tile names
	RTXMaterialOverride values;
	bool setsEmissive = false;
	bool setsSurface = false;
};

// Emissive surfaces persist across frames so lights keep illuminating the
// scene when the camera looks away (capture itself is view-dependent).
struct RTEmissiveCacheEntry
{
	float pos[9];
	float uv[6];
	uint32_t shade;
	FString name;
	RTCaptureMaterial material;
};

// What the capture actually did with a material this frame. Reported in the
// editor so the renderer's own view can be checked instead of inferred.
struct RTMaterialDebug
{
	int triangles = 0;
	int emissiveTris = 0;
	bool sprite = false;
	bool twoSided = false;
	bool flipped = false;
	float emissiveScale = 0.0f;
	int brightSlot = -1;
	float nearestDist = -1.0f;		// distance from the camera to the nearest triangle
	bool viewOwned = false;			// sprite belongs to the player holding the camera
};

// One emitter's account of itself at the probed point. Mirrors ProbeHit in the
// shader; "blocked by" is the whole point - a light that reaches nothing is
// only useful to know about if you can see what stopped it.
struct RTProbeResult
{
	FString light;			// material the emitter belongs to
	FString blocker;		// what stopped it, empty when it arrived
	float contribution;		// luminance delivered
	float distance;
	float cosAtLight;		// <= 0 means the emitter faces away
	bool facingAway;
};

// One row of the editor's scene-lights list.
struct RTLightListEntry
{
	FString name;
	int triangles;
	float scale;
};

// One node of the per-frame light BVH. Leaves reference emissive triangles;
// traversal picks lights stochastically by power / distance^2.
struct RTLightNode
{
	float bmin[3];
	float power;
	float bmax[3];
	uint32_t params;		// bit31: leaf flag; low bits: triangle index or right-child index
	// Orientation of the emitters underneath this node, as a bounding cone -
	// axis, plus the half-angle that contains all their normals. Without it a
	// light pointing away from the shading point scores exactly as highly as
	// one pointing at it, and takes the sample. Conty Estevez & Kulla, HPG
	// 2018, "Importance Sampling of Many Lights with Adaptive Tree Splitting".
	float axis[3];
	float cosThetaO;		// cos of the half-angle bounding the normals
	float emitTwoSided;		// 1 when anything below emits in every direction
	float pad[3];
};

class D3D12Raytracer
{
public:
	D3D12Raytracer(D3D12RenderDevice* device) : mDevice(device) {}

	// Unsaved edits are written out when the renderer goes away.
	//
	// The autosave runs from BeginFrame and deliberately waits two seconds
	// after the last change so dragging a slider writes once instead of every
	// frame - but nothing flushed on the way out, so those last two seconds
	// went in the bin, and quitting straight after an edit lost it. Anything
	// that ends the process without running frames again has to force it.
	~D3D12Raytracer() { FlushOverrides(true); }

	bool Init();				// lazy; false = inline RT unavailable
	bool Available() const { return mAvailable; }

	// capture
	void BeginFrame();
	void SetSceneViewpoint(const HWViewpointUniforms& vp);
	bool HasSceneViewpoint() const { return mHasViewpoint; }
	void SetSkyTexture(int srvSlot, FTexture* tex);
	void SetSkyBox(class FSkyBox* box, float turn);	// the High Resolution Pack's skies: six pictures around the viewer
	// Size in texels of the original tile of the next CaptureDraw (tri-planar mapping).
	float mDrawTileSize[2] = { 64.0f, 64.0f };
	void CaptureDraw(const void* vertices, size_t stride, size_t posOffset, size_t uvOffset,
		int dt, int first, int count, const RTCaptureMaterial& material, uint32_t shadeColor,
		const char* materialName, const float* drawNormal, bool isSpriteDraw,
		bool isViewOwnedSprite, uint32_t surfaceId, const char* spriteClass, const void* spriteOwner,
		// A posed model: one normal per vertex of the draw, and which of its
		// triangles may emit (null = all).
		const uint32_t* modelNormals = nullptr, const uint8_t* modelEmitters = nullptr, bool hudModel = false);
	// Build parallax-sky surfaces (sky-flagged walls/ceilings/floors) enter
	// the BVH as dedicated sky triangles: they seal the map - Build levels
	// place unrelated rooms behind them in world space - and rays hitting
	// them shade as (unoccluded) sky.
	void CaptureSkyTriangle(const float* p0, const float* p1, const float* p2);
	uint32_t CapturedTriangles() const { return mNumTriangles; }
	unsigned DlssEvaluations() const { return mDLSS ? mDLSS->Evaluations() : 0; }
	unsigned DlssResets() const { return mDLSS ? mDLSS->Resets() : 0; }
	uint32_t StillFrames() const { return mAccumCount; }
	// GPU milliseconds per stage (acceleration structures, path tracing,
	// Ray Reconstruction, tone map + composite) and the time between frames.
	const float* GpuStageMs() const { return mGpuStageMs; }
	float FrameMs() const { return mFrameMs; }
	// CPU milliseconds: scene walk + capture, inside CaptureDraw, preparing
	// the frame, the light tree, acceleration structures, frame constants.
	const float* CpuStageMs() const { return mCpuStageMs; }
	uint32_t EmissiveTriangles() const { return (uint32_t)mEmissiveTris.size(); }
	uint32_t LightNodes() const { return (uint32_t)mLightNodes.size(); }

	// ---- in-game editor (M6) ----
	bool EditorActive() const;		// backed by the d3d12_rt_editor cvar
	const FString& PickedMaterialName() const;	// first selection, or hover as fallback
	const FString& HoverName() const { return mPickedName; }
	const std::vector<FString>& Selections() const { return mSelected; }
	bool IsSelected(const char* name) const;
	// additive (Shift) toggles membership; otherwise replaces the selection
	void Select(const char* name, bool additive);
	void SetSelectedName(const char* name);		// "" clears; single selection
	void SetPickPixel(int x, int y) { mPickX = x; mPickY = y; }		// window coords, -1 = crosshair
	int GetHighlightFor(const char* name) const;	// 0 none, 1 hover, 2 selected
	// Applies any stored override onto a capture material (called per draw).
	void ApplyMaterialOverride(const char* name, RTCaptureMaterial& material, int whiteSlot);
	// Sky sampled by brightness rather than by area. See BuildSkyDistribution.
	static const int kSkyDistW = 512;
	static const int kSkyDistH = 256;
	void BuildSkyDistribution(const float* rgbBottomUp, int w, int h);

	// Static world caching. See D3D12Raytracer::BeginFrame.
	bool StaticWorldValid();
	void StaticWorldCaptured();
	void InvalidateStaticWorld() { mStaticValid = false; }
	uint32_t StaticInvalidations() const { return mStaticInvalidations; }
	uint32_t StaticTriangles() const { return mStaticTriangles; }

	RTXMaterialOverride* GetOverride(const char* name, bool create);

	// Undo. Every edit goes through GetOverride(create) or RemoveOverride, which
	// note the key's state before its first change in the open gesture; the
	// gesture closes (EndEditGesture) once no control is held, and becomes one
	// step: a whole slider drag, a preset on many surfaces, one command.
	void EndEditGesture();
	void SetGestureLabel(const char* label) { mGestureLabel = label; }
	bool Undo();
	bool Redo();
	int UndoSteps() const { return (int)mUndoPos; }
	int RedoSteps() const { return (int)(mUndo.size() - mUndoPos); }
	const FString& StepLabel(int i) const { return mUndo[i].label; }	// 0 = oldest
	int StepCount() const { return (int)mUndo.size(); }
	void GoToStep(int done);		// undo or redo until this many steps are done
	RTXOverrideSnapshot Snapshot(const std::vector<std::string>& keys) const;
	void Restore(const RTXOverrideSnapshot& s);		// not recorded
	void SetUndoSuspended(bool s) { mUndoSuspended = s; }

	// Polygons and their textures. A polygon's own override holds the groups
	// set on it (hasPBR: the surface response, hasEmissive: emission); the rest
	// it takes from its texture. Known for polygons that have an override or
	// are selected, and (editor only) how many polygons each texture covers.
	const char* TextureOfKey(const char* key) const;
	int SurfacesUsingTexture(const char* tex) const;
	std::vector<std::string> OwnSurfacesOf(const char* tex) const;	// polygons of tex with an override
	// Drops from polygon overrides whatever only repeats their texture.
	int SlimSurfaceOverrides();
	// "All with this texture": every polygon of it is highlighted as selected.
	void SetScopeTexture(const char* tex) { mScopeTexture = tex ? tex : ""; }

	// Unsaved edits are written out on their own, shortly after the last one,
	// and on level change and shutdown. See TouchOverrides.
	void TouchOverrides();
	void FlushOverrides(bool force = false);
	// Scoped "this is a load, not an edit" - creating entries while it is in
	// scope does not count as unsaved work.
	struct OverrideLoadGuard
	{
		D3D12Raytracer* rt; bool prev;
		OverrideLoadGuard(D3D12Raytracer* r) : rt(r), prev(r->mLoadingOverrides) { r->mLoadingOverrides = true; }
		~OverrideLoadGuard() { rt->mLoadingOverrides = prev; }
	};
	// Authoring rules, and the expansion that turns them into overrides.
	std::vector<RTXMaterialPattern>& Patterns() { return mPatterns; }
	void ExpandPatterns();
	const std::unordered_map<std::string, RTXMaterialOverride>& Overrides() const { return mOverrides; }
	// A surface is addressed by a name like "@E1L1:w1234.2", so per-polygon
	// edits share the same store, files and editor as per-texture ones.
	static FString SurfaceKeyName(uint32_t surfaceId);
	static FString DescribeSurfaceKey(const char* key);
	uint32_t PickedSurfaceId() const { return mPickedSurface; }
	const char* ClassOfMaterial(const char* name) const
	{
		auto it = mSpriteClassOf.find(name ? name : "");
		return it == mSpriteClassOf.end() ? "" : it->second.c_str();
	}
	const char* TextureOfSurface(const char* key) const
	{
		auto it = mSelectedSurfaceTex.find(key ? key : "");
		return it == mSelectedSurfaceTex.end() ? "" : it->second.c_str();
	}
	void RefreshOverriddenSurfaces();
	void RemoveOverride(const char* name);
	void SaveOverrides();
	unsigned DumpOverrides(FILE* f) const;	// current state, for the external editor
	// The slot a full-surface emitter is pointed at. If this is negative,
	// nothing can be made to emit that way.
	int WhiteSlotForEditor() const;
	// Distinct material names captured this frame, for diffing what a game
	// event adds to the scene.
	std::vector<FString> CapturedMaterialNames() const
	{
		std::vector<FString> out;
		std::unordered_set<std::string> seen;
		for (const auto& n : mMaterialNames)
			if (seen.insert(n.GetChars()).second) out.push_back(n);
		return out;
	}
	void LoadOverrides();
	void DumpEmitters();		// rtx/emitters.txt: what is actually in the light tree
	void RequestEmitterDump() { mDumpEmittersPending = true; }
	void DrawEditorOverlay();
	const std::vector<RTLightListEntry>& LightList() const { return mLightList; }
	// What every emitter delivers at the crosshair, and what stopped the
	// ones that deliver nothing.
	const std::vector<RTProbeResult>& ProbeResults() const { return mProbe; }
	// Emitters the probe could not record. A short list has to be readable as
	// "it ran out of room" rather than "the scene has no more lights".
	// "What lights this point" measures a point you click, held in world space
	// so the answer keeps describing the same place while the camera moves.
	bool ArmProbePick() { mProbePickArmed = true; return mHoverHasPoint; }
	bool ProbePickArmed() const { return mProbePickArmed; }
	bool ProbeAnchored() const { return mProbeAnchorValid; }
	const float* ProbeAnchorPos() const { return mProbeAnchorPos; }
	void ClearProbeAnchor() { mProbeAnchorValid = false; mProbePickArmed = false; }
	// Set the measured point from outside, so a test can hold one point and
	// move the camera without a human clicking between every reading.
	void SetProbeAnchor(float x, float y, float z, float nx, float ny, float nz)
	{
		mProbeAnchorPos[0] = x; mProbeAnchorPos[1] = y; mProbeAnchorPos[2] = z;
		mProbeAnchorNormal[0] = nx; mProbeAnchorNormal[1] = ny; mProbeAnchorNormal[2] = nz;
		mProbeAnchorAlbedo[0] = mProbeAnchorAlbedo[1] = mProbeAnchorAlbedo[2] = 0.5f;
		mProbeAnchorValid = true; mProbePickArmed = false;
	}
	const float* HoverPos() const { return mHoverPos; }
	const float* HoverNormal() const { return mHoverNormal; }
	bool HoverHasPoint() const { return mHoverHasPoint; }
	// Called on a click in the view; latches the point if the button armed it.
	bool TakeProbePick()
	{
		if (!mProbePickArmed || !mHoverHasPoint) return false;
		for (int i = 0; i < 3; i++)
		{
			mProbeAnchorPos[i] = mHoverPos[i];
			mProbeAnchorNormal[i] = mHoverNormal[i];
			mProbeAnchorAlbedo[i] = mHoverAlbedo[i];
		}
		mProbeAnchorValid = true;
		mProbePickArmed = false;
		return true;
	}
	unsigned ProbeMissed() const { return mProbeMissed; }
	// The camera in the space the captured vertices live in, which is not the
	// game's own coordinate space. Reported so the two can be related.
	const float* CameraWorld() const { return mCameraWorld; }
	// Emitters with no area. They light nothing, but a silent omission
	// looks like a lost light, so they are reported rather than dropped.
	unsigned ProbeDegenerate() const { return mProbeDegenerate; }
	// Light reaching the probed point that the emitter list does not account
	// for. Without these the panel can read steady while what actually changed
	// was the sky or the bounce.
	float ProbeSky() const { return mProbeSky; }
	float ProbeIndirect() const { return mProbeIndirect; }
	RTMaterialDebug DebugForMaterial(const char* name) const;

	// render: builds AS, dispatches the path tracer and composites into the
	// current render target. Returns false if there was nothing to render.
	bool DispatchAndComposite();

	void PrintStats();

private:
	bool CompileShaders();
	void EnsureGeometryCapacity(uint32_t vertices);
	void EnsureResourceBuffer(Microsoft::WRL::ComPtr<ID3D12Resource>& buffer, UINT64& capacity, UINT64 needed,
		D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags);
	void EnsureOutputTextures(int renderW, int renderH, int targetW, int targetH);
	void BuildAccelerationStructure();

	D3D12RenderDevice* mDevice = nullptr;
	bool mAvailable = false;
	bool mInitTried = false;

	Microsoft::WRL::ComPtr<ID3D12Device5> mDevice5;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> mComputeRootSig;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> mComputePSO;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> mTonemapPSO;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> mBlitPSO;

	// capture buffers (persistently mapped upload heaps)
	Microsoft::WRL::ComPtr<ID3D12Resource> mPositions;		// float3 per vertex
	Microsoft::WRL::ComPtr<ID3D12Resource> mAttrs;			// RTAttr per vertex (uv + packed shade)
	Microsoft::WRL::ComPtr<ID3D12Resource> mTriMats;		// uint per triangle
	// Two sets, one per frame slot (frames in flight): the GPU reads one while
	// the CPU fills the other. mPositions/mPositionsMap etc. are this frame's.
	// Writes that must outlive the frame (the resident displacement region)
	// are replayed into the other set when it next comes up (mRegionOps).
	Microsoft::WRL::ComPtr<ID3D12Resource> mPosSet[2], mAttrSet[2], mTriSet[2];
	uint8_t* mPosMapSet[2] = {};
	uint8_t* mAttrMapSet[2] = {};
	uint8_t* mTriMapSet[2] = {};
	int mGeomSlot = 0;
	int mStaticSet = -1;		// the geometry set the static-world prefix was captured into
	struct RTRegionOp { uint64_t key; uint32_t first, tris; bool zero; };
	std::vector<RTRegionOp> mRegionOps[2];
	void UseGeometrySet(int slot);
	uint8_t* mPositionsMap = nullptr;
	uint8_t* mAttrsMap = nullptr;
	uint8_t* mTriMatsMap = nullptr;
	uint32_t mVertexCapacity = 0;
	uint32_t mNumVertices = 0;
	uint32_t mNumTriangles = 0;

	std::vector<RTCaptureMaterial> mMaterials;
	std::vector<FString> mMaterialNames;		// parallel to mMaterials, for picking/overrides
	std::vector<uint8_t> mMaterialViewOwned;	// parallel to mMaterials; see CaptureDraw
	std::vector<uint32_t> mTriSurface;		// which map surface each triangle belongs to
	std::vector<uint32_t> mPrevTriSurface;	// last frame's copy, for resolving a pick
	const uint32_t* mPrevTriMat = nullptr;	// last frame's material index per triangle (its geometry set, still mapped)
	uint32_t mPrevTriCount = 0;
	std::unordered_set<uint32_t> mOverriddenSurfaces;	// ids that have an override
	// "@MAP:#00217": a texture's setting on this level only (texture -> that key).
	std::unordered_map<std::string, std::string> mMapTexOverrides;
	// Which texture each selected surface is made of. A surface key names a
	// polygon, not a material, so this is the only place the two meet.
	std::unordered_map<std::string, std::string> mSelectedSurfaceTex;
	// Actor class behind each captured sprite material, for the editor panel.
	std::unordered_map<std::string, std::string> mSpriteClassOf;
	// Texture of every polygon that has an override, as captured (any frame).
	std::unordered_map<std::string, std::string> mOverriddenSurfaceTex;
	// Editor only: the polygons each texture covers, this frame and the last.
	std::unordered_map<std::string, std::unordered_set<uint32_t>> mTexSurfaces, mTexSurfacesBuild;
	FString mScopeTexture;
	bool mSlimPending = true;		// once per level, when polygon textures are known
	struct RTXUndoStep { FString label; RTXOverrideSnapshot before, after; };
	std::vector<RTXUndoStep> mUndo;
	size_t mUndoPos = 0;
	RTXOverrideSnapshot mGestureBefore;
	std::unordered_set<std::string> mGestureKeys;
	FString mGestureLabel;
	bool mUndoSuspended = false;
	void NoteEdit(const char* key);
	std::vector<RTXMaterialPattern> mPatterns;
	std::vector<uint32_t> mEmissiveTris;
	bool mDumpEmittersPending = false;	// rtx_dumpemitters, serviced inside the frame
	int mSkyMatIndex = -1;						// per-frame material for sky triangles

	// emissive persistence + sprite shadow proxies + editor light list
	std::unordered_map<uint64_t, RTEmissiveCacheEntry> mEmissiveCache;
	std::unordered_set<uint64_t> mFrameEmissiveKeys;
	const void* mCacheLevel = nullptr;			// MapRecord identity; cache clears on change
	struct ShadowTri { float pos[9]; float uv[6]; uint32_t shade; uint32_t matIndex; };
	std::vector<ShadowTri> mShadowTris;
	uint32_t mStaticVertices = 0;		// the level's walls and flats, kept
	uint32_t mStaticTriangles = 0;		// across frames - see BeginFrame
	uint32_t mStaticMaterials = 0;
	uint64_t mStaticHash = 0;
	bool mStaticValid = false;
	bool mStaticDirtyForBlas = true;
	uint32_t mStaticInvalidations = 0;	// how often the level actually moves
	uint32_t mMainTriangles = 0;				// triangles visible to primary rays
	std::vector<RTLightListEntry> mLightList;
	bool mOverridesDirty = false;
	bool mLoadingOverrides = false;
	uint64_t mOverridesTouched = 0;
	std::vector<float> mSkyCondCdf;
	std::vector<float> mSkyMarginalCdf;
	float mSkyDistIntegral = 0.0f;
	bool mSkyDistValid = false;
	Microsoft::WRL::ComPtr<ID3D12Resource> mSkyCondGPU;
	Microsoft::WRL::ComPtr<ID3D12Resource> mSkyMargGPU;
	std::vector<RTProbeResult> mProbe;
	bool mProbePickArmed = false;
	bool mProbeAnchorValid = false;
	bool mHoverHasPoint = false;
	float mProbeAnchorPos[3] = { 0, 0, 0 };
	float mProbeAnchorNormal[3] = { 0, 1, 0 };
	float mProbeAnchorAlbedo[3] = { 1, 1, 1 };
	float mHoverPos[3] = { 0, 0, 0 };
	float mHoverNormal[3] = { 0, 1, 0 };
	float mHoverAlbedo[3] = { 1, 1, 1 };
	unsigned mProbeMissed = 0;
	unsigned mProbeDegenerate = 0;
	float mProbeSky = 0.0f;
	float mProbeIndirect = 0.0f;
	void InjectCachedEmissives();
	void AppendShadowProxies();
	void AppendPlayerShadow();
	void BuildLightListForEditor();
	std::vector<RTLightNode> mLightNodes;
	// One per frame slot: the GPU may still read the previous frame's while
	// this frame's are written (frames in flight).
	Microsoft::WRL::ComPtr<ID3D12Resource> mMaterialsGPU[2];
	Microsoft::WRL::ComPtr<ID3D12Resource> mLightTreeGPU[2];
	UINT64 mMaterialsCapacity[2] = {};
	UINT64 mLightTreeCapacity[2] = {};
	void* mMaterialsMap[2] = {};
	void* mLightTreeMap[2] = {};
	// The geometry set the GPU reads this frame (= this frame's upload set).
	Microsoft::WRL::ComPtr<ID3D12Resource> mPositionsGPU, mAttrsGPU, mTriMatsGPU;
	void UploadGeometry();

	void BuildLightTree();
	uint32_t BuildLightNode(std::vector<uint32_t>& items, size_t begin, size_t end);
	// The emitters the light tree is built over, copied out of the mapped
	// buffers once. Those are upload heaps: reading them from the CPU
	// bypasses the cache, and the build reads every emitter at every level
	// of the tree - 40 ms a frame in Spaceport, more than everything else.
	// All 4-byte fields, no padding: compared with memcmp to reuse last frame's tree.
	struct RTLightBuildTri { float p[9]; float centroid[3]; uint32_t tri; uint32_t packed; float power; float n[3]; uint32_t twoSided; uint32_t hasNormal; };
	std::vector<RTLightBuildTri> mLightBuild, mLightBuildPrev;
	std::vector<uint32_t> mLightBuildOrder;
public:
	// Height maps made from textures' own brightness, for displacement.
	// Level 0 is the full map; the rest are 2x2 averages of the one before,
	// so a coarse grid can read a height smoothed to its own spacing.
	struct RTHeightLevel { int w = 0, h = 0; std::vector<float> v; };
	struct RTHeightMap { int w = 0, h = 0; std::vector<float> v; std::vector<RTHeightLevel> mips; };
private:
	std::unordered_map<std::string, RTHeightMap> mHeightMaps;
	const RTHeightMap* HeightMapFor(const char* name);
	bool HeightFromNormalMap(class FGameTexture* rep, RTHeightMap& hm);
	// Flat sprites (buttons, signs) seen this frame and the last: a displaced
	// surface stays flat under them, or its relief would bury them.
	struct RTDecalQuad { float c0[3], e1[3], e2[3], n[3], bmin[3], bmax[3]; };
	std::vector<RTDecalQuad> mDecals, mDecalsPrev;
	// Displaced geometry from earlier frames, by a hash of everything it was
	// made from: cutting the level up again every frame cost ~45 ms of CPU.
	struct RTDisplaced
	{
		std::vector<float> pos, uv, nrm;
		std::vector<uint32_t> facing;		// RT_TRIMAT_FLIP etc. per triangle
		bool smooth = false;
		uint32_t shade = 0;
		uint64_t checksum = 0;				// its share of mGeomChecksum
		uint32_t lastUse = 0;
		uint32_t drawnFrame = 0;			// last frame a draw used its resident copy
		uint32_t regionFirst = UINT32_MAX;	// first triangle in the resident region, or none
		bool plain = false;					// a flat world surface, not a displaced one: cheap to make again
		// What a draw of it last wrote besides the geometry, so ReplayItem can
		// write it again without the draw.
		bool replayable = false, emissive = false;
		uint32_t surfaceId = 0;
		RTCaptureMaterial mat = {};
		FString matName;
	};
	std::unordered_map<uint64_t, RTDisplaced> mDisplaceCache;
	uint32_t mCaptureFrame = 0;
	// Per surface: how many frames in a row its displacement key changed (animated).
	struct RTDisplaceAnim { uint64_t key = 0; uint32_t frame = 0; int changes = 0; };
	std::unordered_map<uint32_t, RTDisplaceAnim> mDisplaceAnim;
	// The resident region: displaced geometry kept at the start of the scene
	// buffers across frames, written once. A draw that finds its geometry
	// there only writes its material per triangle - a few bytes instead of
	// ~150 per triangle - so 300k displaced triangles stop costing the CPU
	// tens of milliseconds a frame.
	uint32_t mRegionTris = 0;
	std::vector<std::pair<uint32_t, uint32_t>> mRegionFree;	// (first, count) holes
	std::vector<uint64_t> mRegionPending;		// drawn last frame, not resident yet
	// What is in the region, so the end of a frame looks at those and not at
	// every cache entry: entries pile up for surfaces that change every frame
	// (scrolling, panning), and walking all of them was 13-23 ms a frame.
	std::vector<std::pair<uint64_t, RTDisplaced*>> mRegionResident;
	// Walls and planes the engine drew (hw_surfaceid.h, RTXItemKey), with the
	// resident surfaces each one's draws gave, so the next frame can reuse
	// them without drawing. Valid only frame to frame: an item not drawn or
	// reused last frame is drawn again.
	struct RTItem { uint32_t frame = 0, eraseGen = 0; bool ok = true; std::vector<uint64_t> recs; std::vector<RTDisplaced*> ptrs; };
	uint32_t mDisplaceEraseGen = 1;		// bumped when cache entries are erased: item pointers are checked again
	std::unordered_map<uint64_t, RTItem> mItems;
	uint64_t mItemEpoch = 0;
	bool mItemsOn = false;
	std::vector<RTDisplaced*> mReplayScratch;
	void UpdateItemEpoch();
public:
	bool ItemsOn() const { return mItemsOn; }
	uint64_t MaterialEpoch() const { return mItemEpoch; }
	bool ReplayItem(uint64_t key);
private:
	void PlaceDisplacedRegion();
	void FinishDisplacedRegion();
	void WriteRegionEntry(RTDisplaced& e, uint32_t first, uint64_t key);
	// The region's acceleration structure (kRegionChunk triangles per entry,
	// in practice one), built only when its geometry changed. Rebuilt with the
	// rest every frame, a million displaced triangles (E1L5) cost the GPU
	// 15-22 ms a frame.
	struct RTRegionBlas { Microsoft::WRL::ComPtr<ID3D12Resource> blas; UINT64 capacity = 0; uint32_t builtTris = 0; bool dirty = true; };
	std::vector<RTRegionBlas> mRegionBlas;
	bool mRegionReplaying = false;		// replaying the other set's writes: not a change
	void MarkRegionDirty(uint32_t first, uint32_t tris);
	uint64_t mGeomChecksum = 0;		// this frame's captured vertices, hashed as they arrive
	uint64_t mWorldChecksum = 0;	// the walls' and planes' share of it (state.json world_cache)
public:
	// What the world cache did in the last frame (state.json "world_cache").
	struct RTCacheStats { uint64_t worldChecksum = 0; uint32_t itemsReplayed = 0, recsReplayed = 0, draws = 0, spriteDraws = 0, modelDraws = 0, spriteTris = 0, modelTris = 0, worldTris = 0, otherTris = 0, emissiveSprite = 0, emissiveModel = 0, emissiveWorld = 0, cacheable = 0, resident = 0, replay = 0, fresh = 0, freed = 0, placed = 0, repacks = 0; double finishMs = 0, placeMs = 0; };
	RTCacheStats mCacheStats, mCacheStatsLast;
	size_t CacheEntries() const { return mDisplaceCache.size(); }
	uint32_t CaptureFrame() const { return mCaptureFrame; }
	uint32_t RegionTris() const { return mRegionTris; }
	uint32_t RegionHoles() const { uint32_t h = 0; for (auto& f : mRegionFree) h += f.second; return h; }
private:

	// acceleration structures (default heap, pooled)
	Microsoft::WRL::ComPtr<ID3D12Resource> mBlas;
	Microsoft::WRL::ComPtr<ID3D12Resource> mBlasShadow;
	Microsoft::WRL::ComPtr<ID3D12Resource> mTlas;
	Microsoft::WRL::ComPtr<ID3D12Resource> mScratch;
	Microsoft::WRL::ComPtr<ID3D12Resource> mInstanceDesc;
	UINT64 mBlasCapacity = 0;
	UINT64 mBlasShadowCapacity = 0;
	UINT64 mTlasCapacity = 0;
	UINT64 mScratchCapacity = 0;
	void* mInstanceDescMap = nullptr;
	UINT mInstanceDescCapacity = 0;		// instances per frame slot

	// output + G-buffers. UAV slot order (contiguous, u0..u9):
	// out, accum, gbColor, gbAlbedo, gbSpec, gbNormals, gbRough, gbDepth, gbMotion, dlssOut
	Microsoft::WRL::ComPtr<ID3D12Resource> mOutput;			// RGBA8 LDR, target res, UAV <-> SRV
	Microsoft::WRL::ComPtr<ID3D12Resource> mAccum;			// RGBA32F, target res
	Microsoft::WRL::ComPtr<ID3D12Resource> mGBColor;		// RGBA16F noisy HDR, render res
	Microsoft::WRL::ComPtr<ID3D12Resource> mGBAlbedo;		// RGBA8, render res
	Microsoft::WRL::ComPtr<ID3D12Resource> mGBSpec;			// RGBA8, render res
	Microsoft::WRL::ComPtr<ID3D12Resource> mGBNormals;		// RGBA16F world space, render res
	Microsoft::WRL::ComPtr<ID3D12Resource> mGBRough;		// R8, render res
	Microsoft::WRL::ComPtr<ID3D12Resource> mGBDepth;		// R32F linear view depth, render res
	Microsoft::WRL::ComPtr<ID3D12Resource> mGBMotion;		// RG16F pixels, render res
	Microsoft::WRL::ComPtr<ID3D12Resource> mDlssOut;		// RGBA16F denoised HDR, target res
	Microsoft::WRL::ComPtr<ID3D12Resource> mOverlay;		// RGBA16F glow-only sprites (rain), render res, added after RR (u14)
	int mRenderWidth = 0;
	int mRenderHeight = 0;
	int mTargetWidth = 0;
	int mTargetHeight = 0;
	int mOutputUavSlot = -1;								// base of the 10 contiguous UAV slots
	int mOutputSrvSlot = -1;
	bool mOutputIsUavState = false;

	// DLSS Ray Reconstruction
	std::unique_ptr<D3D12DLSS> mDLSS;
	bool mDlssActive = false;
	float mStoredView[16] = {};
	float mStoredProj[16] = {};
	float mPrevVP[16] = {};
	float mPrevCameraPos[3] = {};
	bool mDlssHistoryCut = false;		// the map changed: nothing carries over
	double mLastFrameMs = 0;

	// Where each draw's vertices were in the frame before, so motion vectors can
	// describe what moved and not only the camera. See NoteDrawMotion.
	// A list sorted by key at the end of the frame, not a hash map: a node
	// allocated per draw was 6% of the frame.
	struct RTMotionDraw { uint64_t key; uint32_t first, count; };
	std::vector<RTMotionDraw> mMotionDraws, mMotionPrevDraws;
	std::vector<float> mMotionPos, mMotionPrevPos;
	void NoteDrawMotion(uint64_t key, uint32_t vertexFirst, uint32_t posFirst, struct RTAttrCPU* attrs = nullptr);
	bool mHavePrevVP = false;

	// per-frame state
	bool mHasViewpoint = false;
	float mCameraWorld[3] = {};		// camera position, capture-space components
	float mViewMatrix[16] = {};
	float mProjMatrix[16] = {};
	float mPrevViewProj[16] = {};
	uint32_t mAccumCount = 0;
	uint64_t mSceneChecksum = 0;		// order-independent; see DispatchAndComposite
	uint32_t mFrameIndex = 0;
	int mSkyTexSlot = -1;
	bool mSkyDumped = false;

	// optional equirect HDRI environment (rtx/sky.pfm next to the exe)
	void TryLoadSkyHDRI();
	Microsoft::WRL::ComPtr<ID3D12Resource> mSkyHdri;
	int mSkyHdriSlot = -1;
	bool mSkyHdriTried = false;
	FString mSkyHdriPath;			// the file mSkyHdri came from
	// Which sky picture this level uses, as a fingerprint of its pixels. The
	// shared rtx/sky.pfm was made for one particular picture - Duke's Los
	// Angeles skyline - and belongs only on levels that show it.
	FString mSkyBackgroundKey;
	FString mSkyKeyMap;				// the map the fingerprint was taken on
	class FSkyBox* mSkyBox = nullptr;	// this level's, or null; goes before any rtx/sky*.pfm
	float mSkyBoxTurn = 0;
	FString mSkyBoxMap;

	// ---- editor state ----
	std::unordered_map<std::string, RTXMaterialOverride> mOverrides;
	FString mPickedName;		// hover (continuous pick result)
	uint32_t mPickedSurface = 0;	// map surface under the crosshair
	FString mSurfaceMapLabel;	// map the surface lookup was built for
	std::vector<FString> mSelected;	// locked by LMB (Shift adds)
	int mPickX = -1;
	int mPickY = -1;
	Microsoft::WRL::ComPtr<ID3D12Resource> mPickBuffer;		// uint4, written by the shader at the crosshair pixel
	// ReSTIR direct lighting: this frame's chosen light per pixel and last
	// frame's, swapped each frame. Bitterli et al. 2020.
	Microsoft::WRL::ComPtr<ID3D12Resource> mReservoir[2];
	uint32_t mReservoirIndex = 0;
	bool mReservoirValid = false;
	FString mSkyHdriMap;			// which map the loaded sky belongs to
	Microsoft::WRL::ComPtr<ID3D12Resource> mProbeBuffer;	// per-light account at the crosshair
	Microsoft::WRL::ComPtr<ID3D12Resource> mProbeReadback;
	void* mProbeReadbackMap = nullptr;
	Microsoft::WRL::ComPtr<ID3D12QueryHeap> mTimerHeap;
	Microsoft::WRL::ComPtr<ID3D12Resource> mTimerReadback;
	const uint64_t* mTimerMap = nullptr;
	bool mTimerPending = false;
	float mGpuStageMs[4] = {};
	float mFrameMs = 0;
	float mCpuStageMs[6] = {};
	double mCpuMark = 0;
	double mCaptureDrawMs = 0;
	uint64_t mCaptureDrawTicks = 0, mTscMark = 0;
	double mDisplaceGenMs = 0;		// this frame's time cutting up new displaced surfaces (d3d12_rt_displace_budget)	// CaptureDraw's time in TSC ticks: the clock per draw was 2% of the frame
	double mLastDispatchMs = 0;
	Microsoft::WRL::ComPtr<ID3D12Resource> mPickReadback;
	void* mPickReadbackMap = nullptr;
	std::vector<FString> mPrevMaterialNames;				// names from the frame the readback belongs to
};
