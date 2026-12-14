#pragma once

#include "hwrenderer/data/hw_renderstate.h"

#include <d3d12.h>

class D3D12RenderDevice;

// M1 render state: records real 2D draw calls (hw_draw2d.cpp) into the
// device's frame command list. 3D scene submission stays inert - the scene
// will be path traced, not rasterized.

class D3D12RenderState : public FRenderState
{
public:
	D3D12RenderState(D3D12RenderDevice* device);

	void ClearScreen() override;
	void Draw(int dt, int index, int count, bool apply = true) override;
	void DrawIndexed(int dt, int index, int count, bool apply = true) override;

	bool SetDepthClamp(bool on) override
	{
		bool lastValue = mDepthClamp;
		mDepthClamp = on;
		return lastValue;
	}
	void SetDepthMask(bool on) override { mDepthWrite = on; }
	void SetDepthFunc(int func) override { mDepthFunc = func; }
	void SetDepthRange(float min, float max) override {}
	void SetColorMask(bool r, bool g, bool b, bool a) override
	{
		mColorMask = (r ? 1 : 0) | (g ? 2 : 0) | (b ? 4 : 0) | (a ? 8 : 0);
	}
	void SetStencil(int offs, int op, int flags = -1) override;
	void SetCulling(int mode) override {}
	void EnableClipDistance(int num, bool state) override {}
	void Clear(int targets) override;
	void EnableStencil(bool on) override { mStencilEnabled = on; }
	void SetScissor(int x, int y, int w, int h) override;
	void SetViewport(int x, int y, int w, int h) override;
	void EnableDepthTest(bool on) override { mDepthTest = on; }
	void EnableMultisampling(bool on) override {}
	void EnableLineSmooth(bool on) override {}
	void EnableDrawBuffers(int count, bool apply = false) override {}

	// Called by D3D12DataBuffer::BindRange for the viewpoint uniform block.
	void SetViewpointConstants(D3D12_GPU_VIRTUAL_ADDRESS address, const void* data);

private:
	bool Apply(int dt);

	D3D12RenderDevice* mDevice;

	bool mDepthClamp = true;
	bool mDepthTest = false;
	bool mDepthWrite = true;
	int mDepthFunc = 0;		// DF_Less
	bool mStencilEnabled = false;
	uint8_t mColorMask = 0xF;
	int mStencilRefOffs = 0;
	int mStencilOp = 0;

	bool mScissorSet = false;
	D3D12_RECT mScissor = {};
	bool mViewportSet = false;
	D3D12_VIEWPORT mViewport = {};

	D3D12_GPU_VIRTUAL_ADDRESS mViewpointAddress = 0;
	D3D12_GPU_VIRTUAL_ADDRESS mSceneViewpointAddress = 0;	// first perspective viewpoint of the frame
	bool mCurrentViewpointIsScene = false;
	bool mCurrentViewpointPerspective = false;

	bool CaptureSceneDraw(int dt, int index, int count);
};
