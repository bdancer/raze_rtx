// Raze RTX - D3D12 raster pipeline (2D/UI + fallback scene raster).
// Replicates the 2D-relevant subset of shaders/glsl/main.fp exactly,
// including its TM_INVERSE channel-order quirk, so output matches GL/Vulkan.

#pragma pack_matrix(column_major)

cbuffer DrawCB : register(b0)
{
	float4x4 uModelMatrix;
	float4x4 uTextureMatrix;
	float4 uVertexColor;
	float4 uObjectColor;
	float4 uAddColor;
	float4 uFogColor;
	float uDesaturationFactor;
	float uAlphaThreshold;
	float uScreenFade;
	int uTextureMode;
	int uFlags;
	float3 cbpadding;
};

// First entries of HWViewpointUniforms; the rest is not needed here.
cbuffer ViewpointCB : register(b1)
{
	float4x4 mProjectionMatrix;
	float4x4 mViewMatrix;
	float4x4 mNormalViewMatrix;
	float4 mCameraPos;
	float4 mClipLine;
};

Texture2D tex : register(t0);
SamplerState sampClamp : register(s0);
SamplerState sampWrap : register(s1);

struct VSOut
{
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
	float4 color : COLOR0;
};

VSOut TransformVertex(float3 inpos, float2 inuv, float4 incolor)
{
	VSOut o;
	float4 wp = float4(inpos, 1.0);
	if (uFlags & 2)
		wp = mul(uModelMatrix, wp);
	o.pos = mul(mProjectionMatrix, mul(mViewMatrix, wp));
	// The engine's matrices target OpenGL clip space (z in [-w, w]);
	// remap to D3D's [0, w].
	o.pos.z = (o.pos.z + o.pos.w) * 0.5;
	float4 uv4 = float4(inuv, 0.0, 1.0);
	if (uFlags & 4)
		uv4 = mul(uTextureMatrix, uv4);
	o.uv = uv4.xy;
	o.color = incolor;
	return o;
}

struct VSInColor
{
	float3 pos : POSITION;
	float2 uv : TEXCOORD0;
	float4 color : COLOR0;
};

VSOut VSMainColor(VSInColor i)
{
	return TransformVertex(i.pos, i.uv, i.color);
}

struct VSInNoColor
{
	float3 pos : POSITION;
	float2 uv : TEXCOORD0;
};

VSOut VSMainNoColor(VSInNoColor i)
{
	return TransformVertex(i.pos, i.uv, uVertexColor);
}

float grayscale(float4 color)
{
	return dot(color.rgb, float3(0.3, 0.56, 0.14));
}

float4 dodesaturate(float4 texel, float factor)
{
	if (factor != 0.0)
	{
		float gray = grayscale(texel);
		return lerp(texel, float4(gray, gray, gray, texel.a), factor);
	}
	return texel;
}

// Replicates getTexel() from shaders/glsl/main.fp for this feature set.
float4 getTexel(float2 st)
{
	float4 texel;
	if (uFlags & 1)
	{
		if (uFlags & 16)
			texel = tex.Sample(sampWrap, st);
		else
			texel = tex.Sample(sampClamp, st);
	}
	else
	{
		texel = float4(1.0, 1.0, 1.0, 1.0);
	}

	int mode = uTextureMode & 0xffff;
	if (mode == 1)			// TM_STENCIL
		texel.rgb = float3(1.0, 1.0, 1.0);
	else if (mode == 2)		// TM_OPAQUE
		texel.a = 1.0;
	else if (mode == 3)		// TM_INVERSE (GLSL swaps g/b here; replicated)
		texel = float4(1.0 - texel.r, 1.0 - texel.b, 1.0 - texel.g, texel.a);
	else if (mode == 4)		// TM_ALPHATEXTURE
	{
		float gray = grayscale(texel);
		texel = float4(1.0, 1.0, 1.0, gray * texel.a);
	}
	else if (mode == 5)		// TM_CLAMPY
	{
		if (st.y < 0.0 || st.y > 1.0)
			texel.a = 0.0;
	}
	else if (mode == 6)		// TM_OPAQUEINVERSE
		texel = float4(1.0 - texel.r, 1.0 - texel.b, 1.0 - texel.g, 1.0);
	else if (mode == 7)		// TM_FOGLAYER / TM_FIXEDCOLORMAP
		return texel;

	if ((uTextureMode & 0x80000) != 0)	// TEXF_ClampY
	{
		if (st.y < 0.0 || st.y > 1.0)
			texel.a = 0.0;
	}

	texel.rgb += uAddColor.rgb;
	texel *= uObjectColor;
	return dodesaturate(texel, uDesaturationFactor);
}

float4 PSMain(VSOut i) : SV_Target
{
	float4 frag = getTexel(i.uv);

	if (frag.a <= uAlphaThreshold) discard;

	if ((uTextureMode & 0xffff) == 7)	// TM_FIXEDCOLORMAP in 2D
	{
		float gray = grayscale(frag);
		float4 cm = (uObjectColor + gray * (uAddColor - uObjectColor)) * 2.0;
		frag = float4(saturate(cm.rgb), frag.a);
	}
	frag = frag * i.color;
	if (uFlags & 8)						// special 2D 'fog' color overlay
		frag.rgb = frag.rgb + uFogColor.rgb;

	return float4(frag.rgb * uScreenFade, frag.a);
}
