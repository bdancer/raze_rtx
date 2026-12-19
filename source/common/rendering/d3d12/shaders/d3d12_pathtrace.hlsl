// Raze RTX - inline-raytracing path tracer (RayQuery, SM 6.5) over the
// per-frame captured scene. Modes:
//   0 = path traced (emissive materials + sky as lights, N bounces GI)
//   1 = primary rays with raster-equivalent shading (albedo * captured shade)
//   2 = debug: color by material index
//
// Emissive (illuminating) materials are first-class: every material may carry
// an emissive layer; emissive triangles are importance-sampled through a
// light BVH ("light tree") built per frame - stochastic traversal picks a
// light proportional to power/distance^2, scaling to thousands of emitters.

struct RTAttr      { float2 uv; uint color; uint pad; float3 motion; float pad2; };
struct RTMaterial  { int tex; int bright; uint tint; float emissiveScale;
                     float metallic; float roughness; float surfaceSet; float lightTransmit;
                     float3 meanEmission; float glowScale;
                     float3 meanBase; float randomTile;
                     float reflection; float ior; float ripples; float ssActive;
                     // Autodesk Standard Surface layers, read only when ssActive > 0.5
                     float3 baseColor; float base;
                     float3 specularColor; float diffuseRoughness;
                     float3 coatColor; float coat;
                     float coatRoughness; float coatIOR; float coatAffectColor; float coatAffectRoughness;
                     float3 sheenColor; float sheen;
                     float sheenRoughness; float thinFilmThickness; float thinFilmIOR; float specularAnisotropy;
                     float3 transmissionColor; float transmission;
                     float transmissionDepth; float transmissionExtraRoughness; float specularRotation; float thinWalled;
                     float3 subsurfaceColor; float subsurface;
                     float3 subsurfaceWrap; float transparency;
                     float puddles; float noFresnel; float2 pad5; };
struct LightNode   { float3 bmin; float power; float3 bmax; uint params;
                     float3 axis; float cosThetaO; float emitTwoSided; float3 pad; };
// params: bit 31 set -> leaf, low bits = triangle index.
//         bit 31 clear -> internal, low bits = right child (left = self + 1).

cbuffer FrameCB : register(b0)
{
	row_major float4x4 invViewProj;
	float4 cameraPos;
	float4 skyParams;        // x: sky tex index (<0 none), y: sky scale, z: ambient, w: emissive scale
	uint2 outputSize;
	uint frameIndex;
	uint accumCount;         // 0 = reset accumulation
	uint numEmissiveTris;
	uint mode;               // 0 path, 1 primary, 2 materials, 3 emissive, 4 shadow proxies, 5 GI only
	uint maxBounces;
	float exposure;
	uint skyMode;            // 0 = cylinder-mapped game texture, 1 = equirect HDRI
	float2 jitter;           // subpixel jitter (DLSS), render pixel space
	uint dlssActive;
	row_major float4x4 viewMatrix;
	row_major float4x4 prevViewProj;
	row_major float4x4 curViewProj;
	uint2 pickPixel;         // crosshair pixel for the editor pick
	uint pickEnabled;
	float fireflyClamp;      // per-sample light clamp (0 = off)
	uint lightSamples;       // NEE samples per bounce
	uint skySamples;         // sky/IBL samples per bounce
	float emissiveDisplay;   // display clamp for emissive surfaces (lighting unaffected)
	uint skySealed;          // sky surfaces are in the BVH, so a miss is a hole
	// Scalars only from here. A uint3 cannot straddle a 16-byte row in a
	// constant buffer, so padding with one shifted the layout against the
	// tightly packed struct on the C++ side and this read as garbage.
	uint emitFacing;         // world emission: 0 as authored, 1 inverted, 2 two-sided
	uint skyDistValid;       // the sky CDFs below are bound and usable
	float skyDistIntegral;   // integral of the sampling function over the unit square
	uint skyImportance;      // 0 = the old cosine-only sky sampling
	uint emitterMean;        // 1 = emitters use their average output
	uint risCandidates;      // light candidates resampled per sample (RIS)
	uint restirEnabled;      // 1 = reuse the pixel's light across frames
	uint restirHistory;      // 1 = the previous reservoir buffer holds something
	uint2 renderSize;        // reservoir buffers are one entry per render pixel
	uint numTriangles;       // bound for a triangle index carried from last frame
	float giViewScale;       // mode 5 only: exposure for the indirect-only view
	uint probeAnchored;      // 1 = probe the selected surface, not the crosshair
	float giBoost;           // multiplier on all indirect light (1 = physical)
	uint dlssView;           // d3d12_rt_dlss_view: show a guide buffer instead
	uint texPoint;           // 1 = sample textures pixel by pixel (gl_texture_filter)
	float4 probeAnchorPos;
	float4 probeAnchorNormal;
	float4 probeAnchorAlbedo;
	float timeSeconds;       // for animated effects (rain ripples)
	float3 timePad;          // x: real seconds, y: fire flicker amount, z: fill light on the weapon model
	float4 flashParams;      // flashlight: power (0 = off), cos cone edge, cos full beam, emitter texels on
	float4 stillParams;      // x: frames a still pixel is averaged over, y: change that restarts it
	float4 skyLightOverride; // rgb: sky light colour x strength; w: on
};

RaytracingAccelerationStructure gScene : register(t0);
StructuredBuffer<float3> gPositions : register(t1);
StructuredBuffer<RTAttr> gAttrs : register(t2);
StructuredBuffer<uint> gTriMats : register(t3);
StructuredBuffer<RTMaterial> gMaterials : register(t4);
StructuredBuffer<LightNode> gLightTree : register(t5);
// Sky sampled by brightness: a marginal CDF over rows and one conditional CDF
// per row. See BuildSkyDistribution.
#define SKYDIST_W 512
#define SKYDIST_H 256
StructuredBuffer<float> gSkyMarginal : register(t6);    // SKYDIST_H + 1
StructuredBuffer<float> gSkyConditional : register(t7); // SKYDIST_H * (SKYDIST_W + 1)

RWTexture2D<float4> gOutput : register(u0);      // LDR final, target res
RWTexture2D<float4> gAccum : register(u1);       // accumulation, target res
RWTexture2D<float4> gGBColor : register(u2);     // noisy HDR radiance, render res
RWTexture2D<float4> gGBAlbedo : register(u3);    // diffuse albedo
RWTexture2D<float4> gGBSpec : register(u4);      // specular albedo (zero: diffuse only)
RWTexture2D<float4> gGBNormals : register(u5);   // world-space normals
RWTexture2D<float> gGBRough : register(u6);      // roughness
RWTexture2D<float> gGBDepth : register(u7);      // linear view depth
RWTexture2D<float2> gGBMotion : register(u8);    // motion vectors, pixels, prev - cur
RWTexture2D<float4> gDlssOut : register(u9);     // denoised HDR, target res
RWTexture2D<float4> gOverlay : register(u14);    // glow-only sprites, drawn after RR, render res
RWStructuredBuffer<uint4> gPick : register(u10); // editor pick result

// One emitter's account of itself at the probed point: what it is, what
// stopped it if anything, and how much it actually delivered. Entry 0 is a
// header carrying the count.
struct ProbeHit
{
	uint lightTri;
	uint blockerTri;      // 0xffffffff when nothing blocked it
	float contribution;   // luminance arriving, after the shadow test
	float dist;
	float3 dir;
	float cosAtLight;     // negative means the emitter faces away
};
#define PROBE_MAX 511
RWStructuredBuffer<ProbeHit> gProbe : register(u11);

// ReSTIR direct lighting: the light chosen for each pixel this frame, and the
// one chosen last frame. Bitterli et al. 2020.
struct ReservoirGPU
{
	uint tri;			// chosen emitter triangle, 0xffffffff = empty
	float3 lp;			// the point on it that was sampled
	float W;			// resampling weight of the survivor
	float M;			// how many candidates it stands for
	float pad0, pad1;
};
RWStructuredBuffer<ReservoirGPU> gResCur : register(u12);
RWStructuredBuffer<ReservoirGPU> gResPrev : register(u13);

Texture2D gTextures[] : register(t0, space1);
SamplerState gSampler : register(s0);
SamplerState gPointSampler : register(s1);

// A material texture, smooth or pixel by pixel as the texture filter setting
// asks. The sky does not come through here: it is a photograph-sized HDRI.
float4 sampleTexture(int index, float2 uv)
{
	if (texPoint != 0)
		return gTextures[NonUniformResourceIndex(index)].SampleLevel(gPointSampler, uv, 0);
	return gTextures[NonUniformResourceIndex(index)].SampleLevel(gSampler, uv, 0);
}

// ---------------------------------------------------------------- utilities

uint pcg_hash(uint v)
{
	uint state = v * 747796405u + 2891336453u;
	uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

struct RNG { uint state; };

// Random tiling - must match HexTaps() in d3d12_raytrace.cpp exactly, or the
// relief cut on the CPU and the picture drawn here disagree.
void hexTaps(float2 uv, out float2 t0, out float2 t1, out float2 t2, out float3 w)
{
	const float2 sc = uv * 2.0;
	const float2 k = float2(sc.x, -0.57735027 * sc.x + 1.15470054 * sc.y);
	const float2 b = floor(k);
	const float2 f = k - b;
	const float fz = 1.0 - f.x - f.y;
	int2 v0, v1, v2;
	if (fz > 0) { w = float3(fz, f.y, f.x); v0 = int2(b); v1 = int2(b) + int2(0, 1); v2 = int2(b) + int2(1, 0); }
	else { w = float3(-fz, 1.0 - f.y, 1.0 - f.x); v0 = int2(b) + int2(1, 1); v1 = int2(b) + int2(1, 0); v2 = int2(b) + int2(0, 1); }
	const uint h0 = pcg_hash(uint(v0.x) * 73856093u ^ uint(v0.y) * 19349663u);
	const uint h1 = pcg_hash(uint(v1.x) * 73856093u ^ uint(v1.y) * 19349663u);
	const uint h2 = pcg_hash(uint(v2.x) * 73856093u ^ uint(v2.y) * 19349663u);
	t0 = uv + float2(h0 & 0xffff, h0 >> 16) / 65535.0;
	t1 = uv + float2(h1 & 0xffff, h1 >> 16) / 65535.0;
	t2 = uv + float2(h2 & 0xffff, h2 >> 16) / 65535.0;
	w = w * w;
	w = w * w;
	w /= max(w.x + w.y + w.z, 1e-12);
}

// A material's texture at uv, with random tiling when the material asks.
float4 sampleMat(RTMaterial mat, int index, float2 uv)
{
	if (mat.randomTile <= 0) return sampleTexture(index, uv);
	float2 t0, t1, t2;
	float3 w;
	hexTaps(uv, t0, t1, t2, w);
	return sampleTexture(index, t0) * w.x + sampleTexture(index, t1) * w.y + sampleTexture(index, t2) * w.z;
}

// A material's emission mask at uv: its colour, masked by its alpha.
//
// A High Resolution Pack glow map is white everywhere and says where the light
// is only in its alpha. Read as colour alone it made the whole surface emit -
// the IMF gate door glowed from edge to edge instead of along its two strips.
// Brightmaps, the auto-detected masks and the white texture are opaque, so
// the alpha changes nothing for them.
float3 sampleBright(RTMaterial mat, float2 uv)
{
	const float4 b = sampleMat(mat, mat.bright, uv);
	return b.rgb * b.a;
}

float rand(inout RNG rng)
{
	rng.state = pcg_hash(rng.state);
	return rng.state * (1.0 / 4294967296.0);
}

float3 cosineHemisphere(float3 n, inout RNG rng)
{
	float r1 = rand(rng), r2 = rand(rng);
	float r = sqrt(r1);
	float phi = 6.2831853 * r2;
	float3 t = normalize(abs(n.y) < 0.99 ? cross(n, float3(0, 1, 0)) : cross(n, float3(1, 0, 0)));
	float3 b = cross(n, t);
	return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(max(0.0, 1.0 - r1)));
}

float4 unpackColor(uint c)
{
	return float4((c & 0xff), ((c >> 8) & 0xff), ((c >> 16) & 0xff), ((c >> 24) & 0xff)) * (1.0 / 255.0);
}

float3 skyRadiance(float3 dir)
{
	int skyTex = (int)skyParams.x;
	if (skyTex < 0)
		return float3(0.35, 0.40, 0.50) * skyParams.y;
	float u = atan2(dir.x, dir.z) * (1.0 / 6.2831853) + 0.5;
	float v;
	if (skyMode == 1)
		v = acos(clamp(dir.y, -1.0, 1.0)) * (1.0 / 3.14159265);		// equirect HDRI
	else
		v = saturate(0.5 - dir.y * 0.5);							// legacy cylinder approximation
	float3 c = gTextures[NonUniformResourceIndex(skyTex)].SampleLevel(gSampler, float2(u, v), 0).rgb;
	return c * skyParams.y;
}

// The light the sky gives off, as opposed to how it looks: the background
// picture, or one colour when it is overridden for the level (an HDRI that
// does not match the level lights it wrongly). Illumination only: whatever
// reflects the sky (a mirror bounce, the background) uses skyRadiance.
float3 skyLight(float3 dir)
{
	return skyLightOverride.w > 0.5 ? skyLightOverride.rgb : skyRadiance(dir);
}

// ------------------------------------------------------------------ tracing

struct HitInfo
{
	bool hit;
	float t;
	uint tri;
	float2 bary;
};

// Facing bits stored in the per-triangle material index high bits (mirrored
// in d3d12_raytrace.h). Emission is one-sided: Build stacks rooms with
// coplanar floor/ceiling pairs, and double-sided emission would shine
// straight through them.
static const uint TRIMAT_FLIP = 0x80000000u;      // winding opposes the true surface normal
static const uint TRIMAT_TWOSIDED = 0x40000000u;  // billboard sprite: emits both sides
static const uint TRIMAT_SKY = 0x20000000u;       // parallax-sky surface: occludes, shades as sky
static const uint TRIMAT_SPRITE = 0x10000000u;    // billboard stand-in: emits isotropically
static const uint TRIMAT_HUD = 0x08000000u;       // the player's own weapon model (see traceRayEx)
static const uint TRIMAT_INDEX = 0x07FFFFFFu;

