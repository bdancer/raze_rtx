#pragma once

#include "colorf.h"

// The widgets' colours: B&B Lab ink, paper and signal orange.
namespace Palette
{
	inline Colorf Ink() { return Colorf::fromRgba8(21, 21, 26); }		// window
	inline Colorf Panel() { return Colorf::fromRgba8(28, 28, 34); }		// lists and edit boxes
	inline Colorf Raise() { return Colorf::fromRgba8(36, 36, 43); }		// headers, a hot button
	inline Colorf Hover() { return Colorf::fromRgba8(32, 32, 39); }		// a row under the pointer
	inline Colorf Selected() { return Colorf::fromRgba8(42, 42, 50); }	// the selected row
	inline Colorf Line() { return Colorf::fromRgba8(51, 51, 59); }		// frames
	inline Colorf Graphite() { return Colorf::fromRgba8(58, 58, 64); }	// control borders, scrollbar thumbs
	inline Colorf Paper() { return Colorf::fromRgba8(251, 249, 245); }	// text
	inline Colorf Muted() { return Colorf::fromRgba8(154, 150, 142); }	// secondary text
	inline Colorf Dim() { return Colorf::fromRgba8(110, 107, 102); }		// hints, disabled
	inline Colorf Signal() { return Colorf::fromRgba8(232, 85, 43); }	// the one accent
	inline Colorf SignalHot() { return Colorf::fromRgba8(242, 106, 66); }
	inline Colorf SignalDown() { return Colorf::fromRgba8(204, 72, 34); }
}
