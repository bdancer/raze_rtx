
#include <algorithm>

#include "d3d12_renderstate.h"
#include "d3d12_renderdevice.h"
#include "d3d12_buffers.h"
#include "d3d12_hwtexture.h"
#include "d3d12_shaders.h"
#include "d3d12_raytrace.h"
#include "d3d12_editor.h"

#include "renderstyle.h"
#include "flatvertices.h"
#include "hwrenderer/data/hw_viewpointbuffer.h"
#include "hwrenderer/data/hw_viewpointuniforms.h"
#include "hw_material.h"
#include "texturemanager.h"	// TexMan.mirrorTexture
#include "v_video.h"
#include "printf.h"
#include "c_cvars.h"
#include "palutil.h"
#include "palettecontainer.h"
#include <map>
#include <unordered_map>

EXTERN_CVAR(Int, d3d12_rt_auto_emissive)
EXTERN_CVAR(Float, d3d12_rt_screen_emissive)
EXTERN_CVAR(Float, d3d12_rt_glow_emissive)
EXTERN_CVAR(Float, d3d12_rt_sprite_emissive)
EXTERN_CVAR(Float, d3d12_rt_emissive)
EXTERN_CVAR(Bool, d3d12_rt_stable_emission)
D3D12RenderState::D3D12RenderState(D3D12RenderDevice* device) : mDevice(device)
{
	Reset();
}