uint triMatIndex(uint tri) { return gTriMats[tri] & TRIMAT_INDEX; }
bool triIsSky(uint tri) { return (gTriMats[tri] & TRIMAT_SKY) != 0; }
bool triIsHud(uint tri) { return (gTriMats[tri] & TRIMAT_HUD) != 0; }

// The nearest glow-only sprite a camera ray passed (see traceRay); t = 1e30: none.
struct OverlayHit { float t; uint tri; float2 bary; };

// Traces a ray with alpha-tested transparency.
// mask 0x1 = visible scene, 0x2 = sprite shadow proxies (occlusion rays
// use 0x3 so camera-facing sprites still cast shadows edge-on).
// 0x8 = also the player's weapon model: a miniature right in front of the eye,
// so only the camera and the weapon itself may meet it - in a mirror it would
// float in the air, and it would stand in front of the flashlight.
// 0x10 = an occlusion ray without 0x2: from the weapon, which sits inside the
// shadow body of the player and would be black.
HitInfo traceRayEx(float3 origin, float3 dir, float tMax, uint mask, inout OverlayHit overlayHit)
{
	RayDesc ray;
	ray.Origin = origin;
	ray.Direction = dir;
	ray.TMin = 0.01;
	ray.TMax = tMax;

	RayQuery<RAY_FLAG_NONE> q;
	q.TraceRayInline(gScene, RAY_FLAG_NONE, mask, ray);
	while (q.Proceed())
	{
		if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
		{
			uint tri = q.CandidateInstanceID() + q.CandidatePrimitiveIndex();
			if (triIsSky(tri))
			{
				// sky surfaces are solid: they seal the map
				q.CommitNonOpaqueTriangleHit();
				continue;
			}
			float2 bary = q.CandidateTriangleBarycentrics();
			RTAttr a0 = gAttrs[tri * 3 + 0];
			RTAttr a1 = gAttrs[tri * 3 + 1];
			RTAttr a2 = gAttrs[tri * 3 + 2];
			float2 uv = a0.uv * (1 - bary.x - bary.y) + a1.uv * bary.x + a2.uv * bary.y;
			if (triIsHud(tri) && !(mask & 0x8)) continue;
			RTMaterial mat = gMaterials[triMatIndex(tri)];
			// Marked as letting light through: the camera still sees it, but
			// it stops nothing. A window pane is visible and does not put a
			// solid black rectangle on the floor behind it.
			//
			// Keyed off the mask because that is already what distinguishes
			// the two passes - occlusion rays are the ones that include the
			// sprite shadow proxies (0x2), camera and bounce rays are 0x1.
			if ((mask & 0x12) && mat.lightTransmit > 0.5)
			{
				continue;
			}
			float alpha = 1.0;
			if (mat.tex >= 0)
				alpha = sampleMat(mat, mat.tex, uv).a;
			// A sprite that only glows (emission 0 with a glow: the rain drops)
			// is not part of the traced scene. Camera rays (mask 0x4) note the
			// nearest one, and it is drawn over the picture after Ray
			// Reconstruction, which otherwise left a trail behind every drop.
			if ((gTriMats[tri] & TRIMAT_SPRITE) != 0 && mat.bright >= 0 && mat.emissiveScale <= 0 && mat.glowScale > 0)
			{
				const float t = q.CandidateTriangleRayT();
				if ((mask & 0x4) && alpha >= 0.5 && t < overlayHit.t)
				{
					overlayHit.t = t;
					overlayHit.tri = tri;
					overlayHit.bary = bary;
				}
				continue;
			}
			// Standard Surface opacity: a stochastic cut-out, so partial
			// opacity averages out over samples (and the denoiser) for camera,
			// bounce and shadow rays alike. The hash of the hit distance
			// decorrelates neighbouring rays without needing the path's RNG.
			if (alpha >= 0.5 && mat.ssActive > 0.5 && mat.transparency > 0.0)
			{
				const uint hh = pcg_hash(asuint(q.CandidateTriangleRayT()) ^ pcg_hash(tri + frameIndex * 0x9E3779B9u));
				if ((hh & 0xffffff) * (1.0 / 16777216.0) < mat.transparency) alpha = 0.0;
			}
			if (alpha >= 0.5)
				q.CommitNonOpaqueTriangleHit();
		}
	}

	HitInfo h;
	h.hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
	h.t = 0; h.tri = 0; h.bary = float2(0, 0);
	if (h.hit)
	{
		h.t = q.CommittedRayT();
		h.tri = q.CommittedInstanceID() + q.CommittedPrimitiveIndex();
		h.bary = q.CommittedTriangleBarycentrics();
	}
	return h;
}

HitInfo traceRay(float3 origin, float3 dir, float tMax, uint mask)
{
	OverlayHit none;
	none.t = 1e30; none.tri = 0; none.bary = float2(0, 0);
	return traceRayEx(origin, dir, tMax, mask & ~0x4u, none);
}

// mode 3 (editor debug): rays pass through everything except emissive
// surfaces, so all scene lights are visible at once.
HitInfo traceRayEmissive(float3 origin, float3 dir)
{
	RayDesc ray;
	ray.Origin = origin;
	ray.Direction = dir;
	ray.TMin = 0.01;
	ray.TMax = 1e30;

	RayQuery<RAY_FLAG_NONE> q;
	q.TraceRayInline(gScene, RAY_FLAG_NONE, 0x1, ray);
	while (q.Proceed())
	{
		if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
		{
			uint tri = q.CandidateInstanceID() + q.CandidatePrimitiveIndex();
			uint tm = gTriMats[tri];
			if (tm & TRIMAT_SKY) continue;
			RTMaterial mat = gMaterials[tm & TRIMAT_INDEX];
			if (mat.bright >= 0 && mat.emissiveScale > 0)
				q.CommitNonOpaqueTriangleHit();
		}
	}

	HitInfo h;
	h.hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
	h.t = 0; h.tri = 0; h.bary = float2(0, 0);
	if (h.hit)
	{
		h.t = q.CommittedRayT();
		h.tri = q.CommittedInstanceID() + q.CommittedPrimitiveIndex();
		h.bary = q.CommittedTriangleBarycentrics();
	}
	return h;
}

struct Surface
{
	float3 pos;
	float3 normal;    // face-forward geometric normal
	float3 albedo;
	float3 emissive;
	float4 shade;     // captured per-draw shade color
	float2 uv;
	float metallic;
	float roughness;
	bool hasSurface;  // metallic/roughness were authored; otherwise pure diffuse
	float reflection;  // 0..1 weight on the Fresnel reflection
	float ior;         // index of refraction for a dielectric's F0
	bool noFresnel;    // reflects the same at every angle (Fresnel off in the editor)
	// Standard Surface: the layered terms are fetched from the material when
	// needed rather than carried here, which keeps the path loop's registers
	// down. albedo already holds base x base_color (mixed toward
	// subsurface_color) x the texture.
	bool ss;
	uint mat;
	uint tri;
	float3 wo;         // toward the viewer
};

// How far off a surface a ray starts, and what it can meet (see traceRayEx).
// The weapon model is a few units long: half a unit would step right over it.
float rayBias(Surface s) { return triIsHud(s.tri) ? 0.02 : 0.5; }
uint occlusionMask(Surface s) { return triIsHud(s.tri) ? 0x19 : 0x3; }
uint sceneMask(Surface s) { return triIsHud(s.tri) ? 0x9 : 0x1; }

// Specular reflectance at normal incidence: dielectrics reflect a few
// percent white, metals reflect their own colour.
float3 specularF0(Surface s)
{
	// Head-on reflectance of a dielectric from its index of refraction:
	// ((n - 1) / (n + 1))^2, 0.04 for the usual 1.5. Metals reflect their colour.
	// 1.0 is air: no reflection. Only an unset value (0) means the usual 1.5.
	const float n = s.ior >= 1.0 ? s.ior : 1.5;
	const float f0 = s.noFresnel ? 1.0 : (n - 1.0) * (n - 1.0) / ((n + 1.0) * (n + 1.0));
	return lerp(f0.xxx, s.albedo, s.metallic);
}

// Schlick, for the view/normal angle.
float3 fresnel(float3 f0, float cosTheta)
{
	float m = saturate(1.0 - cosTheta);
	float m2 = m * m;
	return f0 + (1.0 - f0) * (m2 * m2 * m);
}

// Exact Fresnel reflectance of a dielectric of index eta seen from air, for
// unpolarised light. Schlick's approximation is fine for ordinary materials
// but wrong near eta = 1: it still climbs to 100% at grazing angles, so an
// "IOR 1" floor - which should reflect nothing - turned into a mirror there.
float fresnelDielectric(float cosi, float eta)
{
	const float sint2 = (1.0 - cosi * cosi) / (eta * eta);
	if (sint2 >= 1.0) return 1.0;
	const float cost = sqrt(1.0 - sint2);
	const float rs = (cosi - eta * cost) / (cosi + eta * cost);
	const float rp = (eta * cosi - cost) / (eta * cosi + cost);
	return 0.5 * (rs * rs + rp * rp);
}

// What a surface reflects at this angle: exact Fresnel for the dielectric
// part (from the IOR), Schlick from the surface colour for the metal part.
float3 surfaceFresnel(Surface s, float cosTheta)
{
	const float n = s.ior >= 1.0 ? s.ior : 1.5;
	const float fd = s.noFresnel ? 1.0 : fresnelDielectric(cosTheta, n);
	return lerp(fd.xxx, fresnel(s.albedo, cosTheta), s.metallic);
}

// Reflect, spreading toward diffuse as roughness rises. At 0 this is a perfect
// mirror; at 1 it is a diffuse bounce.
//
// It used to perturb the mirror direction by a unit-length random vector
// scaled by roughness squared, which spreads about sixty degrees at most - so
// even a fully rough surface still mirrored its surroundings, and any material
// given a surface response read as polished.
float3 reflectGlossy(float3 dir, float3 n, float roughness, inout RNG rng)
{
	float3 r = reflect(dir, n);
	if (roughness <= 0.001) return r;
	float3 diffuseDir = cosineHemisphere(n, rng);
	float3 out_ = normalize(lerp(r, diffuseDir, roughness * roughness));
	if (dot(out_, n) <= 0) out_ = r;		// keep it above the surface
	return out_;
}

// Inverse of PackNormal (C++): octahedral, 16 bits per axis.
float3 unpackNormal(uint p)
{
	float2 e = float2(p & 0xffff, p >> 16) / 65535.0 * 2.0 - 1.0;
	float3 n = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
	float t = saturate(-n.z);
	n.x += n.x >= 0.0 ? -t : t;
	n.y += n.y >= 0.0 ? -t : t;
	return normalize(n);
}

// Raindrop rings: each cell of a world-space grid has a drop landing at its
// own moment, and the ring it makes runs outward and fades. Bends the normal
// of upward-facing surfaces; the reflection does the rest.
float3 rainRipples(float3 pos, float3 n, float strength)
{
	if (abs(n.y) < 0.5) return n;
	float2 tilt = float2(0, 0);
	// Two offset layers of drops, so the rings overlap like real rain.
	for (int layer = 0; layer < 2; layer++)
	{
		const float size = layer == 0 ? 9.0 : 13.0;
		const float2 p = pos.xz / size + layer * 0.37;
		const float2 cell = floor(p);
		for (int dy = -1; dy <= 1; dy++)
			for (int dx = -1; dx <= 1; dx++)
			{
				const float2 c = cell + float2(dx, dy);
				const uint h = pcg_hash(asuint(c.x) * 73856093u ^ asuint(c.y) * 19349663u ^ (layer * 83492791u));
				const float2 centre = c + float2((h & 0xffff) / 65535.0, (h >> 16) / 65535.0);
				const float phase = frac(timeSeconds * 0.9 + (pcg_hash(h) & 0xffff) / 65535.0);
				const float2 d = p - centre;
				const float dist = length(d);
				const float x = (dist - phase * 0.9) * 22.0;
				const float slope = cos(x) * exp(-x * x * 0.08) * (1.0 - phase) * (1.0 - phase);
				if (dist > 1e-4) tilt += d / dist * slope;
			}
	}
	// x2.5: at 1.0 a ring tilts the water by up to ~70 degrees, so it shows in
	// the reflection even at a grazing angle
	return normalize(n + float3(tilt.x, 0.0, tilt.y) * strength * 2.5 * sign(n.y));
}

// How much of this point is under standing rain water: the darker parts of
// the texture are taken as the low ones (where the relief is carved deepest),
// compared with the texture's own average so it works on any brightness.
// Blurred over a few texels so puddles have soft edges instead of pixels.
float puddleCover(RTMaterial mat, float2 uv, float level)
{
	if (mat.tex < 0) return 0.0;
	uint w, h;
	gTextures[NonUniformResourceIndex(mat.tex)].GetDimensions(w, h);
	const float2 t = 2.0 / float2(max(w, 1u), max(h, 1u));
	const float3 L = float3(0.2126, 0.7152, 0.0722);
	float lum = 0.0;
	lum += dot(sampleMat(mat, mat.tex, uv).rgb, L) * 2.0;
	lum += dot(sampleMat(mat, mat.tex, uv + float2(t.x, 0)).rgb, L);
	lum += dot(sampleMat(mat, mat.tex, uv - float2(t.x, 0)).rgb, L);
	lum += dot(sampleMat(mat, mat.tex, uv + float2(0, t.y)).rgb, L);
	lum += dot(sampleMat(mat, mat.tex, uv - float2(0, t.y)).rgb, L);
	const float rel = lum / 6.0 / max(dot(mat.meanBase, L), 1e-3);
	const float threshold = level * 2.0;		// 0.5 -> water wherever darker than the average
	return saturate((threshold - rel) / 0.2);
}

