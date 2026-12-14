#pragma once

#include "win32basevideo.h"
#include "c_cvars.h"
#include "d3d12/d3d12_renderdevice.h"

EXTERN_CVAR(Bool, vid_fullscreen)

//==========================================================================
//
//
//
//==========================================================================

class Win32D3D12Video : public Win32BaseVideo
{
public:
	void Shutdown() override
	{
	}

	DFrameBuffer* CreateFrameBuffer() override
	{
		return new D3D12RenderDevice(m_hMonitor, vid_fullscreen);
	}
};