bool D3D12RenderState::Apply(int dt)
{
	mDevice->EnsureFrameStarted();
	auto list = mDevice->GetCommandList();

	auto vertexBuffer = static_cast<D3D12VertexBuffer*>(mVertexBuffer);
	if (vertexBuffer == nullptr || vertexBuffer->GetFormatID() < 0)
		return false;

	// Blend state from the render style
	int srcblend = mRenderStyle.SrcAlpha % STYLEALPHA_MAX;
	int dstblend = mRenderStyle.DestAlpha % STYLEALPHA_MAX;
	int blendop = mRenderStyle.BlendOp & 15;
	if (blendop > 3)	// fuzz styles collapse to this fixed mode, like in GL
	{
		srcblend = STYLEALPHA_DstCol;
		dstblend = STYLEALPHA_InvSrc;
		blendop = STYLEOP_Add;
	}
	if (blendop == 0) blendop = STYLEOP_Add;

	D3D12PipelineKey key;
	key.vertexFormat = vertexBuffer->GetFormatID();
	key.topologyType = (dt == DT_Points) ? 0 : (dt == DT_Lines) ? 1 : 2;
	key.srcBlend = srcblend;
	key.dstBlend = dstblend;
	key.blendOp = blendop;
	key.stencilEnabled = mStencilEnabled;
	key.stencilOp = mStencilOp;
	key.colorMask = mColorMask;
	key.depthEnabled = mDepthTest;
	key.depthWriteOff = !mDepthWrite;
	key.depthFunc = mDepthFunc & 3;

	auto pso = mDevice->GetPipeline(key);
	if (!pso)
		return false;
	list->SetPipelineState(pso);

	static const D3D_PRIMITIVE_TOPOLOGY dt2topo[] =
	{
		D3D_PRIMITIVE_TOPOLOGY_POINTLIST,
		D3D_PRIMITIVE_TOPOLOGY_LINELIST,
		D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
		D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,	// fans are emulated as indexed lists
		D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP,
	};
	list->IASetPrimitiveTopology(dt2topo[dt]);

	// Vertex/index buffers
	size_t stride = vertexBuffer->GetStride();
	D3D12_VERTEX_BUFFER_VIEW vbv = {};
	vbv.BufferLocation = vertexBuffer->GetGPUAddress() + mVertexOffsets[0] * stride;
	vbv.SizeInBytes = (UINT)(vertexBuffer->GetAllocatedSize() - mVertexOffsets[0] * stride);
	vbv.StrideInBytes = (UINT)stride;
	list->IASetVertexBuffers(0, 1, &vbv);

	if (mIndexBuffer)
	{
		auto indexBuffer = static_cast<D3D12IndexBuffer*>(mIndexBuffer);
		D3D12_INDEX_BUFFER_VIEW ibv = {};
		ibv.BufferLocation = indexBuffer->GetGPUAddress();
		ibv.SizeInBytes = (UINT)indexBuffer->GetAllocatedSize();
		ibv.Format = DXGI_FORMAT_R32_UINT;
		list->IASetIndexBuffer(&ibv);
	}

	// Texture
	D3D12_CPU_DESCRIPTOR_HANDLE srv = mDevice->GetWhiteSRV();
	bool textured = mTextureEnabled && mMaterial.mMaterial != nullptr;
	if (textured)
	{
		MaterialLayerInfo* layer;
		auto base = static_cast<D3D12HardwareTexture*>(mMaterial.mMaterial->GetLayer(0, mMaterial.mTranslation, &layer));
		srv = base->GetSRV(layer->layerTexture, mMaterial.mTranslation, layer->scaleFlags);
	}
	list->SetGraphicsRootDescriptorTable(2, mDevice->BindSrvForDraw(srv));

	// Per-draw constants
	Draw2DConstants c = {};
	mModelMatrix.copy(c.modelMatrix);
	mTextureMatrix.copy(c.textureMatrix);
	memcpy(c.vertexColor, &mStreamData.uVertexColor.X, 4 * sizeof(float));
	memcpy(c.objectColor, &mStreamData.uObjectColor.r, 4 * sizeof(float));
	memcpy(c.addColor, &mStreamData.uAddColor.r, 4 * sizeof(float));
	memcpy(c.fogColor, &mStreamData.uFogColor.r, 4 * sizeof(float));
	c.desaturationFactor = mStreamData.uDesaturationFactor;
	c.alphaThreshold = mAlphaThreshold;
	c.screenFade = mStreamData.uDynLightColor.W;
	c.textureMode = GetTextureModeAndFlags(TM_NORMAL);
	if (c.textureMode == -1) c.textureMode = 0;

	c.flags = 0;
	if (textured) c.flags |= D2DF_TextureEnabled;
	if (mModelMatrixEnabled) c.flags |= D2DF_ModelMatrix;
	if (mTextureMatrixEnabled) c.flags |= D2DF_TextureMatrix;
	if (mFogEnabled == 2) c.flags |= D2DF_Fog2D;
	if (textured && mMaterial.mClampMode == CLAMP_NONE) c.flags |= D2DF_WrapSampler;

	list->SetGraphicsRootConstantBufferView(0, mDevice->AllocConstants(&c, sizeof(c)));
	if (mViewpointAddress)
		list->SetGraphicsRootConstantBufferView(1, mViewpointAddress);

	// Rasterizer dynamic state
	if (mViewportSet)
		list->RSSetViewports(1, &mViewport);
	if (mScissorSet)
	{
		list->RSSetScissorRects(1, &mScissor);
	}
	else
	{
		D3D12_RECT full = { 0, 0, mDevice->GetClientWidth(), mDevice->GetClientHeight() };
		list->RSSetScissorRects(1, &full);
	}

	list->OMSetStencilRef(screen->stencilValue + mStencilRefOffs);
	return true;
}

void D3D12RenderState::SetViewpointConstants(D3D12_GPU_VIRTUAL_ADDRESS address, const void* data)
{
	mViewpointAddress = address;
	mCurrentViewpointIsScene = false;
	mCurrentViewpointPerspective = false;
	if (!data || !mDevice->RTActive()) return;

	auto vp = static_cast<const HWViewpointUniforms*>(data);
	bool perspective = vp->mProjectionMatrix.get()[15] == 0.0f;
	mCurrentViewpointPerspective = perspective;
	if (perspective)
	{
		auto rt = mDevice->GetRaytracer();
		if (!rt->HasSceneViewpoint())
		{
			rt->SetSceneViewpoint(*vp);
			mSceneViewpointAddress = address;
		}
		mCurrentViewpointIsScene = (address == mSceneViewpointAddress);
	}
}

//==========================================================================
//
// RT scene capture: when path tracing is active, qualifying 3D draws are
// diverted into the raytracer's per-frame geometry instead of the raster
// pipeline. Returns true if the draw is handled (i.e. must not rasterize).
//
//==========================================================================