Surface getSurface(HitInfo h, float3 origin, float3 dir)
{
	Surface s;
	float3 p0 = gPositions[h.tri * 3 + 0];
	float3 p1 = gPositions[h.tri * 3 + 1];
	float3 p2 = gPositions[h.tri * 3 + 2];
	RTAttr a0 = gAttrs[h.tri * 3 + 0];
	RTAttr a1 = gAttrs[h.tri * 3 + 1];
	RTAttr a2 = gAttrs[h.tri * 3 + 2];
	float w = 1 - h.bary.x - h.bary.y;
	s.uv = a0.uv * w + a1.uv * h.bary.x + a2.uv * h.bary.y;
	s.pos = origin + dir * h.t;
	s.normal = normalize(cross(p1 - p0, p2 - p0));
	if (dot(s.normal, dir) > 0) s.normal = -s.normal;
	// A displaced surface carries a smooth normal per vertex: shade with that,
	// or every small triangle shows as a facet (worst in a reflection).
	if (a0.pad != 0 && a1.pad != 0 && a2.pad != 0)
	{
		float3 sn = normalize(unpackNormal(a0.pad) * w + unpackNormal(a1.pad) * h.bary.x + unpackNormal(a2.pad) * h.bary.y);
		// Oriented by the triangle, never by the view: at a grazing angle a
		// smooth normal can lean slightly away from the camera while its
		// triangle faces it, and flipping it by the view direction then
		// pointed it into the floor - black streaks that looked like holes.
		if (dot(sn, s.normal) < 0) sn = -sn;
		s.normal = sn;
	}
	s.shade = unpackColor(a0.color);

	RTMaterial mat = gMaterials[triMatIndex(h.tri)];
	s.hasSurface = mat.surfaceSet > 0.5;
	s.metallic = s.hasSurface ? saturate(mat.metallic) : 0.0;
	s.roughness = s.hasSurface ? saturate(mat.roughness) : 1.0;
	s.reflection = s.hasSurface ? saturate(mat.reflection) : 1.0;
	s.ior = mat.ior;
	s.noFresnel = s.hasSurface && mat.noFresnel > 0.5;
	s.albedo = float3(1, 1, 1);
	if (mat.tex >= 0)
		s.albedo = sampleMat(mat, mat.tex, s.uv).rgb;
	if (mat.puddles > 0 && abs(s.normal.y) > 0.5)
	{
		// Rain: the whole surface wet and darker, and still water standing in
		// its low parts - level (so its normal is straight up, whatever the
		// relief below), smooth, reflecting like water. Ripples run on it.
		const float water = puddleCover(mat, s.uv, mat.puddles);
		s.albedo *= lerp(0.7, 0.45, water);
		s.normal = normalize(lerp(s.normal, float3(0, sign(s.normal.y), 0), water));
		s.roughness = lerp(s.hasSurface ? s.roughness : 0.6, 0.02, water);
		s.reflection = lerp(s.hasSurface ? s.reflection : 1.0, 1.0, water);
		s.metallic = lerp(s.metallic, 0.0, water);
		s.ior = lerp(s.ior >= 1.0 ? s.ior : 1.5, 1.33, water);
		s.noFresnel = s.noFresnel && water < 0.5;
		s.hasSurface = true;
		if (mat.ripples > 0) s.normal = rainRipples(s.pos, s.normal, mat.ripples * water);
	}
	else if (mat.ripples > 0) s.normal = rainRipples(s.pos, s.normal, mat.ripples);
	s.emissive = float3(0, 0, 0);
	if (mat.bright >= 0)
	{
		float3 b = sampleBright(mat, s.uv);
		// What the camera sees: the glow when one is set, apart from the light
		// the surface throws (Le, from emissiveScale, in the light sampling).
		const float seen = mat.glowScale > 0 ? mat.glowScale : mat.emissiveScale;
		s.emissive = s.albedo * b * skyParams.w * seen * unpackColor(mat.tint).rgb;
	}
	s.ss = mat.ssActive > 0.5;
	s.mat = triMatIndex(h.tri);
	s.tri = h.tri;
	s.wo = -dir;
	if (s.ss)
	{
		// Standard Surface. The texture feeds base_color; emission (above)
		// stays the texture's own and is not darkened by base_color.
		float3 c = mat.base * lerp(mat.baseColor, mat.subsurfaceColor, mat.subsurface) * s.albedo;
		// coat_affect_color: a varnished or wet thing looks darker and more
		// saturated, base_color ^ (1 + coat x coat_affect_color).
		const float g = 1.0 + mat.coat * mat.coatAffectColor;
		if (g > 1.0) c = pow(max(c, 0.0), g);
		s.albedo = c;
		s.roughness = lerp(s.roughness, 1.0, saturate(mat.coatAffectRoughness * mat.coat * mat.coatRoughness));
		// Emission sits under the coat.
		const float nv = saturate(dot(s.normal, s.wo));
		s.emissive *= lerp(1.0.xxx, mat.coatColor, mat.coat)
			* (1.0 - mat.coat * fresnelDielectric(nv, mat.coatIOR >= 1.0 ? mat.coatIOR : 1.5));
	}
	return s;
}

// --------------------------------------------------- Standard Surface terms
//
// Autodesk Standard Surface, layered as the spec stacks it: coat over sheen
// over [metal | specular over (transmission | subsurface | diffuse)]. Each
// layer passes on what its Fresnel or albedo leaves. Lobes are sampled the
// same cheap way the legacy path does (reflectGlossy), so a Standard Surface
// material with only the legacy inputs set averages to the legacy look.

float max3(float3 v) { return max(v.x, max(v.y, v.z)); }

// MaterialX mx_oren_nayar_diffuse: 1 at roughness 0 (Lambert).
float orenNayar(float NV, float NL, float LV, float roughness)
{
	const float s = LV - NL * NV;
	const float stinv = s > 0.0 ? s / max(max(NL, NV), 1e-4) : 0.0;
	const float sigma2 = roughness * roughness;
	const float A = 1.0 - 0.5 * sigma2 / (sigma2 + 0.33);
	const float B = 0.45 * sigma2 / (sigma2 + 0.09);
	return A + B * stinv;
}

// Charlie sheen distribution with the Neubelt-Pettineo visibility term.
float sheenDV(float NL, float NV, float NH, float r)
{
	const float a = r * r;
	const float inv = 1.0 / a;
	const float sin2 = max(1.0 - NH * NH, 1e-7);
	const float D = (2.0 + inv) * pow(sin2, inv * 0.5) * (1.0 / 6.28318531);
	return D / (4.0 * max(NL + NV - NL * NV, 1e-4));
}

// How much the sheen layer reflects in all, seen at this angle: a fit to the
// numerically integrated lobe above (within ~10% for roughness 0.3..1). The
// layers under it get the rest.
float sheenAlbedo(float NV, float r)
{
	return saturate(0.58 * pow(r, -0.65) * exp(-1.3 * NV / r));
}

// Thin-film interference (Airy), from air through a film of index nf and
// thickness d nanometres onto a substrate of index ns, at three wavelengths.
float3 thinFilmReflectance(float cosi, float nf, float ns, float d)
{
	const float sin2i = 1.0 - cosi * cosi;
	const float cosf = sqrt(max(1.0 - sin2i / (nf * nf), 0.0));
	const float coss = sqrt(max(1.0 - sin2i / (ns * ns), 0.0));
	const float r12s = (cosi - nf * cosf) / max(cosi + nf * cosf, 1e-5);
	const float r12p = (nf * cosi - cosf) / max(nf * cosi + cosf, 1e-5);
	const float r23s = (nf * cosf - ns * coss) / max(nf * cosf + ns * coss, 1e-5);
	const float r23p = (ns * cosf - nf * coss) / max(ns * cosf + nf * coss, 1e-5);
	const float3 c = cos(12.5663706 * nf * d * cosf / float3(650.0, 510.0, 475.0));
	const float3 Rs = (r12s * r12s + r23s * r23s + 2.0 * r12s * r23s * c) / (1.0 + r12s * r12s * r23s * r23s + 2.0 * r12s * r23s * c);
	const float3 Rp = (r12p * r12p + r23p * r23p + 2.0 * r12p * r23p * c) / (1.0 + r12p * r12p * r23p * r23p + 2.0 * r12p * r23p * c);
	return saturate(0.5 * (Rs + Rp));
}

// The specular layer's reflectance: the dielectric part from specular_IOR
// (through the thin film when there is one) tinted by specular_color, and the
// metal from base colour toward specular_color at grazing angles. With the
// defaults this is exactly surfaceFresnel.
float3 ssSpecularFresnel(Surface s, RTMaterial m, float cosT, float n)
{
	const bool film = m.thinFilmThickness > 0.0 && n >= 1.0;
	float3 Fd = s.noFresnel ? 1.0.xxx : film ? thinFilmReflectance(cosT, max(m.thinFilmIOR, 1.0), n, m.thinFilmThickness)
		: fresnelDielectric(cosT, n).xxx;
	Fd *= m.specularColor;
	float mm = saturate(1.0 - cosT);
	const float m5 = mm * mm * mm * mm * mm;
	float3 Fm = s.albedo + (m.specularColor - s.albedo) * m5;
	// ponytail: a film on a metal is the dielectric film's colour shift applied
	// to the metal's Schlick reflectance, not a complex-IOR Airy sum.
	if (film && s.metallic > 0.0)
		Fm *= clamp(thinFilmReflectance(cosT, max(m.thinFilmIOR, 1.0), 3.0, m.thinFilmThickness)
			/ max(fresnelDielectric(cosT, 3.0), 1e-3), 0.0, 3.0);
	return lerp(Fd, Fm, s.metallic);
}

float coatIor(RTMaterial m) { return m.coatIOR >= 1.0 ? m.coatIOR : 1.5; }

// What reaches the layers under the coat: its colour, less what it reflects.
float3 ssCoatTransmit(RTMaterial m, float NV)
{
	return lerp(1.0.xxx, m.coatColor, m.coat) * (1.0 - m.coat * fresnelDielectric(NV, coatIor(m)));
}

// Next-event estimation's BRDF x cosine for a Standard Surface vertex: the
// diffuse (Oren-Nayar), the fake subsurface (wrap lighting, so light reaches
// a little past the shadow edge, per channel) and the sheen, under the coat.
// Like the legacy path, the specular lobes get their light from bounces.
float3 ssNee(Surface s, float3 wi, float NL)
{
	const RTMaterial m = gMaterials[s.mat];
	const float NV = saturate(dot(s.normal, s.wo));
	const float rS = clamp(m.sheenRoughness, 0.07, 1.0);
	const float Es = m.sheen > 0.0 ? m.sheen * sheenAlbedo(NV, rS) : 0.0;
	float3 r = float3(0, 0, 0);
	const float kd = (1.0 - s.metallic) * (1.0 - m.transmission);
	if (kd > 0.0)
	{
		float lam = 0.0;
		if (NL > 0.0)
			lam = NL * (m.diffuseRoughness > 0.0 ? orenNayar(NV, NL, dot(wi, s.wo), m.diffuseRoughness) : 1.0);
		const float3 w = m.subsurfaceWrap;
		// Energy-normalised wrap: integrates to the same as Lambert.
		const float3 wrapped = max(NL + w, 0.0) / ((1.0 + w) * (1.0 + w));
		r = kd * s.albedo * (1.0 / 3.14159265) * lerp(lam.xxx, wrapped, m.subsurface)
			* (1.0 - Es * max3(m.sheenColor));
	}
	if (m.sheen > 0.0 && NL > 0.0)
	{
		const float3 hv = normalize(wi + s.wo);
		r += m.sheen * m.sheenColor * sheenDV(NL, max(NV, 1e-4), saturate(dot(s.normal, hv)), rS) * NL;
	}
	return r * ssCoatTransmit(m, NV);
}

// Whether next-event estimation has anything to light here.
bool ssHasNee(Surface s)
{
	const RTMaterial m = gMaterials[s.mat];
	return (1.0 - s.metallic) * (1.0 - m.transmission) > 0.001 || m.sheen > 0.0;
}

// The texture's U direction in the surface plane, turned by
// specular_rotation (1 = 180 degrees): the axis anisotropy stretches along.
float3 ssTangent(uint tri, float3 n, float rotation)
{
	const float3 e1 = gPositions[tri * 3 + 1] - gPositions[tri * 3 + 0];
	const float3 e2 = gPositions[tri * 3 + 2] - gPositions[tri * 3 + 0];
	const float2 d1 = gAttrs[tri * 3 + 1].uv - gAttrs[tri * 3 + 0].uv;
	const float2 d2 = gAttrs[tri * 3 + 2].uv - gAttrs[tri * 3 + 0].uv;
	const float det = d1.x * d2.y - d2.x * d1.y;
	float3 t = (e1 * d2.y - e2 * d1.y) * (det < 0.0 ? -1.0 : 1.0);
	t -= n * dot(n, t);
	if (dot(t, t) < 1e-12) t = cross(n, abs(n.y) < 0.9 ? float3(0, 1, 0) : float3(1, 0, 0));
	t = normalize(t);
	const float3 b = cross(n, t);
	const float a = rotation * 3.14159265;
	return normalize(t * cos(a) + b * sin(a));
}

// ------------------------------------------------------- light tree sampling

// How much light this cluster could plausibly deliver to a point.
//
// Conty Estevez & Kulla, HPG 2018. Power over distance squared is only the
// first term of it; on its own it says a lamp pointing away from you, or one
// behind the surface you are standing on, deserves the sample just as much as
// one shining straight at you. Both extra terms are widened by the angle the
// cluster subtends, so they stay conservative - a cluster is only written off
// when nothing inside it can reach the point.
float nodeImportance(LightNode n, float3 p, float3 nrm)
{
	float3 c = clamp(p, n.bmin, n.bmax);
	float3 d = p - c;
	const float dist2 = max(dot(d, d), 16.0);

	const float3 ctr = (n.bmin + n.bmax) * 0.5;
	const float radius = length(n.bmax - n.bmin) * 0.5;
	const float3 toP = p - ctr;
	const float dc = max(length(toP), 1e-4);
	const float3 wi = toP / dc;					// cluster -> shading point

	// Half-angle the cluster covers as seen from the point.
	const float sinU = saturate(radius / max(dc, radius + 1e-4));
	const float cosU = sqrt(max(0.0, 1.0 - sinU * sinU));

	// Receiver: cos(theta_i - theta_u). Light arriving from behind the
	// surface cannot light it however bright it is.
	const float ci = clamp(dot(nrm, -wi), -1.0, 1.0);
	const float si = sqrt(max(0.0, 1.0 - ci * ci));
	const float recv = max(ci * cosU + si * sinU, 0.0);

	// Emitter: cos(theta - theta_o - theta_u). Skipped for clusters holding a
	// sprite or a two-sided surface, which radiate every way and cannot be
	// bounded by a cone.
	float emit = 1.0;
	if (n.emitTwoSided < 0.5 && n.cosThetaO > -0.999)
	{
		const float ct = clamp(dot(n.axis, wi), -1.0, 1.0);
		const float st = sqrt(max(0.0, 1.0 - ct * ct));
		const float co = clamp(n.cosThetaO, -1.0, 1.0);
		const float so = sqrt(max(0.0, 1.0 - co * co));
		const float cto = ct * co + st * so;			// widen by theta_o
		const float sto = sqrt(max(0.0, 1.0 - cto * cto));
		emit = max(cto * cosU + sto * sinU, 0.0);		// then by theta_u
	}

	// A floor, so nothing that can emit ever gets probability zero - a pdf of
	// zero where the contribution is not zero would lose that light entirely
	// rather than merely sample it rarely.
	return n.power * max(recv * emit, 1e-4) / dist2;
}

