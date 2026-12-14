#pragma once
#include <stdint.h>

//==========================================================================
//
// Identifies one surface of the map, so the editor can light an individual
// polygon rather than every surface that happens to share a texture.
//
// Build's wall and sector arrays are stable for a given map, so their indices
// make a durable name for a surface - unlike a triangle index, which shifts
// with draw order, or a texture name, which is shared by hundreds of walls.
//
//==========================================================================

enum : uint32_t
{
	RTX_SURF_NONE = 0,
	RTX_SURF_WALL = 1u << 30,
	RTX_SURF_FLAT = 2u << 30,
	RTX_SURF_KIND = 3u << 30,
	RTX_SURF_INDEX = ~(3u << 30),
};

// A wall can contribute several pieces (upper, middle, lower); they are
// separate surfaces and can be lit separately.
inline uint32_t RTXWallSurface(int wallIndex, int part)
{
	if (wallIndex < 0) return RTX_SURF_NONE;
	return RTX_SURF_WALL | (((uint32_t)wallIndex * 8u + ((uint32_t)part & 7u)) & RTX_SURF_INDEX);
}

// plane 0 = floor, 1 = ceiling.
inline uint32_t RTXFlatSurface(int sectorIndex, int plane)
{
	if (sectorIndex < 0) return RTX_SURF_NONE;
	return RTX_SURF_FLAT | (((uint32_t)sectorIndex * 2u + ((uint32_t)plane & 1u)) & RTX_SURF_INDEX);
}

//==========================================================================
//
// The ray tracer's copy of the level, kept between frames.
//
// The engine walks the whole map every frame for the path tracer, and drawing
// every wall and floor again only to hand over the same triangles was most of
// the CPU's frame on a big map. A wall or a plane the engine is about to draw
// is named by everything its drawing depends on (RTXItemKey); when that is
// what was drawn last frame and the ray tracer still holds the result, it is
// reused (RTXReplayItem) and the draw is skipped.
//
//==========================================================================

struct RTXItemKey
{
	uint64_t h = 1469598103934665603ull;
	template<class T> RTXItemKey& operator<<(const T& v)
	{
		const uint8_t* b = (const uint8_t*)&v;
		for (size_t i = 0; i < sizeof(T); i++) h = (h ^ b[i]) * 1099511628211ull;
		return *this;
	}
};

#ifdef _WIN32
bool RTXItemsOn();					// the ray tracer is keeping the level
bool RTXReplayItem(uint64_t key);	// true: reused, do not draw it
extern uint64_t gRTXItem;			// the item being drawn now (0: none)
#else
inline bool RTXItemsOn() { return false; }
inline bool RTXReplayItem(uint64_t) { return false; }
inline uint64_t gRTXItem = 0;
#endif