//==========================================================================
//
// Which triangles of a posed model can give off light: those with a lit
// texel of the emission mask at one of seven points - corners, edge
// midpoints, centre. Only they go into the light tree. A model of thousands
// of triangles with a few small lamps on it otherwise filled the tree with
// emitters that give off nothing, which cost both time and noise.
// Cached per surface and mask: an MD3's texture coordinates never change.
//
//==========================================================================

static const uint8_t* ModelEmitters(const void* surface, FTexture* mask, bool indexed,
	const uint8_t* verts, size_t stride, size_t uvOffset, int count)
{
	static std::map<std::pair<const void*, FTexture*>, std::vector<uint8_t>> cache;
	auto& flags = cache[{ surface, mask }];
	if ((int)flags.size() == count / 3) return flags.data();

	flags.assign(count / 3, 0);
	FTextureBuffer buf = mask->CreateTexBuffer(0, indexed ? CTF_Indexed : 0);
	if (!buf.mBuffer || buf.mWidth <= 0 || buf.mHeight <= 0) return flags.data();
	const uint8_t* remap = GPalette.GlobalBrightmap.Remap;
	auto lit = [&](float u, float v)
	{
		u -= floorf(u); v -= floorf(v);
		const int x = (std::min)((int)(u * buf.mWidth), buf.mWidth - 1), y = (std::min)((int)(v * buf.mHeight), buf.mHeight - 1);
		const size_t i = (size_t)y * buf.mWidth + x;
		if (indexed) return remap[buf.mBuffer[i]] == GPalette.WhiteIndex;
		const uint8_t* p = buf.mBuffer + i * 4;		// BGRA
		return (std::max)((std::max)(p[0], p[1]), p[2]) > 24;
	};
	for (int t = 0; t + 3 <= count; t += 3)
	{
		float uv[3][2];
		for (int k = 0; k < 3; k++) memcpy(uv[k], verts + (size_t)(t + k) * stride + uvOffset, 8);
		const float w[7][3] = { {1,0,0}, {0,1,0}, {0,0,1}, {.5f,.5f,0}, {0,.5f,.5f}, {.5f,0,.5f}, {1/3.f,1/3.f,1/3.f} };
		for (auto& b : w)
			if (lit(b[0] * uv[0][0] + b[1] * uv[1][0] + b[2] * uv[2][0], b[0] * uv[0][1] + b[1] * uv[1][1] + b[2] * uv[2][1]))
			{
				flags[t / 3] = 1;
				break;
			}
	}
	return flags.data();
}