// Stochastic light-tree traversal: picks one emissive triangle with
// probability proportional to importance; returns triangle + pick pdf.
bool pickLight(float3 p, float3 nrm, inout RNG rng, out uint tri, out float pdf)
{
	tri = 0;
	pdf = 1.0;
	if (numEmissiveTris == 0) return false;

	uint node = 0;
	for (uint guard = 0; guard < 64; guard++)
	{
		LightNode n = gLightTree[node];
		if (n.params & 0x80000000u)
		{
			tri = n.params & 0x7fffffffu;
			return true;
		}
		uint left = node + 1;
		uint right = n.params;
		float iL = nodeImportance(gLightTree[left], p, nrm);
		float iR = nodeImportance(gLightTree[right], p, nrm);
		float sum = iL + iR;
		if (sum <= 0) return false;
		float pL = iL / sum;
		if (rand(rng) < pL)
		{
			node = left;
			pdf *= pL;
		}
		else
		{
			node = right;
			pdf *= 1.0 - pL;
		}
	}
	return false;
}

// Next-event estimation through the light tree.
// --- resampled importance sampling over the light tree ------------------
//
// The tree picks by cluster BOUNDS, which is a coarse guess even once it
// reaches a leaf. Rather than trust one walk, draw several candidates, work
// out what each would ACTUALLY deliver - real triangle, real distance, real
// cosines, real emission - and keep one in proportion to that. Only the
// survivor costs a shadow ray.
//
// This is the RIS step of ReSTIR (Bitterli et al. 2020); the reservoir it
// fills is carried across frames in sampleEmissiveReSTIR below.

struct LightSample
{
	uint tri;
	float3 lp;			// point on the emitter
	float3 ldir;		// surface -> light, normalised
	float dist;
	float cosS;
	float cosL;
	float area;
};

// Everything except visibility: what this sample would contribute if nothing
// were in the way. This is the target function the reservoir resamples on.
float3 sampleUnshadowed(Surface s, LightSample ls)
{
	// A Standard Surface subsurface wraps light a little past the horizon;
	// ssNee is zero wherever it should be.
	if ((s.ss ? ls.cosS <= -1.0 : ls.cosS <= 0) || ls.cosL <= 0 || ls.area <= 0) return float3(0, 0, 0);
	uint tm = gTriMats[ls.tri];
	RTMaterial mat = gMaterials[tm & TRIMAT_INDEX];
	float3 Le = mat.meanEmission;
	Le *= skyParams.w * mat.emissiveScale * unpackColor(mat.tint).rgb;
	// Fire flickers. Duke's flame frames are all about as bright, so the
	// animation alone hardly moves the light; this does, a little differently
	// for every fire (keyed by where it stands, so one fire's triangles agree).
	if ((tm & TRIMAT_SPRITE) && timePad.y > 0.0)
	{
		const float3 c = (gPositions[ls.tri * 3] + gPositions[ls.tri * 3 + 1] + gPositions[ls.tri * 3 + 2]) / 3.0;
		const uint h = pcg_hash(asuint(floor(c.x / 48.0)) * 73856093u ^ asuint(floor(c.z / 48.0)) * 19349663u);
		const float ph = (h & 0xffff) / 65535.0 * 6.2831853, t = timePad.x;
		const float n = 0.5 * sin(t * 7.3 + ph) + 0.3 * sin(t * 13.1 + ph * 2.0) + 0.2 * sin(t * 23.7 + ph * 3.0);
		Le *= max(0.0, 1.0 + timePad.y * n);
	}
	float denom = max(ls.dist * ls.dist, ls.area);
	if (s.ss)
		return Le * ssNee(s, ls.ldir, ls.cosS) * ls.cosL * ls.area / denom;
	return Le * (s.albedo / 3.14159265) * ls.cosS * ls.cosL * ls.area / denom;
}

// Geometry of one candidate: where on the emitter, and the angles involved.
bool buildLightSample(Surface s, uint tri, inout RNG rng, out LightSample ls)
{
	ls = (LightSample)0;
	ls.tri = tri;
	float3 p0 = gPositions[tri * 3 + 0];
	float3 p1 = gPositions[tri * 3 + 1];
	float3 p2 = gPositions[tri * 3 + 2];
	float r1 = sqrt(rand(rng)), r2 = rand(rng);
	ls.lp = p0 * (1 - r1) + p1 * (r1 * (1 - r2)) + p2 * (r1 * r2);

	float3 ln = cross(p1 - p0, p2 - p0);
	ls.area = length(ln) * 0.5;
	if (ls.area <= 0) return false;
	ln = normalize(ln);

	float3 toL = ls.lp - s.pos;
	ls.dist = max(length(toL), 1e-4);
	ls.ldir = toL / ls.dist;
	ls.cosS = dot(s.normal, ls.ldir);

	uint tm = gTriMats[tri];
	if ((tm & TRIMAT_SPRITE) && stillParams.w < 0.5) ls.cosL = 1.0;
	else if (tm & TRIMAT_SPRITE) ls.cosL = abs(dot(ln, -ls.ldir));	// d3d12_rt_sprite_card
	else
	{
		ls.cosL = dot(ln, -ls.ldir);
		if (tm & TRIMAT_FLIP) ls.cosL = -ls.cosL;
		if (tm & TRIMAT_TWOSIDED) ls.cosL = abs(ls.cosL);
		if (emitFacing == 1) ls.cosL = -ls.cosL;
		else if (emitFacing == 2) ls.cosL = abs(ls.cosL);
	}
	return true;
}

// What the emitter really gives off at the sampled point, relative to the
// average the light was picked by: its texture (and brightmap) there. The
// average keeps the light tree steady while a fire animates; this makes the
// light itself follow the flames - a frame with less fire in it lights less,
// and a transparent corner of the sprite lights nothing.
float3 emitterTexel(LightSample ls)
{
	if (flashParams.w <= 0.0) return float3(1, 1, 1);
	const uint tm = gTriMats[ls.tri];
	RTMaterial mat = gMaterials[tm & TRIMAT_INDEX];
	if (mat.bright < 0) return float3(1, 1, 1);
	const float3 p0 = gPositions[ls.tri * 3 + 0], p1 = gPositions[ls.tri * 3 + 1], p2 = gPositions[ls.tri * 3 + 2];
	const float3 e0 = p1 - p0, e1 = p2 - p0, ep = ls.lp - p0;
	const float d00 = dot(e0, e0), d01 = dot(e0, e1), d11 = dot(e1, e1), dp0 = dot(ep, e0), dp1 = dot(ep, e1);
	const float den = d00 * d11 - d01 * d01;
	if (abs(den) < 1e-12) return float3(1, 1, 1);
	const float b1 = (d11 * dp0 - d01 * dp1) / den, b2 = (d00 * dp1 - d01 * dp0) / den;
	const float2 uv = gAttrs[ls.tri * 3 + 0].uv * (1.0 - b1 - b2) + gAttrs[ls.tri * 3 + 1].uv * b1 + gAttrs[ls.tri * 3 + 2].uv * b2;
	float4 t = mat.tex >= 0 ? sampleMat(mat, mat.tex, uv) : float4(1, 1, 1, 1);
	// Weighted by alpha, like the average it is compared with (RTXMeanEmission):
	// a ray passes straight through the transparent part of a sprite, so that
	// part cannot be giving off light. Measured against brute-force path
	// tracing, counting it lit a wall several times too brightly.
	const float3 e = t.rgb * sampleBright(mat, uv) * (t.a >= 0.5 ? 1.0 : 0.0);
	return clamp(e / max(mat.meanEmission, 1e-3), 0.0, 16.0);
}

// Where a shadow ray towards a light sample has to go. A billboard sprite -
// fire, an explosion - turns to face the camera, and part of it can stick
// through a nearby wall; a point on that part lit the room behind the wall.
// So the ray goes to the sprite's own vertical axis instead: whatever stands
// between the surface and the middle of the fire blocks its light.
void shadowRayTo(Surface s, LightSample ls, out float3 dir, out float len)
{
	float3 target = ls.lp;
	if (gTriMats[ls.tri] & TRIMAT_SPRITE)
	{
		const float3 p0 = gPositions[ls.tri * 3 + 0], p1 = gPositions[ls.tri * 3 + 1], p2 = gPositions[ls.tri * 3 + 2];
		const float2 mn = min(min(p0.xz, p1.xz), p2.xz), mx = max(max(p0.xz, p1.xz), p2.xz);
		target = float3((mn.x + mx.x) * 0.5, ls.lp.y, (mn.y + mx.y) * 0.5);
	}
	const float3 o = s.pos + s.normal * rayBias(s);
	const float3 d = target - o;
	len = length(d);
	dir = d / max(len, 1e-4);
	len = max(len - 1.0, 0.01);
}

// A weighted reservoir: one surviving sample plus the total weight seen.
struct Reservoir
{
	LightSample sample;
	float wsum;			// sum of the weights offered
	float m;			// how many candidates it has seen
	float w;			// the resampling weight of the survivor
};

void reservoirAdd(inout Reservoir r, LightSample ls, float weight, inout RNG rng)
{
	r.wsum += weight;
	r.m += 1.0;
	if (weight > 0 && rand(rng) < weight / max(r.wsum, 1e-9)) r.sample = ls;
}

// Direct lighting for the visible surface, with the choice reused frame to
// frame.
//
// Candidates are resampled as in sampleEmissiveLight, but the survivor is
// SHADOW TESTED BEFORE it is kept, and a survivor that fails is given zero
// weight. The reservoir carried over from last frame is then merged in. That
// is what stops a bright light behind a closed door taking every sample: it
// fails its test, its weight goes to zero, and the visible light held in the
// history wins instead of being re-picked from scratch each frame.
//
// Bitterli et al. 2020, "Spatiotemporal reservoir resampling for real-time ray
// tracing with dynamic direct lighting".
float3 sampleEmissiveReSTIR(Surface s, inout RNG rng, uint2 pixel)
{
	const uint idx = pixel.y * renderSize.x + pixel.x;
	if (numEmissiveTris == 0)
	{
		ReservoirGPU empty = (ReservoirGPU)0;
		empty.tri = 0xffffffffu;
		gResCur[idx] = empty;
		return float3(0, 0, 0);
	}

	// Fresh candidates.
	Reservoir r = (Reservoir)0;
	const uint M = max(1u, min(risCandidates, 32u));
	for (uint c = 0; c < M; c++)
	{
		uint tri; float pickPdf;
		if (!pickLight(s.pos, s.normal, rng, tri, pickPdf) || pickPdf <= 0) continue;
		LightSample ls;
		if (!buildLightSample(s, tri, rng, ls)) continue;
		float target = dot(sampleUnshadowed(s, ls), float3(0.2126, 0.7152, 0.0722));
		reservoirAdd(r, ls, target / pickPdf, rng);
	}

	// One target function for every candidate, history included: the
	// unshadowed contribution.
	//
	// This used to shadow-test the fresh survivor here and set its target to
	// zero when occluded, while the history sample below was merged with no
	// such test. RIS only normalises correctly when every candidate is
	// resampled against the SAME target - mixing a shadowed target for the new
	// candidates with an unshadowed one for the history makes the weights
	// incomparable, and the reservoir's own M no longer describes what went
	// into it. Visibility is applied once, to the winner, further down.
	float targetNew = 0;
	if (r.m > 0 && r.wsum > 0)
		targetNew = dot(sampleUnshadowed(s, r.sample), float3(0.2126, 0.7152, 0.0722));
	float wNew = targetNew > 0 ? (r.wsum / max(r.m, 1.0)) / targetNew : 0.0;

	// Merge last frame's choice for this pixel.
	Reservoir merged = (Reservoir)0;
	merged.sample = r.sample;
	merged.wsum = targetNew * wNew * max(r.m, 1.0);
	merged.m = max(r.m, 1.0);

	if (restirEnabled != 0 && restirHistory != 0)
	{
		ReservoirGPU prev = gResPrev[idx];
		if (prev.tri != 0xffffffffu && prev.W > 0 && prev.M > 0 && prev.tri < numTriangles)
		{
			// Re-evaluate last frame's light against THIS surface: the point
			// moved, so its contribution here is not what it was there.
			LightSample pls = (LightSample)0;
			pls.tri = prev.tri;
			pls.lp = prev.lp;
			float3 p0 = gPositions[prev.tri * 3 + 0];
			float3 p1 = gPositions[prev.tri * 3 + 1];
			float3 p2 = gPositions[prev.tri * 3 + 2];
			float3 ln = cross(p1 - p0, p2 - p0);
			pls.area = length(ln) * 0.5;
			if (pls.area > 0)
			{
				ln = normalize(ln);
				float3 toL = pls.lp - s.pos;
				pls.dist = max(length(toL), 1e-4);
				pls.ldir = toL / pls.dist;
				pls.cosS = dot(s.normal, pls.ldir);
				uint tm = gTriMats[prev.tri];
				if ((tm & TRIMAT_SPRITE) && stillParams.w < 0.5) pls.cosL = 1.0;
				else if (tm & TRIMAT_SPRITE) pls.cosL = abs(dot(ln, -pls.ldir));
				else
				{
					pls.cosL = dot(ln, -pls.ldir);
					if (tm & TRIMAT_FLIP) pls.cosL = -pls.cosL;
					if (tm & TRIMAT_TWOSIDED) pls.cosL = abs(pls.cosL);
					if (emitFacing == 1) pls.cosL = -pls.cosL;
					else if (emitFacing == 2) pls.cosL = abs(pls.cosL);
				}
				float targetPrev = dot(sampleUnshadowed(s, pls), float3(0.2126, 0.7152, 0.0722));
				// Cap the history so one pixel cannot hoard confidence for
				// ever - without it a stale choice outvotes every new
				// candidate and the lighting stops responding to change.
				float prevM = min(prev.M, 20.0 * max(r.m, 1.0));
				float wPrev = targetPrev * prev.W * prevM;
				merged.wsum += wPrev;
				merged.m += prevM;
				if (wPrev > 0 && rand(rng) < wPrev / max(merged.wsum, 1e-9))
				{
					merged.sample = pls;
					targetNew = targetPrev;
				}
			}
		}
	}

	float targetSel = dot(sampleUnshadowed(s, merged.sample), float3(0.2126, 0.7152, 0.0722));
	float Wsel = targetSel > 0 ? (merged.wsum / max(merged.m, 1.0)) / targetSel : 0.0;

	// Visibility of the winner: one ray, and it decides both what this pixel
	// gets and what the history is allowed to keep.
	bool visible = false;
	if (targetSel > 0 && Wsel > 0)
	{
		float3 shDir;
		float shLen;
		shadowRayTo(s, merged.sample, shDir, shLen);
		HitInfo sh = traceRay(s.pos + s.normal * rayBias(s), shDir, shLen, occlusionMask(s));
		visible = !sh.hit;
	}

	// An occluded light must not be carried forward.
	//
	// The reservoir was written before this test, so a pixel whose winner was
	// blocked returned black and still stored that light with its full weight
	// and a confidence that grew every frame. Next frame the history merge
	// weighted it by that confidence, it won again, and the pixel stayed black
	// until a fresh candidate finally outvoted an M of 160 - at which point the
	// pixel snapped back to lit. Pixels doing that out of step with each other
	// is the flicker: measured, it was the whole of it. Turning temporal reuse
	// off left the frame flat to 0.5% peak-to-peak, and on it swung 7-13%.
	//
	// Dropping the sample rather than the whole reservoir would need somewhere
	// to fall back to; there is nowhere, so the entry is invalidated and the
	// next frame starts from fresh candidates - which is what an unoccluded
	// history would have been doing anyway.
	ReservoirGPU outRes = (ReservoirGPU)0;
	outRes.tri = visible ? merged.sample.tri : 0xffffffffu;
	outRes.lp = merged.sample.lp;
	outRes.W = visible ? Wsel : 0.0;
	outRes.M = visible ? merged.m : 0.0;
	gResCur[idx] = outRes;

	if (!visible) return float3(0, 0, 0);
	return sampleUnshadowed(s, merged.sample) * emitterTexel(merged.sample) * Wsel;
}

