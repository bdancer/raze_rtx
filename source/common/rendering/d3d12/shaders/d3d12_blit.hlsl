// Raze RTX - fullscreen composite of the path tracer output.
// Reuses the graphics root signature (t0 table, s0 sampler).

Texture2D tex : register(t0);
SamplerState samp : register(s0);

struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

VSOut VSBlit(uint id : SV_VertexID)
{
	VSOut o;
	float2 uv = float2((id << 1) & 2, id & 2);
	o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
	o.uv = uv;
	return o;
}

float4 PSBlit(VSOut i) : SV_Target
{
	return float4(tex.SampleLevel(samp, i.uv, 0).rgb, 1.0);
}