bool D3D12RenderState::CaptureSceneDraw(int dt, int index, int count)
{
	// "3D scene draw" = any draw under a perspective viewpoint. (The sky
	// dome renders with depth test off, so depth state is not the gate.)
	if (!mCurrentViewpointPerspective || !mDevice->RTActive())
		return false;

	// Everything below is a 3D scene draw: the raster path is skipped and
	// the path tracer's composite replaces it.
	auto rt = mDevice->GetRaytracer();

	bool textured = mTextureEnabled && mMaterial.mMaterial != nullptr;

	if (mModelMatrixEnabled)
	{
		// The sky dome renders view-relative with a model matrix; remember
		// its texture for the miss shader. Models/voxels: not captured yet.
		if (textured)
		{
			MaterialLayerInfo* layer;
			auto base = static_cast<D3D12HardwareTexture*>(mMaterial.mMaterial->GetLayer(0, mMaterial.mTranslation, &layer));
			rt->SetSkyTexture(base->GetSrvSlot(layer->layerTexture, mMaterial.mTranslation, layer->scaleFlags), layer->layerTexture);
		}
		return true;
	}

	if (!mCurrentViewpointIsScene)
	{
		// The sky portal renders first, on its own rotation-only viewpoint;
		// its dome texture is the sky. (First candidate wins in SetSkyTexture.)
		if (textured && mSpecialEffect == EFF_NONE)
		{
			MaterialLayerInfo* layer;
			auto base = static_cast<D3D12HardwareTexture*>(mMaterial.mMaterial->GetLayer(0, mMaterial.mTranslation, &layer));
			rt->SetSkyTexture(base->GetSrvSlot(layer->layerTexture, mMaterial.mTranslation, layer->scaleFlags), layer->layerTexture);
		}
		return true;									// portal/mirror pass
	}
	if (mSpecialEffect != EFF_NONE) return true;		// portal stencils etc.
	if (mColorMask != 0xF) return true;					// masked-out passes
	if (!textured) return true;
	if (mStreamData.uVertexColor.W < 0.9f) return true;	// translucents: not traced yet
	if (dt != DT_Triangles && dt != DT_TriangleFan && dt != DT_TriangleStrip) return true;

	auto vb = static_cast<D3D12VertexBuffer*>(mVertexBuffer);
	if (!vb || vb->GetFormatID() < 0) return true;
	const auto& fmt = mDevice->GetVertexFormat(vb->GetFormatID());
	if (fmt.posOffset < 0 || fmt.uvOffset < 0) return true;

	MaterialLayerInfo* layer;
	auto base = static_cast<D3D12HardwareTexture*>(mMaterial.mMaterial->GetLayer(0, mMaterial.mTranslation, &layer));
	const int textureSlot = base->GetSrvSlot(layer->layerTexture, mMaterial.mTranslation, layer->scaleFlags);

	// What a draw's material resolves to depends only on its texture and a few
	// switches, and resolving it - names, replacement lookups, emission
	// averages, a string hash each - was a fifth of the capture, for every wall
	// of every frame. So it is kept per texture. Not for models (the editor's
	// overrides decide their emission here) and not while animations average
	// their emission over the frames seen so far.
	RTCaptureMaterial material;
	FGameTexture* tileSource = nullptr;
	FString matName;
	FTexture* modelMask = nullptr;		// what a model's emission comes from
	bool modelMaskIndexed = false;
	struct MatKey { const void* mat; int translation, flags, slot, gen; uint8_t bright, sprite, pad[2]; float cv[5]; };
	struct MatKeyHash { size_t operator()(const MatKey& k) const { uint64_t h = 1469598103934665603ull; auto p = (const uint8_t*)&k; for (size_t i = 0; i < sizeof k; i++) h = (h ^ p[i]) * 1099511628211ull; return (size_t)h; } };
	struct MatKeyEq { bool operator()(const MatKey& a, const MatKey& b) const { return memcmp(&a, &b, sizeof a) == 0; } };
	struct MatCached { RTCaptureMaterial material; FGameTexture* tileSource; FString matName; };
	static std::unordered_map<MatKey, MatCached, MatKeyHash, MatKeyEq> matCache;
	extern int RTXMaterialGeneration;
	MatKey key;
	memset(&key, 0, sizeof key);
	key.mat = mMaterial.mMaterial; key.translation = mMaterial.mTranslation; key.flags = mTextureModeFlags; key.slot = textureSlot;
	key.gen = RTXMaterialGeneration; key.bright = mBrightmapEnabled; key.sprite = mSpriteDraw != 0;
	key.cv[0] = d3d12_rt_glow_emissive; key.cv[1] = d3d12_rt_emissive; key.cv[2] = d3d12_rt_sprite_emissive;
	key.cv[3] = d3d12_rt_screen_emissive; key.cv[4] = (float)d3d12_rt_auto_emissive;
	const bool cacheable = !mModelDraw && !d3d12_rt_stable_emission;
	auto hit = cacheable ? matCache.find(key) : matCache.end();
	if (hit != matCache.end())
	{
		material = hit->second.material;
		tileSource = hit->second.tileSource;
		matName = hit->second.matName;
	}
	else
	{
	material.textureSlot = textureSlot;
	material.brightSlot = -1;
	material.emissiveTint = 0xFFFFFFFFu;
	material.emissiveScale = 1.0f;
	material.metallic = 0.0f;
	material.roughness = 1.0f;
	material.surfaceSet = 0.0f;		// diffuse until the editor says otherwise
	material.lightTransmit = 0.0f;	// blocks light until marked otherwise
	material.glowScale = 0.0f;
	material.reflection = 0.0f;
	material.ior = 1.5f;
	material.ripples = 0.0f;
	material.puddles = 0.0f;
	material.ssActive = 0.0f;		// legacy shading until an override asks for Standard Surface
	// The averaged emission of THIS material, always - not only when the
	// engine supplies a brightmap layer.
	//
	// It used to default to white and only be computed in the brightmap
	// branches below, so every emitter authored in the editor - which takes
	// its emission from an override rather than a brightmap - kept the
	// default and gave off flat white at full strength. The texture it was
	// drawn with was ignored entirely.
	{
		extern void RTXMeanEmission(FTexture*, FTexture*, float[3]);
		MaterialLayerInfo* meanLayer;
		mMaterial.mMaterial->GetLayer(0, mMaterial.mTranslation, &meanLayer);
		RTXMeanEmission(meanLayer->layerTexture, nullptr, material.meanEmission);
		// Kept as well as used: the brightmap branches below overwrite
		// meanEmission, and an override that makes the whole surface emit
		// needs the base texture's own average back. See RTCaptureMaterial.
		for (int i = 0; i < 3; i++) material.meanBase[i] = material.meanEmission[i];
		material.randomTile = 0.0f;
	}

	// A TV screen lights the room with its picture: every texel emits, and
	// meanEmission keeps the base texture's average from above, which is what
	// a fully emitting surface gives off.
	extern bool RTXIsScreenTexture(int);
	extern int RTXTileTextureOfReplacement(FGameTexture*);
	// With the High Resolution Pack the material is the pack's picture; what it
	// is - a screen, a lamp, "#01169" - belongs to the tile it replaces.
	tileSource = mMaterial.mMaterial->Source();
	if (const int tileIndex = RTXTileTextureOfReplacement(tileSource); tileIndex >= 0)
		tileSource = TexMan.GameByIndex(tileIndex);
	// A model is drawn with its skin, but it is the tile it stands in for.
	if (mModelDraw && mModelDraw->tile) tileSource = mModelDraw->tile;
	const auto screenSource = tileSource;
	// Screens and glow maps carry ABSOLUTE strengths. The capture multiplies a
	// sprite's emission by the sprite budget (d3d12_rt_sprite_emissive) and
	// every emission by d3d12_rt_emissive, so both are divided out here -
	// without that a glowing button, being a sprite, came out 500x too bright.
	const float absoluteDivisor = (std::max)((float)d3d12_rt_emissive, 1e-6f)
		* (mSpriteDraw ? (std::max)((float)d3d12_rt_sprite_emissive, 1e-6f) / (std::max)((float)d3d12_rt_emissive, 1e-6f) : 1.0f);
	// editor overrides/highlights are applied inside CaptureDraw, keyed on
	// the game texture's ANIMATION BASE name so edits cover whole animations
	matName = tileSource ? RTXCanonicalMaterialName(tileSource->GetName().GetChars()) : FString();
	// An emission texture (rtx/emission/) states outright what this material
	// gives off, so it comes before everything that infers it, and is scaled
	// like a glow map, which is what it replaces. Not on models: a skin has its
	// own uv layout, which a texture made for the tile does not match.
	if (!mModelDraw)
	{
		extern int RTXEmissionTextureSlot(const char*, FTexture*, float[3]);
		MaterialLayerInfo* baseLayer;
		mMaterial.mMaterial->GetLayer(0, mMaterial.mTranslation, &baseLayer);
		material.brightSlot = RTXEmissionTextureSlot(matName.GetChars(), baseLayer->layerTexture, material.meanEmission);
		if (material.brightSlot >= 0) material.emissiveScale = d3d12_rt_glow_emissive / absoluteDivisor;
	}
	if (material.brightSlot < 0 && screenSource && d3d12_rt_screen_emissive > 0 && RTXIsScreenTexture(screenSource->GetID().GetIndex()))
	{
		material.brightSlot = mDevice->GetWhiteSrvSlot();
		material.emissiveScale = d3d12_rt_screen_emissive / absoluteDivisor;
	}
	// Where the brightmap and glow layers sit. FMaterial puts the normal and
	// specular maps (or the four PBR maps) straight after the picture, so with
	// the High Resolution Pack loaded layer 1 is a normal map, not a brightmap
	// - reading it as one made the normal map the emission mask.
	FGameTexture* layerSource = mMaterial.mMaterial->Source();
	int extraLayers = 0;
	if (layerSource && layerSource->GetNormalmap() && layerSource->GetSpecularmap()) extraLayers = 2;
	else if (layerSource && layerSource->GetNormalmap() && layerSource->GetMetallic() && layerSource->GetRoughness()
		&& layerSource->GetAmbientOcclusion()) extraLayers = 4;
	const int brightLayer = 1 + extraLayers, glowLayer = 3 + extraLayers;

	if (material.brightSlot >= 0)
	{
		// an emission texture or a screen, above
	}
	// A model's glow skin is its brightmap. Nothing else on a model emits on
	// its own: the skins are true-colour art, and quantising them to find
	// "fullbright" palette entries would light random specks on every monster.
	else if (mModelDraw && mModelDraw->glow && d3d12_rt_glow_emissive > 0)
	{
		if (auto glowMat = FMaterial::ValidateTexture(mModelDraw->glow, 0, true))
		{
			auto glow = static_cast<D3D12HardwareTexture*>(glowMat->GetLayer(0, 0, &layer));
			material.brightSlot = glow->GetSrvSlot(layer->layerTexture, 0, layer->scaleFlags);
			material.emissiveScale = d3d12_rt_glow_emissive / absoluteDivisor;
			extern void RTXMeanEmission(FTexture*, FTexture*, float[3]);
			MaterialLayerInfo* baseLayer;
			mMaterial.mMaterial->GetLayer(0, mMaterial.mTranslation, &baseLayer);
			RTXMeanEmission(baseLayer->layerTexture, layer->layerTexture, material.meanEmission);
			modelMask = layer->layerTexture;
		}
	}
	// ...unless the editor made the tile it replaces emit (an exit sign, a
	// lamp): then the skin's own bright texels are the mask, as on the sprite.
	else if (mModelDraw)
	{
		const auto ov = tileSource ? rt->Overrides().find(RTXCanonicalMaterialName(tileSource->GetName().GetChars()).GetChars())
			: rt->Overrides().end();
		if (ov != rt->Overrides().end() && ov->second.hasEmissive && !ov->second.fullEmissive)
		{
			MaterialLayerInfo* baseLayer;
			mMaterial.mMaterial->GetLayer(0, mMaterial.mTranslation, &baseLayer);
			material.brightSlot = base->GetEmissiveSlot(baseLayer->layerTexture);
			extern void RTXMeanEmission(FTexture*, FTexture*, float[3]);
			RTXMeanEmission(baseLayer->layerTexture, baseLayer->layerTexture, material.meanEmission);
			modelMask = baseLayer->layerTexture;
			modelMaskIndexed = true;
		}
	}
	// A glow map is the art's own statement of what lights up: the little
	// lamps on a switch, the lit panel of a terminal. The High Resolution Pack
	// ships one for many textures. It emits at its own colour times
	// d3d12_rt_glow_emissive, like the screens and the sprites have budgets.
	else if ((mTextureModeFlags & TEXF_Glowmap) && d3d12_rt_glow_emissive > 0 && mMaterial.mMaterial->NumLayers() > glowLayer)
	{
		auto glow = static_cast<D3D12HardwareTexture*>(mMaterial.mMaterial->GetLayer(glowLayer, 0, &layer));
		material.brightSlot = glow->GetSrvSlot(layer->layerTexture, 0, layer->scaleFlags);
		material.emissiveScale = d3d12_rt_glow_emissive / absoluteDivisor;
		extern void RTXMeanEmission(FTexture*, FTexture*, float[3]);
		MaterialLayerInfo* baseLayer;
		mMaterial.mMaterial->GetLayer(0, mMaterial.mTranslation, &baseLayer);
		RTXMeanEmission(baseLayer->layerTexture, layer->layerTexture, material.meanEmission);
	}
	else if ((mTextureModeFlags & TEXF_Brightmap) && mBrightmapEnabled && mMaterial.mMaterial->NumLayers() > brightLayer)
	{
		auto bright = static_cast<D3D12HardwareTexture*>(mMaterial.mMaterial->GetLayer(brightLayer, 0, &layer));
		material.brightSlot = bright->GetSrvSlot(layer->layerTexture, 0, layer->scaleFlags);
		extern void RTXMeanEmission(FTexture*, FTexture*, float[3]);
		MaterialLayerInfo* baseLayer;
		mMaterial.mMaterial->GetLayer(0, mMaterial.mTranslation, &baseLayer);
		RTXMeanEmission(baseLayer->layerTexture, layer->layerTexture, material.meanEmission);
	}
	else if (mSpriteDraw ? (d3d12_rt_auto_emissive >= 1) : (d3d12_rt_auto_emissive >= 2))
	{
		// Sprite of any alignment. Explosions, fire and burning debris have
		// to light the scene the moment they spawn, so their emission is
		// detected automatically. World geometry deliberately does not: the
		// same detector marks any bright texel as an emitter, which turns
		// whole walls into area lights - those are chosen in the editor.
		MaterialLayerInfo* baseLayer;
		mMaterial.mMaterial->GetLayer(0, mMaterial.mTranslation, &baseLayer);
		material.brightSlot = base->GetEmissiveSlot(baseLayer->layerTexture);
		// Auto-detected emission has no separate brightmap texture to average
		// against, so the base texture stands in for both.
		extern void RTXMeanEmission(FTexture*, FTexture*, float[3]);
		RTXMeanEmission(baseLayer->layerTexture, baseLayer->layerTexture, material.meanEmission);
	}

	FGameTexture* source = mMaterial.mMaterial->Source();

	// A mirror gets a mirror's surface.
	//
	// Build marks a mirror by drawing the wall with one particular texture and
	// then replacing it with a portal render pass. The ray tracer captures the
	// wall instead (see HWWall::PutPortal), so without this it would show that
	// texture flat - a grey rectangle where a mirror belongs.
	//
	// Smooth and fully metallic, which is what the path tracer needs to pick
	// the specular lobe and trace the reflection for real. Albedo is left to
	// the texture: glass over silver returns most of the light but not all,
	// and Duke's mirror tile is already about the right darkness. Set before
	// any editor override is applied, so a surface can still be re-authored.
	if (source && TexMan.mirrorTexture.isValid()
		&& source->GetID() == TexMan.mirrorTexture)
	{
		material.metallic = 1.0f;
		material.roughness = 0.0f;
		material.surfaceSet = 1.0f;		// "this material was authored", not defaults
		material.reflection = 1.0f;		// a mirror reflects all it can
	}

	// The light this material casts is the animation's average, not this
	// frame's. Only the light: what is drawn still comes from the texture and
	// the brightmap above, so a fire still looks like fire. Without it the
	// light tree was re-weighted on every tile swap, and because the tree's
	// traversal probabilities come from those weights, one animated emitter
	// changed which light every other surface sampled.
	{
		extern void RTXGroupMeanEmission(const char*, const void*, float[3]);
		MaterialLayerInfo* keyLayer;
		mMaterial.mMaterial->GetLayer(0, mMaterial.mTranslation, &keyLayer);
		RTXGroupMeanEmission(matName.GetChars(), keyLayer ? (const void*)keyLayer->layerTexture : nullptr,
			material.meanEmission);
	}
	if (cacheable)
	{
		if (matCache.size() > 50000) matCache.clear();
		matCache[key] = { material, tileSource, matName };
	}
	}

	auto clampByte = [](float v) -> uint32_t { return (uint32_t)((std::max)(0.0f, (std::min)(1.0f, v)) * 255.0f); };
	uint32_t shade = clampByte(mStreamData.uVertexColor.X)
		| (clampByte(mStreamData.uVertexColor.Y) << 8)
		| (clampByte(mStreamData.uVertexColor.Z) << 16)
		| (clampByte(mStreamData.uVertexColor.W) << 24);

	const uint8_t* vertices = (const uint8_t*)vb->Memory() + mVertexOffsets[0] * fmt.stride;
	const uint8_t* modelEmitters = nullptr;
	if (mModelDraw)
	{
		vertices = (const uint8_t*)mModelDraw->vertices;
		index = 0;
		// A whole-surface emitter set in the editor emits everywhere.
		const auto ov = rt->Overrides().find(matName.GetChars());
		const bool whole = ov != rt->Overrides().end() && ov->second.hasEmissive && ov->second.fullEmissive;
		if (modelMask && material.brightSlot >= 0 && !whole)
			modelEmitters = ModelEmitters(mModelDraw->surface, modelMask, modelMaskIndexed, vertices, fmt.stride, fmt.uvOffset, count);
	}
	if (tileSource)
	{
		rt->mDrawTileSize[0] = (std::max)(1.0f, (float)tileSource->GetDisplayWidth());
		rt->mDrawTileSize[1] = (std::max)(1.0f, (float)tileSource->GetDisplayHeight());
	}
	rt->CaptureDraw(vertices, fmt.stride, fmt.posOffset, fmt.uvOffset, dt, index, count, material, shade,
		matName.GetChars(), &mStreamData.uVertexNormal.X, mSpriteDraw != 0,
		mSpriteIsViewOwner != 0, mSurfaceId, mSpriteClass, mSpriteOwner,
		mModelDraw ? mModelDraw->normals : nullptr, modelEmitters, mModelDraw && mModelDraw->hud);
	return true;
}