// depth 0 is the light arriving directly at the surface the eye can see.
//
// Candidates are drawn from the light tree, resampled by what they would
// actually deliver, and only the survivor is shadow tested. Compared with
// taking whatever leaf one tree walk landed on, this stops a cluster's bounds
// approximation deciding the answer, and it costs one shadow ray either way.
float3 sampleEmissiveLight(Surface s, inout RNG rng, uint depth)
{
	if (numEmissiveTris == 0) return float3(0, 0, 0);

	Reservoir r = (Reservoir)0;
	const uint M = max(1u, min(risCandidates, 32u));
	for (uint c = 0; c < M; c++)
	{
		uint tri;
		float pickPdf;
		if (!pickLight(s.pos, s.normal, rng, tri, pickPdf)) continue;
		if (pickPdf <= 0) continue;

		LightSample ls;
		if (!buildLightSample(s, tri, rng, ls)) continue;

		// Offered weight: what it would give, over the chance of proposing it.
		float3 unshadowed = sampleUnshadowed(s, ls);
		float target = dot(unshadowed, float3(0.2126, 0.7152, 0.0722));
		reservoirAdd(r, ls, target / pickPdf, rng);
	}
	if (r.m <= 0 || r.wsum <= 0) return float3(0, 0, 0);

	float3 unshadowed = sampleUnshadowed(s, r.sample);
	float target = dot(unshadowed, float3(0.2126, 0.7152, 0.0722));
	if (target <= 0) return float3(0, 0, 0);

	// The survivor stands for every candidate offered, so its contribution is
	// scaled by the mean offered weight over its own target.
	float W = (r.wsum / r.m) / target;

	float3 shDir;
	float shLen;
	shadowRayTo(s, r.sample, shDir, shLen);
	HitInfo sh = traceRay(s.pos + s.normal * rayBias(s), shDir, shLen, occlusionMask(s));
	if (sh.hit) return float3(0, 0, 0);

	float3 contribution = unshadowed * emitterTexel(r.sample) * W;

	// Not clamped on the directly visible surface.
	//
	// Lights are picked in proportion to power over distance squared and the
	// estimate divides that probability out, so a WEAK light - picked rarely -
	// legitimately returns a large value. Clipping it threw that energy away,
	// and how much was thrown away depended on which other lights were in the
	// tree competing for the same samples. Measured, that made turning a light
	// OFF make the room brighter, and made a wall change brightness when the
	// player walked past a neon sign.
	if (fireflyClamp > 0.0 && depth > 0)
		contribution = min(contribution, fireflyClamp.xxx);
	return contribution;
}

// Sky next-event estimation with a cosine-weighted sample. A ray that ends
// on a parallax-sky surface IS open sky (that is how Build maps expose it).
// --- sky sampled by brightness ------------------------------------------
//
// The dome is a black sky with small bright windows in it: measured, 1% of the
// directions carry 95% of the light. Picking directions by geometry misses
// them almost always, which is why the city lit nothing. These pick directions
// in proportion to how bright they are instead.

// Largest i with cdf[i] <= u, by bisection. The tables are small, so this is
// a handful of steps.
uint cdfSearch(StructuredBuffer<float> cdf, uint base, uint n, float u)
{
	uint lo = 0, hi = n;
	while (lo + 1 < hi)
	{
		uint mid = (lo + hi) >> 1;
		if (cdf[base + mid] <= u) lo = mid; else hi = mid;
	}
	return lo;
}

float2 skyDirToUV(float3 dir)
{
	float u = atan2(dir.x, dir.z) * (1.0 / 6.2831853) + 0.5;
	float v = acos(clamp(dir.y, -1.0, 1.0)) * (1.0 / 3.14159265);
	return float2(u, v);
}

float3 skyUVToDir(float2 uv)
{
	float phi = (uv.x - 0.5) * 6.2831853;
	float theta = uv.y * 3.14159265;
	float st = sin(theta);
	return float3(st * sin(phi), cos(theta), st * cos(phi));
}

// Probability of this direction under the brightness sampling, per steradian.
// Needed to weigh the two strategies against each other.
float skyPdf(float3 dir)
{
	if (skyDistValid == 0) return 0.0;
	float2 uv = skyDirToUV(dir);
	float sinT = sqrt(max(1e-6, 1.0 - dir.y * dir.y));
	uint y = min((uint)(uv.y * SKYDIST_H), SKYDIST_H - 1);
	uint x = min((uint)(uv.x * SKYDIST_W), SKYDIST_W - 1);
	float pv = (gSkyMarginal[y + 1] - gSkyMarginal[y]) * SKYDIST_H;
	uint base = y * (SKYDIST_W + 1);
	float pu = (gSkyConditional[base + x + 1] - gSkyConditional[base + x]) * SKYDIST_W;
	// du dv -> solid angle.
	return (pu * pv) / (2.0 * 3.14159265 * 3.14159265 * sinT);
}

// Draws a direction proportional to sky brightness, and reports its density.
float3 sampleSkyDir(inout RNG rng, out float pdf)
{
	pdf = 0.0;
	uint y = cdfSearch(gSkyMarginal, 0, SKYDIST_H, rand(rng));
	uint base = y * (SKYDIST_W + 1);
	uint x = cdfSearch(gSkyConditional, base, SKYDIST_W, rand(rng));

	// Somewhere inside the chosen cell, so the result is continuous rather
	// than 512x256 fixed directions.
	float2 uv = float2((x + rand(rng)) / SKYDIST_W, (y + rand(rng)) / SKYDIST_H);

	// The density comes from the cell that was actually chosen, not from
	// converting the direction back into a cell. Going back through
	// atan2/acos lands on the neighbouring cell at a boundary, and next to a
	// lit window that cell is black - so the density collapsed to nearly zero
	// on precisely the samples that carried the most light, and each one came
	// back as an enormous spike. That is what made this noisier than the
	// sampling it replaced.
	float pu = (gSkyConditional[base + x + 1] - gSkyConditional[base + x]) * SKYDIST_W;
	float pv = (gSkyMarginal[y + 1] - gSkyMarginal[y]) * SKYDIST_H;
	float sinT = max(sin(uv.y * 3.14159265), 1e-4);
	pdf = (pu * pv) / (2.0 * 3.14159265 * 3.14159265 * sinT);
	return skyUVToDir(uv);
}

// Whether the sky is actually reachable in this direction, by the same rule
// the cosine strategy uses, so the two agree about what counts as sky.
bool skyVisible(Surface s, float3 dir)
{
	HitInfo sh = traceRay(s.pos + s.normal * rayBias(s), dir, 1e30, occlusionMask(s));
	if (sh.hit) return triIsSky(sh.tri);
	return skySealed == 0;
}

// One sample of each strategy, combined with the balance heuristic.
//
// Brightness sampling alone would be worse than what it replaces on a smooth
// sky - all its samples land on the brightest patch, whatever the surface is
// facing - and cosine sampling alone is what could not find the windows.
// Weighting each by how likely the other was to have produced the same
// direction keeps whichever is doing better and costs one extra ray.
float3 sampleSkyLightMIS(Surface s, inout RNG rng)
{
	float3 sum = float3(0, 0, 0);

	// Strategy 1: by brightness.
	if (skyDistValid != 0)
	{
		float pdfE;
		float3 dir = sampleSkyDir(rng, pdfE);
		float cosS = dot(s.normal, dir);
		if (cosS > 0 && pdfE > 0 && skyVisible(s, dir))
		{
			float pdfC = cosS * (1.0 / 3.14159265);
			float w = pdfE / (pdfE + pdfC);
			if (s.ss) sum += w * ssNee(s, dir, cosS) * skyLight(dir) / pdfE;
			else sum += w * s.albedo * skyLight(dir) * cosS / (3.14159265 * pdfE);
		}
	}

	// Strategy 2: by geometry, as before.
	{
		float3 dir = cosineHemisphere(s.normal, rng);
		float cosS = max(dot(s.normal, dir), 0.0);
		float pdfC = cosS * (1.0 / 3.14159265);
		if (pdfC > 0 && skyVisible(s, dir))
		{
			float pdfE = skyPdf(dir);
			float w = (skyDistValid != 0) ? pdfC / (pdfE + pdfC) : 1.0;
			// Cosine sampling cancels its own pdf: albedo/pi * cos / (cos/pi).
			if (s.ss) sum += w * ssNee(s, dir, cosS) * skyLight(dir) / pdfC;
			else sum += w * s.albedo * skyLight(dir);
		}
	}

	// The clamp still applies. With brightness sampling the spikes it exists
	// to catch are far rarer, but a grazing sample can still return a huge
	// value divided by a tiny pdf.
	if (fireflyClamp > 0.0)
		sum = min(sum, fireflyClamp.xxx);
	return sum;
}

float3 sampleSkyLight(Surface s, inout RNG rng)
{
	float3 dir = cosineHemisphere(s.normal, rng);
	HitInfo sh = traceRay(s.pos + s.normal * rayBias(s), dir, 1e30, occlusionMask(s));
	if (sh.hit)
	{
		if (!triIsSky(sh.tri)) return float3(0, 0, 0);
	}
	// A ray that hits nothing at all has left the map. When sky sealing is on
	// every real sky is a surface in the BVH, so escaping means the ray found
	// a hole between sectors - Build levels are not closed solids - and the
	// dome would pour full daylight through it into rooms with no sky in
	// sight. Sky reached through an actual sky surface still counts.
	else if (skySealed != 0) return float3(0, 0, 0);
	float3 contribution = s.albedo * skyLight(dir);
	if (s.ss)
	{
		const float cosS = dot(s.normal, dir);
		contribution = cosS > 0.0 ? ssNee(s, dir, cosS) * skyLight(dir) * (3.14159265 / cosS) : float3(0, 0, 0);
	}
	// The HDRI pushes lit windows far above 1, so a single cosine sample that
	// lands on one returns a huge spike. Emissive sampling has always been
	// clamped; sky sampling was not, and the denoiser turns those spikes into
	// slowly drifting blobs.
	if (fireflyClamp > 0.0)
		contribution = min(contribution, fireflyClamp.xxx);
	return contribution;
}


