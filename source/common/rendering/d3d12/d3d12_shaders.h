#pragma once

// Shared CPU-side definitions for the D3D12 shaders. The HLSL itself lives
// in shaders/d3d12_*.hlsl, copied next to the executable at build time and
// loaded (and compiled) at runtime - see D3D12LoadShaderSource.

// Must match the DrawCB cbuffer in shaders/d3d12_2d.hlsl (16-byte packing).
struct Draw2DConstants
{
	float modelMatrix[16];
	float textureMatrix[16];
	float vertexColor[4];		// used by the no-color-attribute vertex shader
	float objectColor[4];
	float addColor[4];
	float fogColor[4];
	float desaturationFactor;
	float alphaThreshold;
	float screenFade;
	int textureMode;
	int flags;
	float padding[3];
};

enum EDraw2DFlags
{
	D2DF_TextureEnabled = 1,
	D2DF_ModelMatrix = 2,
	D2DF_TextureMatrix = 4,
	D2DF_Fog2D = 8,
	D2DF_WrapSampler = 16,
};