void D3D12RenderState::Draw(int dt, int index, int count, bool apply)
{
	if (CaptureSceneDraw(dt, index, count)) return;
	if (!Apply(dt)) return;
	auto list = mDevice->GetCommandList();
	if (dt == DT_TriangleFan)
	{
		// Emulate the fan with the shared fan index buffer, based at the
		// fan's first vertex.
		if (count < 3) return;
		if ((UINT)count > D3D12RenderDevice::FanMaxVertices) count = D3D12RenderDevice::FanMaxVertices;
		list->IASetIndexBuffer(&mDevice->GetFanIndexBuffer());
		list->DrawIndexedInstanced((count - 2) * 3, 1, 0, index, 0);
	}
	else
	{
		list->DrawInstanced(count, 1, index, 0);
	}
}

void D3D12RenderState::DrawIndexed(int dt, int index, int count, bool apply)
{
	if (mCurrentViewpointPerspective && mDevice->RTActive()) return;	// models/voxels: not captured yet
	if (!mIndexBuffer) return;
	if (!Apply(dt)) return;
	mDevice->GetCommandList()->DrawIndexedInstanced(count, 1, index, 0, 0);
}

void D3D12RenderState::SetStencil(int offs, int op, int flags)
{
	mStencilRefOffs = offs;
	mStencilOp = op;
	if (flags != -1)
	{
		mColorMask = (flags & SF_ColorMaskOff) ? 0 : 0xF;
		mDepthWrite = !(flags & SF_DepthMaskOff);
	}
}