// ------------------------------------------------------------- light probe
//
// Accounts for every emitter at one point, deterministically. The path tracer
// samples one light per bounce and hides the reasoning in the noise; this
// walks all of them, so "why is this dark" and "who is lighting this" have
// answers rather than guesses. Because it is one pixel, it can afford to be
// exhaustive.
//
// Each emitter is sampled at its centroid rather than randomly, so the answer
// is repeatable and can be compared between frames.
void probePoint(Surface s)
{
	uint count = 0, missed = 0, degenerate = 0;
	if (numEmissiveTris == 0)
	{
		gProbe[0].lightTri = 0;
		return;
	}

	// Full walk of the light tree: every leaf is an emitter.
	//
	// A dropped push is a silently missing light, which is the exact failure
	// this probe exists to diagnose - it once hid the two nearest emitters and
	// made a lit wall look unlit. So only one child is pushed and the other is
	// descended into directly: the stack then holds one entry per level rather
	// than one per node, and cannot overflow on any tree this size. Any
	// shortfall that remains is counted and reported rather than hidden.
	uint stack[64];
	uint sp = 0;
	stack[sp++] = 0;
	while (sp > 0 && count < PROBE_MAX)
	{
		uint node = stack[--sp];
		LightNode n = gLightTree[node];
		while ((n.params & 0x80000000u) == 0)
		{
			if (sp < 63) stack[sp++] = n.params;
			else missed++;
			node = node + 1;
			n = gLightTree[node];
		}

		uint tri = n.params & 0x7fffffffu;
		float3 p0 = gPositions[tri * 3 + 0];
		float3 p1 = gPositions[tri * 3 + 1];
		float3 p2 = gPositions[tri * 3 + 2];
		float3 lp = (p0 + p1 + p2) * (1.0 / 3.0);
		float3 ln = cross(p1 - p0, p2 - p0);
		float area = length(ln) * 0.5;
		// A degenerate triangle emits nothing, but dropping it in silence
		// makes the account short for no stated reason - which reads as a
		// missing light. Counted instead.
		if (area <= 0) { degenerate++; continue; }
		ln = normalize(ln);

		float3 toL = lp - s.pos;
		float dist2 = dot(toL, toL);
		float dist = sqrt(dist2);
		float3 ldir = toL / max(dist, 1e-6);
		float cosS = dot(s.normal, ldir);

		uint tm = gTriMats[tri];
		float cosL;
		if (tm & TRIMAT_SPRITE) cosL = 1.0;
		else
		{
			cosL = dot(ln, -ldir);
			if (tm & TRIMAT_FLIP) cosL = -cosL;
			if (tm & TRIMAT_TWOSIDED) cosL = abs(cosL);
			if (emitFacing == 1) cosL = -cosL;
			else if (emitFacing == 2) cosL = abs(cosL);
		}

		ProbeHit hit;
		hit.lightTri = tri;
		hit.blockerTri = 0xffffffffu;
		hit.dist = dist;
		hit.dir = ldir;
		hit.cosAtLight = cosL;
		hit.contribution = 0;

		// Facing is reported rather than skipped: "this light points away from
		// you" is one of the answers being looked for.
		// An emitter can be the very surface being probed, at distance zero.
		// Shortening the shadow ray by a unit then gives a negative extent,
		// which is not a ray at all and takes the device down with it.
		if (cosS > 0 && cosL > 0 && dist > 1.0)
		{
			HitInfo sh = traceRay(s.pos + s.normal * rayBias(s), ldir, max(dist - 1.0, 0.01), 0x3);
			if (sh.hit)
			{
				hit.blockerTri = sh.tri;
			}
			else
			{
				RTAttr a0 = gAttrs[tri * 3 + 0];
				RTAttr a1 = gAttrs[tri * 3 + 1];
				RTAttr a2 = gAttrs[tri * 3 + 2];
				RTMaterial mat = gMaterials[tm & TRIMAT_INDEX];

				// Averaged over the triangle rather than read at its centroid.
				//
				// The renderer samples a different point every time, so what an
				// emitter delivers is its mean over the surface. Reading one
				// texel in the middle reported zero for any lamp whose glow is
				// off-centre - which is the answer this panel exists to give,
				// gotten wrong.
				float3 Le = float3(0, 0, 0);
				const int kN = 4;
				for (int gi = 0; gi < kN; gi++)
				for (int gj = 0; gj < kN - gi; gj++)
				{
					float b0 = (gi + 0.5) / kN, b1 = (gj + 0.5) / kN;
					float b2 = max(0.0, 1.0 - b0 - b1);
					float2 uv = a0.uv * b0 + a1.uv * b1 + a2.uv * b2;
					float3 t = float3(1, 1, 1);
					if (mat.tex >= 0)
						t = sampleMat(mat, mat.tex, uv).rgb;
					if (mat.bright >= 0)
						t *= sampleBright(mat, uv);
					Le += t;
				}
				Le *= 2.0 / (kN * (kN + 1));
				Le *= skyParams.w * mat.emissiveScale * unpackColor(mat.tint).rgb;
				float denom = max(dist2, area);
				float3 c = Le * (s.albedo / 3.14159265) * cosS * cosL * area / denom;
				hit.contribution = dot(c, float3(0.2126, 0.7152, 0.0722));
			}
		}
		count++;
		gProbe[count] = hit;
	}

	// Direct from emitters is only part of what lights a point, and on its own
	// it can read perfectly steady while the thing that actually changed is
	// the sky or the bounce. Both are measured here too, at the same point, so
	// the three can be compared instead of guessed between.
	//
	// Expensive per sample, but this is one pixel.
	RNG prng; prng.state = pcg_hash(frameIndex * 9781u + 12345u);
	float3 skySum = float3(0, 0, 0);
	// Deliberately modest. All of this runs on ONE thread while the whole
	// dispatch waits for it, and the first version - 128 sky samples plus 96
	// bounces, each firing several rays - took long enough that Windows reset
	// the GPU and the process vanished without a crash dump.
	const uint kSkySamples = 32;
	for (uint si = 0; si < kSkySamples; si++)
		skySum += (skyDistValid != 0 && skyImportance != 0 && skyLightOverride.w < 0.5)
			? sampleSkyLightMIS(s, prng) : sampleSkyLight(s, prng);
	skySum /= kSkySamples;

	// One bounce: what the surfaces this point can see are passing back to it.
	float3 indirectSum = float3(0, 0, 0);
	const uint kIndirect = 24;
	for (uint bi = 0; bi < kIndirect; bi++)
	{
		float3 bdir = cosineHemisphere(s.normal, prng);
		HitInfo bh = traceRay(s.pos + s.normal * rayBias(s), bdir, 1e30, 0x1);
		if (!bh.hit || triIsSky(bh.tri)) continue;
		Surface bs = getSurface(bh, s.pos + s.normal * rayBias(s), bdir);
		float3 at = sampleEmissiveLight(bs, prng, 1);
		at += (skyDistValid != 0 && skyImportance != 0 && skyLightOverride.w < 0.5)
			? sampleSkyLightMIS(bs, prng) : sampleSkyLight(bs, prng);
		// cosine sampling: the cosine and its pdf cancel, leaving albedo.
		indirectSum += s.albedo * at;
	}
	indirectSum /= kIndirect;

	// Anything still on the stack when the loop stopped was never looked at.
	// The header carries what was left out as well as what was found, so a
	// short list reads as "the probe ran out of room" and not as "the scene
	// has no more lights".
	missed += sp;
	ProbeHit header = (ProbeHit)0;
	header.lightTri = count;
	header.blockerTri = missed;
	header.dist = (float)degenerate;
	// The three ways light gets here, as luminance.
	const float3 kY = float3(0.2126, 0.7152, 0.0722);
	header.contribution = dot(skySum, kY);
	header.cosAtLight = dot(indirectSum, kY);
	gProbe[0] = header;
}

// --------------------------------------------------------------------- main

float3 tonemapACES(float3 color)
{
	color *= exposure;
	return saturate((color * (2.51 * color + 0.03)) / (color * (2.43 * color + 0.59) + 0.14));
}

// Average specular reflectivity for a view direction: what Ray Reconstruction
// wants as specular albedo, which is not F0. Verbatim from the appendix of the
// DLSS-RR Integration Guide. alpha is roughness squared.
float3 EnvBRDFApprox2(float3 SpecularColor, float alpha, float NoV)
{
	NoV = abs(NoV);
	// [Ray Tracing Gems, Chapter 32]
	float4 X;
	X.x = 1.f;
	X.y = NoV;
	X.z = NoV * NoV;
	X.w = NoV * X.z;
	float4 Y;
	Y.x = 1.f;
	Y.y = alpha;
	Y.z = alpha * alpha;
	Y.w = alpha * Y.z;
	float2x2 M1 = float2x2(0.99044f, -1.28514f, 1.29678f, -0.755907f);
	float3x3 M2 = float3x3(1.f, 2.92338f, 59.4188f, 20.3225f, -27.0302f, 222.592f, 121.563f, 626.13f, 316.627f);
	float2x2 M3 = float2x2(0.0365463f, 3.32707, 9.0632f, -9.04756);
	float3x3 M4 = float3x3(1.f, 3.59685f, -1.36772f, 9.04401f, -16.3174f, 9.22949f, 5.56589f, 19.7886f, -20.2123f);
	float bias = dot(mul(M1, X.xy), Y.xy) * rcp(dot(mul(M2, X.xyw), Y.xyw));
	float scale = dot(mul(M3, X.xy), Y.xy) * rcp(dot(mul(M4, X.xzw), Y.xyw));
	// This is a hack for specular reflectance of 0
	bias *= saturate(SpecularColor.g * 50);
	return mad(SpecularColor, max(0, scale), max(0, bias));
}

float2 clipToPixel(float4 clip)
{
	float2 ndc = clip.xy / max(clip.w, 1e-4);
	return float2((ndc.x * 0.5 + 0.5) * outputSize.x, (0.5 - ndc.y * 0.5) * outputSize.y);
}

// Primary ray direction for an arbitrary pixel position. Used by the
// selection outline, which needs to know what the neighbouring pixels hit.
float3 primaryRayDir(float2 pixel)
{
	float2 ndc = float2(pixel.x * 2.0 / outputSize.x - 1.0, 1.0 - pixel.y * 2.0 / outputSize.y);
	float4 pNear = mul(float4(ndc, -1, 1), invViewProj);
	float4 pFar = mul(float4(ndc, 1, 1), invViewProj);
	return normalize(pFar.xyz / pFar.w - pNear.xyz / pNear.w);
}

// Is the surface visible at this pixel part of the current selection? The
// selection marker lives in the material tint's alpha byte.
bool selectedAtPixel(float3 origin, float2 pixel)
{
	HitInfo h = traceRay(origin, primaryRayDir(pixel), 1e30, 0x1);
	if (!h.hit || triIsSky(h.tri)) return false;
	return (gMaterials[triMatIndex(h.tri)].tint >> 24) == 0xFD;
}

// Specular reflection stretched along t: the random spread is squashed across
// it, so the reflection blurs along the tangent and stays sharp across.
float3 reflectGlossyAniso(float3 dir, float3 n, float roughness, float3 t, float aniso, inout RNG rng)
{
	float3 r = reflect(dir, n);
	if (roughness <= 0.001) return r;
	float3 d = cosineHemisphere(n, rng);
	const float3 b = cross(n, t);
	d -= b * dot(d, b) * saturate(aniso);
	float3 out_ = normalize(lerp(r, d, roughness * roughness));
	if (dot(out_, n) <= 0) out_ = r;
	return out_;
}

// One scattering event at a Standard Surface vertex: picks coat, sheen,
// specular, transmission or diffuse in proportion to what each reflects here,
// and divides that choice back out. false = nothing scatters, the path ends.
bool ssScatter(Surface s, float3 viewDir, inout RNG rng, inout float3 throughput,
	out float3 bdir, out bool specular, out bool through, inout bool inside, inout float3 sigma)
{
	const RTMaterial m = gMaterials[s.mat];
	const float NV = saturate(dot(s.normal, -viewDir));
	const bool thin = m.thinWalled > 0.5;
	const float n = s.ior >= 1.0 ? s.ior : 1.5;
	// Relative index across this boundary; leaving the medium inverts it.
	const float eta = (inside && !thin) ? 1.0 / n : n;
	const float Fc = m.coat * fresnelDielectric(NV, coatIor(m));
	const float3 coatT = lerp(1.0.xxx, m.coatColor, m.coat) * (1.0 - Fc);
	const float rS = clamp(m.sheenRoughness, 0.07, 1.0);
	const float Es = m.sheen > 0.0 ? m.sheen * sheenAlbedo(NV, rS) : 0.0;
	const float3 wSheen = coatT * Es * m.sheenColor;
	const float3 under = coatT * (1.0 - Es * max3(m.sheenColor));
	const float3 F = ssSpecularFresnel(s, m, NV, eta) * s.reflection;
	const float reflected = saturate(dot(F, float3(0.333, 0.334, 0.333)));
	const float3 rest = under * (1.0 - s.metallic) * (1.0 - reflected);
	const float3 wSpec = under * F;
	const float3 wTrans = rest * m.transmission * ((m.transmissionDepth > 0.0 && !thin) ? 1.0.xxx : m.transmissionColor);
	const float3 wDiff = rest * (1.0 - m.transmission) * s.albedo;

	const float3 third = float3(0.333, 0.334, 0.333);
	const float pC = Fc, pSh = dot(wSheen, third), pSp = dot(wSpec, third), pT = dot(wTrans, third), pD = dot(wDiff, third);
	const float total = pC + pSh + pSp + pT + pD;
	specular = false;
	through = false;
	bdir = s.normal;
	if (total <= 1e-6) return false;
	float u = rand(rng) * total;
	if ((u -= pC) < 0.0)
	{
		bdir = reflectGlossy(viewDir, s.normal, m.coatRoughness, rng);
		throughput *= Fc * total / pC;
		specular = true;
	}
	else if ((u -= pSh) < 0.0)
	{
		// Cosine-sampled: f x cos / pdf = f x pi. Lit by NEE like the diffuse.
		bdir = cosineHemisphere(s.normal, rng);
		const float NL = max(dot(s.normal, bdir), 1e-4);
		const float3 hv = normalize(bdir - viewDir);
		throughput *= coatT * m.sheen * m.sheenColor
			* sheenDV(NL, max(NV, 1e-4), saturate(dot(s.normal, hv)), rS) * 3.14159265 * total / pSh;
	}
	else if ((u -= pSp) < 0.0)
	{
		bdir = m.specularAnisotropy > 0.0
			? reflectGlossyAniso(viewDir, s.normal, s.roughness, ssTangent(s.tri, s.normal, m.specularRotation), m.specularAnisotropy, rng)
			: reflectGlossy(viewDir, s.normal, s.roughness, rng);
		throughput *= wSpec * total / pSp;
		specular = true;
	}
	else if ((u -= pT) < 0.0)
	{
		float3 t = viewDir;			// thin-walled: straight through
		if (!thin)
		{
			t = refract(viewDir, s.normal, 1.0 / eta);
			if (dot(t, t) < 1e-8)
				t = reflect(viewDir, s.normal);		// total internal reflection
			else
			{
				inside = !inside;
				sigma = (inside && m.transmissionDepth > 0.0)
					? -log(max(m.transmissionColor, 1e-4)) / m.transmissionDepth : float3(0, 0, 0);
			}
		}
		const float rT = saturate(s.roughness + m.transmissionExtraRoughness);
		if (rT > 0.001 && dot(t, s.normal) < 0.0)
		{
			const float3 tt = normalize(lerp(t, cosineHemisphere(-s.normal, rng), rT * rT));
			if (dot(tt, s.normal) < 0.0) t = tt;
		}
		bdir = t;
		through = dot(t, s.normal) < 0.0;
		throughput *= wTrans * total / pT;
		specular = true;			// a refracted ray sees lights and sky NEE cannot
	}
	else
	{
		bdir = cosineHemisphere(s.normal, rng);
		float on = 1.0;
		if (m.diffuseRoughness > 0.0)
			on = orenNayar(NV, max(dot(s.normal, bdir), 0.0), dot(bdir, -viewDir), m.diffuseRoughness);
		throughput *= wDiff * on * total / pD;
	}
	return true;
}

// Ray Reconstruction's guides for a Standard Surface: diffuse albedo is what
// the diffuse and sheen reflect, specular albedo what the specular, coat and
// transmission do, roughness the specular lobes' weighted by their energy.
void ssGuides(Surface s, float3 dir, inout float3 diffuseAlbedo, inout float3 specAlbedo, inout float rough)
{
	const RTMaterial m = gMaterials[s.mat];
	const float NV = saturate(dot(s.normal, -dir));
	const float3 coatT = ssCoatTransmit(m, NV);
	const float rS = clamp(m.sheenRoughness, 0.07, 1.0);
	const float Es = m.sheen > 0.0 ? m.sheen * sheenAlbedo(NV, rS) : 0.0;
	const float3 under = coatT * (1.0 - Es * max3(m.sheenColor));
	const float n = s.ior >= 1.0 ? s.ior : 1.5;
	const float f0 = s.noFresnel ? 1.0 : (n - 1.0) * (n - 1.0) / ((n + 1.0) * (n + 1.0));
	const float3 spec = EnvBRDFApprox2(lerp(f0 * m.specularColor, s.albedo, s.metallic),
		s.roughness * s.roughness, NV) * s.reflection * under;
	const float ci = coatIor(m);
	const float cf0 = (ci - 1.0) * (ci - 1.0) / ((ci + 1.0) * (ci + 1.0));
	const float3 coat = EnvBRDFApprox2(cf0.xxx, m.coatRoughness * m.coatRoughness, NV) * m.coat;
	const float3 trans = under * (1.0 - s.metallic) * m.transmission
		* ((m.transmissionDepth > 0.0 && m.thinWalled < 0.5) ? 1.0.xxx : m.transmissionColor);
	diffuseAlbedo = under * (1.0 - s.metallic) * (1.0 - m.transmission) * s.albedo + coatT * Es * m.sheenColor;
	specAlbedo = spec + coat + trans;
	const float eS = max3(spec) + max3(trans), eC = max3(coat);
	if (eS + eC > 1e-4) rough = (eS * s.roughness + eC * m.coatRoughness) / (eS + eC);
}