void D3D12RenderState::Clear(int targets)
{
	if (!mDevice->FrameStarted()) return;
	mDevice->ClearDepthStencilNow(!!(targets & CT_Depth), !!(targets & CT_Stencil));
}

void D3D12RenderState::SetScissor(int x, int y, int w, int h)
{
	if (w > -1)
	{
		// Incoming coordinates use GL conventions: origin at the lower left.
		int clientHeight = mDevice->GetClientHeight();
		mScissor.left = x;
		mScissor.top = clientHeight - y - h;
		mScissor.right = x + w;
		mScissor.bottom = mScissor.top + h;
		mScissorSet = true;
	}
	else
	{
		mScissorSet = false;
	}
}

void D3D12RenderState::SetViewport(int x, int y, int w, int h)
{
	int clientHeight = mDevice->GetClientHeight();
	mViewport.TopLeftX = (float)x;
	mViewport.TopLeftY = (float)(clientHeight - y - h);
	mViewport.Width = (float)w;
	mViewport.Height = (float)h;
	mViewport.MinDepth = 0.0f;
	mViewport.MaxDepth = 1.0f;
	mViewportSet = true;
}

void D3D12RenderState::ClearScreen()
{
	// Same approach as the GL backend: fullscreen black quad in 2D mode.
	screen->mViewpoints->Set2D(*this, screen->GetWidth(), screen->GetHeight());
	SetColor(0, 0, 0);
	auto prevVertexBuffer = mVertexBuffer;
	auto prevOffset0 = mVertexOffsets[0];
	auto prevOffset1 = mVertexOffsets[1];
	SetVertexBuffer(screen->mVertexData);
	Draw(DT_TriangleStrip, FFlatVertexBuffer::FULLSCREEN_INDEX, 4, true);
	SetVertexBuffer(prevVertexBuffer, prevOffset0, prevOffset1);
}