// Duke's flashlight: a spot light just below the eye, pointing where he
// looks. A point light, so it is sampled directly (no emitter to hit), with a
// shadow ray against the level only - Duke's own shadow body sits around the
// eye and would block it.
float3 sampleFlashlight(Surface s)
{
	if (flashParams.x <= 0.0) return float3(0, 0, 0);
	const float3 fwd = primaryRayDir(float2(outputSize) * 0.5);
	const float3 lp = cameraPos.xyz + fwd * 2.0 + float3(0, 3.0, 0);	// world y runs down
	float3 L = lp - s.pos;
	const float d = length(L);
	if (d < 1e-3) return float3(0, 0, 0);
	L /= d;
	const float cosS = dot(s.normal, L);
	if (cosS <= 0.0) return float3(0, 0, 0);
	const float cone = smoothstep(flashParams.y, flashParams.z, dot(-L, fwd));
	if (cone <= 0.0) return float3(0, 0, 0);
	HitInfo sh = traceRay(s.pos + s.normal * rayBias(s), L, max(d - 1.0, 0.01), sceneMask(s));
	if (sh.hit) return float3(0, 0, 0);
	const float3 brdfCos = s.ss ? ssNee(s, L, cosS) : s.albedo / 3.14159265 * cosS;
	return float3(1.0, 0.95, 0.85) * flashParams.x * cone * brdfCos / max(d * d, 16.0);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID)
{
	if (tid.x >= outputSize.x || tid.y >= outputSize.y) return;

	RNG rng;
	rng.state = pcg_hash(tid.x * 1973 + tid.y * 9277 + frameIndex * 26699);

	float2 pixel = float2(tid.xy) + 0.5;
	if (dlssActive)
	{
		// DLSS is told the jitter that a jittered PROJECTION would have used.
		// Such a matrix shifts the projected scene by +jitter pixels, so the
		// point landing on this pixel is the one that lands at (centre -
		// jitter) unjittered. Sampling at +jitter while reporting +jitter
		// puts every sample on the wrong side of the pixel, which reads as
		// subpixel wobble and drifting denoiser noise.
		pixel -= jitter;
	}
	else if (accumCount > 0)
		pixel += float2(rand(rng), rand(rng)) - 0.5;
	float2 ndc = float2(pixel.x * 2.0 / outputSize.x - 1.0, 1.0 - pixel.y * 2.0 / outputSize.y);

	float4 pNear = mul(float4(ndc, -1, 1), invViewProj);
	float4 pFar = mul(float4(ndc, 1, 1), invViewProj);
	float3 origin = cameraPos.xyz;
	float3 dir = normalize(pFar.xyz / pFar.w - pNear.xyz / pNear.w);

	float3 radiance = float3(0, 0, 0);

	OverlayHit gOverlayHit;
	gOverlayHit.t = 1e30; gOverlayHit.tri = 0; gOverlayHit.bary = float2(0, 0);
	HitInfo h = traceRayEx(origin, dir, 1e30, 0xD, gOverlayHit);
	// A glow-only sprite in front of what the ray hit: its glow, drawn over the
	// denoised picture (CSToneMap).
	float3 overlay = float3(0, 0, 0);
	const bool overlayInFront = gOverlayHit.t < (h.hit ? h.t : 1e30) && gOverlayHit.tri < numTriangles;
	if (overlayInFront)
	{
		HitInfo oh;
		oh.hit = true;
		oh.t = gOverlayHit.t;
		oh.tri = gOverlayHit.tri;
		oh.bary = gOverlayHit.bary;
		overlay = getSurface(oh, origin, dir).emissive;
		if (emissiveDisplay > 0) overlay = min(overlay, emissiveDisplay.xxx);
	}
	gOverlay[tid.xy] = float4(overlay, 0.0);
	// parallax-sky surfaces display as sky (and terminate the ray - they
	// seal the map against overlapping unrelated rooms behind them)
	if (h.hit && triIsSky(h.tri))
		h.hit = false;
	Surface s0 = (Surface)0;
	if (h.hit)
		s0 = getSurface(h, origin, dir);

	if ((pickEnabled & 1) && all(tid.xy == pickPixel))
	{
		// A drop in front is what the click meant.
		const uint pickTri = overlayInFront ? gOverlayHit.tri : h.tri;
		gPick[0] = uint4(overlayInFront || h.hit ? triMatIndex(pickTri) + 1 : 0, frameIndex,
			overlayInFront || h.hit ? pickTri + 1 : 0, 0);
		// The surface itself, not just its name. Selecting a surface anchors
		// the probe to this point, so it keeps answering for the same place
		// while the camera moves - which is the whole reason to select one.
		gPick[1] = asuint(float4(s0.pos, h.hit ? 1.0 : 0.0));
		gPick[2] = asuint(float4(s0.normal, 0.0));
		gPick[3] = asuint(float4(s0.albedo, 0.0));
	}
	// Bit 2 asks for the probe. With the editor open it samples the pixel the
	// editor is picking - the surface being pointed at and selected - so the
	// panel answers for the thing under the cursor. With the editor closed
	// there is no cursor to follow and it samples the crosshair instead.
	//
	// It used to always sample the crosshair, because a probe following the
	// pointer reported whatever it happened to be over when the window was
	// unfocused. That is the wrong trade while someone is actually using the
	// editor: pointing at a surface is how you ask about it.
	if (pickEnabled & 2)
	{
		if (probeAnchored != 0)
		{
			// A selected surface: one thread probes the anchored world point,
			// wherever the camera happens to be looking.
			if (all(tid.xy == uint2(0, 0)))
			{
				Surface a = (Surface)0;
				a.pos = probeAnchorPos.xyz;
				a.normal = normalize(probeAnchorNormal.xyz);
				a.albedo = probeAnchorAlbedo.rgb;
				a.roughness = 1.0;
				probePoint(a);
			}
		}
		else if (all(tid.xy == outputSize / 2))
		{
			// Nothing selected: fall back to the crosshair.
			if (h.hit) probePoint(s0);
			else gProbe[0].lightTri = 0;
		}
	}

	// editor selection highlight (0xFD), marker in the tint alpha. Hover is
	// deliberately not tinted: it repaints whatever the crosshair crosses.
	uint highlight = 0;
	if (pickEnabled && h.hit)
		highlight = gMaterials[triMatIndex(h.tri)].tint >> 24;

	// Outline rather than fill: a filled tint hides the very lighting being
	// edited. A pixel is on the outline when it differs from a neighbour in
	// selection membership. Edit mode pauses the game, so the extra primary
	// rays this costs are affordable.
	bool onOutline = false;
	if (pickEnabled)
	{
		bool self = (highlight == 0xFD);
		const float w = 2.0;
		float2 p = float2(tid.xy) + 0.5;
		onOutline =
			(selectedAtPixel(origin, p + float2(w, 0)) != self) ||
			(selectedAtPixel(origin, p - float2(w, 0)) != self) ||
			(selectedAtPixel(origin, p + float2(0, w)) != self) ||
			(selectedAtPixel(origin, p - float2(0, w)) != self);
	}

	if (!h.hit)
	{
		radiance = skyRadiance(dir);
	}
	else if (mode == 6)
	{
		// Triangles: each its own colour, edges in white - shows how a surface
		// was actually cut up (sector triangulation, displacement grids).
		const uint m = h.tri;
		const float3 c = float3((pcg_hash(m) & 0xff) / 255.0, (pcg_hash(m * 7) & 0xff) / 255.0, (pcg_hash(m * 31) & 0xff) / 255.0);
		const float edge = min(min(h.bary.x, h.bary.y), 1.0 - h.bary.x - h.bary.y);
		radiance = edge < 0.03 ? float3(1, 1, 1) : c * 0.6;
	}
	else if (mode == 2)
	{
		uint m = triMatIndex(h.tri);
		radiance = float3((pcg_hash(m) & 0xff) / 255.0, (pcg_hash(m * 7) & 0xff) / 255.0, (pcg_hash(m * 31) & 0xff) / 255.0);
	}
	else if (mode == 1)
	{
		radiance = s0.albedo * s0.shade.rgb;
	}
	else if (mode == 4)
	{
		// Shadow-caster view. Sprite shadow proxies sit in their own instance
		// mask and are never drawn, so an occluder that darkens a room has
		// nothing on screen to point at. Here they are drawn, in red, over a
		// dimmed scene: whatever is red is casting a shadow while invisible.
		RayDesc pr;
		pr.Origin = origin; pr.Direction = dir; pr.TMin = 0.01; pr.TMax = 1e30;
		RayQuery<RAY_FLAG_NONE> pq;
		pq.TraceRayInline(gScene, RAY_FLAG_NONE, 0x2, pr);
		while (pq.Proceed())
		{
			if (pq.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
				pq.CommitNonOpaqueTriangleHit();
		}
		radiance = s0.albedo * s0.shade.rgb * 0.15;
		if (pq.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
		{
			// Nearer than the visible surface means it is in front of what you
			// can see, which is exactly the case that produces a mystery shadow.
			float pt = pq.CommittedRayT();
			float shade = saturate(1.0 - pt / 4000.0);
			radiance = float3(0.15, 0.02, 0.02) + float3(0.85, 0.1, 0.1) * shade;
		}
	}
	else if (mode == 3)
	{
		// emissive-only debug view: all other geometry hidden. The BACK of a
		// one-sided emitter renders solid red - if a light that should work
		// shows red, its facing is wrong.
		HitInfo eh = traceRayEmissive(origin, dir);
		if (eh.hit)
		{
			Surface es = getSurface(eh, origin, dir);
			uint tm = gTriMats[eh.tri];
			float3 p0 = gPositions[eh.tri * 3 + 0];
			float3 p1 = gPositions[eh.tri * 3 + 1];
			float3 p2 = gPositions[eh.tri * 3 + 2];
			float3 ln = normalize(cross(p1 - p0, p2 - p0));
			if (tm & TRIMAT_FLIP) ln = -ln;
			bool back = !(tm & TRIMAT_TWOSIDED) && dot(ln, -dir) < 0;
			radiance = back ? float3(2.0, 0.05, 0.05)
				: max(min(es.emissive, 8.0.xxx), es.albedo * 0.03);
		}
		else
		{
			radiance = float3(0, 0, 0);
		}
	}
	else
	{
		Surface s = s0;
		float3 throughput = float3(1, 1, 1);
		// Light that reached the eye only after bouncing off something else -
		// everything the first hit did NOT get directly. Accumulated alongside
		// the real image so mode 5 can show it on its own; costs one add per
		// contribution and nothing at all in mode 0.
		float3 giOnly = float3(0, 0, 0);
		// Emissive surfaces LIGHT at full strength (via NEE below) but
		// DISPLAY clamped: extreme HDR values shimmer under the denoiser.
		radiance = emissiveDisplay > 0 ? min(s.emissive, emissiveDisplay.xxx) : s.emissive;
		radiance += s.albedo * s.shade.rgb * (skyParams.z + (triIsHud(s.tri) ? timePad.z : 0.0));	// authored-shade ambient crutch

		float3 viewDir = dir;
		// Standard Surface transmission: whether the path is inside a
		// refracting medium, and how fast that medium absorbs (Beer-Lambert,
		// per world unit). The indirect boost waits for the first scattering
		// that is not a pass through glass, so a room seen through a window is
		// as bright as the same room seen directly.
		bool inside = false;
		float3 sigma = float3(0, 0, 0);
		bool boostPending = true;
		for (uint bounce = 0; ; bounce++)
		{
			// Metals have no diffuse lobe, so next-event estimation - which
			// only covers the diffuse part - is weighted down accordingly.
			float diffuseWeight = 1.0 - s.metallic;
			// Standard Surface weighs its own lobes inside ssNee.
			if (s.ss) diffuseWeight = ssHasNee(s) ? 1.0 : 0.0;
			if (diffuseWeight > 0.001)
			{
				float3 nee = float3(0, 0, 0);
				// Reference mode (d3d12_rt_reference): no light sampling at all -
				// emitters count only when a bounce ray happens to hit them, below.
				// Slow to converge, but it shares none of the light-sampling code,
				// so it is what that code has to agree with.
				if (stillParams.z > 0.5) {}
				else if (bounce == 0 && restirEnabled != 0)
				{
					// One reservoir per pixel, so this is not repeated per
					// sample - the reuse is what raises the effective count.
					nee += sampleEmissiveReSTIR(s, rng, tid.xy) * lightSamples;
				}
				else
				{
					for (uint ls = 0; ls < lightSamples; ls++)
						nee += sampleEmissiveLight(s, rng, bounce);
				}
				float3 addNee = throughput * diffuseWeight * nee / lightSamples;
				radiance += addNee;
				if (bounce > 0) giOnly += addNee;
				float3 skyNee = float3(0, 0, 0);
				for (uint ss = 0; ss < skySamples; ss++)
					skyNee += (skyDistValid != 0 && skyImportance != 0 && skyLightOverride.w < 0.5)
						? sampleSkyLightMIS(s, rng) : sampleSkyLight(s, rng);
				float3 addSky = throughput * diffuseWeight * skyNee / skySamples;
				radiance += addSky;
				if (bounce > 0) giOnly += addSky;
				if (flashParams.x > 0.0 && stillParams.z < 0.5)
				{
					float3 addFlash = throughput * diffuseWeight * sampleFlashlight(s);
					radiance += addFlash;
					if (bounce > 0) giOnly += addFlash;
				}
			}
			if (bounce >= maxBounces) break;

			// Pick a lobe. Smooth and metallic surfaces reflect; rough
			// dielectrics scatter. The chosen lobe's weight is divided out so
			// the estimator stays unbiased.
			// No specular lobe at all unless the material was authored with
			// one. Otherwise Fresnel drives grazing angles toward 1 and every
			// untouched surface in the level picks up a sheen.
			float3 bdir;
			bool specular;
			bool through = false;		// went through the surface (transmission)
			if (s.ss)
			{
				if (!ssScatter(s, viewDir, rng, throughput, bdir, specular, through, inside, sigma))
					break;
			}
			else
			{
				float specProb = 0.0;
				float3 F = float3(0, 0, 0);
				if (s.hasSurface)
				{
					F = surfaceFresnel(s, saturate(dot(s.normal, -viewDir))) * s.reflection;
					// A fully rough surface has no separate specular lobe - it is
					// the diffuse bounce. Halving it instead left half a mirror on
					// every rough material, so setting metallic to almost nothing
					// still made the object reflective.
					// Roughness only blurs the reflection; how much there is, is the
					// reflection setting (in F). Scaling by (1 - roughness) as well
					// meant a surface left at roughness 1 reflected nothing at all,
					// whatever its reflection said.
					specProb = clamp(dot(F, float3(0.333, 0.334, 0.333)), 0.0, 0.95);
				}

				specular = rand(rng) < specProb;
				if (specular)
				{
					bdir = reflectGlossy(viewDir, s.normal, s.roughness, rng);
					throughput *= F / max(specProb, 1e-3);
				}
				else
				{
					bdir = cosineHemisphere(s.normal, rng);
					// What is reflected is not also scattered: the diffuse part gets
					// what the Fresnel reflection leaves, or a reflective surface
					// gave back more light than reached it (measured: a rough
					// reflective floor brightened the whole view by 65%).
					const float reflected = saturate(dot(F, float3(0.333, 0.334, 0.333)));
					throughput *= s.albedo * (1.0 - s.metallic) * (1.0 - reflected) / max(1.0 - specProb, 1e-3);
				}
			}

			// Everything gathered from here on reached the eye by bouncing,
			// so the indirect multiplier is applied once, to the throughput,
			// as the path leaves the first surface. Scaling each bounce's
			// contribution separately would compound it - two bounces would
			// get the boost squared - and scaling anything at bounce 0 would
			// be boosting direct light.
			if (boostPending && !through)
			{
				throughput *= max(giBoost, 0.0);
				boostPending = false;
			}

			float3 prevPos = s.pos + s.normal * (through ? -rayBias(s) : rayBias(s));
			HitInfo bh = traceRay(prevPos, bdir, 1e30, sceneMask(s));
			if (inside && bh.hit) throughput *= exp(-sigma * bh.t);
			if (!bh.hit || triIsSky(bh.tri))
			{
				// A mirror must show the sky it is pointed at - the picture,
				// not the light override; the diffuse lobe already had it from NEE.
				if (specular)
				{
					float3 addSpec = throughput * skyRadiance(bdir);
					radiance += addSpec;
					giOnly += addSpec;		// reached by reflection: indirect
				}
				break;
			}
			viewDir = bdir;
			s = getSurface(bh, prevPos, bdir);
			// Emission reached by the diffuse lobe is already counted by NEE;
			// along a specular ray it is not, so a mirror shows light sources.
			// In reference mode there is no NEE, so every hit counts, unclamped.
			if (stillParams.z > 0.5)
			{
				// The light a surface throws (emissiveScale), not how bright it is
				// drawn (glow): that is what light sampling uses.
				RTMaterial em = gMaterials[triMatIndex(bh.tri)];
				float3 addEm = (em.bright >= 0 && em.glowScale > 0) ? throughput * s.emissive * (em.emissiveScale / em.glowScale) : throughput * s.emissive;
				radiance += addEm;
				giOnly += addEm;
			}
			else if (specular)
			{
				float3 addEm = throughput * (emissiveDisplay > 0 ? min(s.emissive, emissiveDisplay.xxx) : s.emissive);
				radiance += addEm;
				giOnly += addEm;
			}
		}

		// Mode 5: only the bounced light, scaled up so it can be looked at.
		//
		// Global illumination here is correct and small - each bounce carries
		// about the surface albedo of the one before, so measured at one view
		// the first bounce was +34.5% of the image, the second +9.9% and the
		// third +3.1%. That is the right series, and it is also why staring at
		// the finished frame and toggling the bounce count tells you nothing:
		// a 10% change on an image averaging 2.3 out of 255 is not something
		// an eye can find. This shows the same energy on its own instead of
		// buried under the direct light, which is the only way to actually see
		// what a bounce did.
		if (mode == 5)
			radiance = giOnly * max(giViewScale, 0.0);
	}

	// sanitize: NaN/Inf poison temporal denoisers permanently
	radiance = min(radiance, 20000.0.xxx);
	if (any(isnan(radiance)) || any(isinf(radiance)))
		radiance = float3(0, 0, 0);

	if (dlssActive)
	{
		// HDR radiance + guide buffers for DLSS Ray Reconstruction. The
		// selection outline is not radiance: it rides in the albedo's unused
		// alpha and is drawn after RR, which would otherwise smear it.
		gGBColor[tid.xy] = float4(radiance, 1.0);
		// Ray Reconstruction demodulates by these, so they must describe the
		// surface: a metal has no diffuse albedo and reflects its own colour.
		// Where nothing was hit they take the values the integration guide
		// gives for sky.
		float3 diffuseAlbedo = h.hit ? s0.albedo * (1.0 - s0.metallic) : float3(0.5, 0.5, 0.5);
		float3 specAlbedo = float3(0, 0, 0);
		// The same reflection the integrator above takes, blurred by roughness.
		if (h.hit && s0.hasSurface)
			specAlbedo = EnvBRDFApprox2(specularF0(s0), s0.roughness * s0.roughness, dot(s0.normal, dir)) * s0.reflection;
		float guideRough = h.hit ? s0.roughness : 0.0;
		if (h.hit && s0.ss)
			ssGuides(s0, dir, diffuseAlbedo, specAlbedo, guideRough);
		gGBAlbedo[tid.xy] = float4(diffuseAlbedo, onOutline ? 1.0 : 0.0);
		gGBSpec[tid.xy] = float4(specAlbedo, 0.0);
		gGBNormals[tid.xy] = float4(h.hit ? s0.normal : float3(0, 0, 0), 0.0);
		gGBRough[tid.xy] = guideRough;

		float3 depthPos = h.hit ? s0.pos : origin + dir * 30000.0;
		float4 viewPos = mul(float4(depthPos, 1.0), viewMatrix);
		gGBDepth[tid.xy] = max(0.05, -viewPos.z);		// GL view space looks down -z

		// Both ends are the same point projected the same way, through the
		// unjittered cameras, so a still camera cancels exactly: subtracting a
		// pixel position instead left floating point residue on every pixel.
		// The sky is a direction (w = 0), so only rotation moves it. A surface
		// that moved was somewhere else last frame: the same point of the
		// triangle, at where its corners were.
		float4 now = h.hit ? float4(s0.pos, 1.0) : float4(dir, 0.0);
		float4 was = now;
		if (h.hit)
		{
			float bw = 1.0 - h.bary.x - h.bary.y;
			was.xyz -= gAttrs[h.tri * 3 + 0].motion * bw
				+ gAttrs[h.tri * 3 + 1].motion * h.bary.x
				+ gAttrs[h.tri * 3 + 2].motion * h.bary.y;
		}
		gGBMotion[tid.xy] = clipToPixel(mul(was, prevViewProj)) - clipToPixel(mul(now, curViewProj));
	}
	else
	{
		// accumulation fallback: accumulate CLEAN radiance; the editor
		// highlight is blended after averaging so it never pollutes shading
		float4 acc = accumCount > 0 ? gAccum[tid.xy] : float4(0, 0, 0, 0);
		acc += float4(radiance, 1.0);
		gAccum[tid.xy] = acc;
		float3 color = acc.rgb / acc.a + overlay;
		if (onOutline)
			color = float3(0.1, 4.0, 0.3);
		gOutput[tid.xy] = float4(tonemapACES(color), 1.0);
	}
}

// Post-DLSS tonemap: denoised HDR (target res) -> LDR output.
[numthreads(8, 8, 1)]
void CSToneMap(uint3 tid : SV_DispatchThreadID)
{
	if (tid.x >= outputSize.x || tid.y >= outputSize.y) return;

	// The render-resolution pixel under this output pixel.
	uint2 rp = min(uint2((float2(tid.xy) + 0.5) * float2(renderSize) / float2(outputSize)), renderSize - 1);
	if (dlssView != 0)
	{
		float3 v = float3(0, 0, 0);
		if (dlssView == 1) v = float3(abs(gGBMotion[rp]) / 8.0, 0.0);
		else if (dlssView == 2) v = gGBAlbedo[rp].rgb;
		else if (dlssView == 3) v = gGBSpec[rp].rgb;
		else if (dlssView == 4) v = gGBNormals[rp].xyz * 0.5 + 0.5;
		else if (dlssView == 5) v = gGBRough[rp].xxx;
		else if (dlssView == 6) v = saturate(log2(max(gGBDepth[rp], 1.0)) / 13.0).xxx;	// 1..8192 units, log
		gOutput[tid.xy] = float4(v, 1.0);
		return;
	}

	// While this pixel is not changing, average what RR returns. It starts over
	// when something moved here or the light really changed (a jump larger than
	// RR's own wander), and the cap keeps anything subtler from lagging by more
	// than about a second.
	// From d3d12_rt_still_frames / d3d12_rt_still_change: a long average is calm
	// but flattens a flickering fire into a steady glow.
	const float STILL_MAX_FRAMES = max(stillParams.x, 1.0);
	const float STILL_MAX_CHANGE = max(stillParams.y, 0.01);
	const float3 rr = gDlssOut[tid.xy].rgb;
	float4 acc = accumCount > 0 ? gAccum[tid.xy] : float4(0, 0, 0, 0);
	if (acc.a > 0.0)
	{
		const float3 lumaWeights = float3(0.2126, 0.7152, 0.0722);
		const float was = dot(acc.rgb / acc.a, lumaWeights);
		if (any(abs(gGBMotion[rp]) > 0.01)
			|| abs(dot(rr, lumaWeights) - was) > STILL_MAX_CHANGE * was + 1e-3)
			acc = float4(0, 0, 0, 0);
		else if (acc.a >= STILL_MAX_FRAMES)
			acc *= (STILL_MAX_FRAMES - 1.0) / STILL_MAX_FRAMES;
	}
	acc += float4(rr, 1.0);
	gAccum[tid.xy] = acc;
	// The overlay is at render resolution: read between its texels, where this
	// pixel's point lies (each was traced at its centre minus the jitter), or
	// a drop is a block of pixels that shifts with the jitter.
	float3 overlay = float3(0, 0, 0);
	{
		const float2 o = (float2(tid.xy) + 0.5) * float2(renderSize) / float2(outputSize) - 0.5 + jitter;
		const int2 b = int2(floor(o));
		const float2 f = o - float2(b);
		const int2 hi = int2(renderSize) - 1;
		overlay = lerp(lerp(gOverlay[clamp(b, 0, hi)].rgb, gOverlay[clamp(b + int2(1, 0), 0, hi)].rgb, f.x),
			lerp(gOverlay[clamp(b + int2(0, 1), 0, hi)].rgb, gOverlay[clamp(b + int2(1, 1), 0, hi)].rgb, f.x), f.y);
	}
	float3 color = acc.rgb / acc.a + overlay;
	if (gGBAlbedo[rp].a > 0.5)
		color = float3(0.1, 4.0, 0.3);		// selection outline
	gOutput[tid.xy] = float4(tonemapACES(color), 1.0);
}

