//-------------------------------------------------------------------------
//
// Finds the level's emissive surfaces and writes them out as a starting list.
//
// Build art marks its own glowing texels: a fullbright palette entry is one
// that does not darken with shade, which is how the original artists drew
// lamps, signs, screens and fire. That marking is a far better guide than
// brightness, which cannot tell a lamp from a pale concrete wall.
//
// This walks every texture the level actually uses - not just the ones on
// screen - and reports the ones with fullbright texels, so an emissive list
// can be rebuilt without hunting for lights by eye.
//
//-------------------------------------------------------------------------

#include <map>
#include "build.h"
#include "coreplayer.h"
#include "gamestate.h"
#include "mapinfo.h"
#include "cmdlib.h"
#include "c_dispatch.h"
#include "printf.h"
#include "texturemanager.h"
#include "palutil.h"
#include "palettecontainer.h"

const char* RTXCurrentMapLabel();

//---------------------------------------------------------------------------
//
// How much of a texture glows, as a fraction of its texels.
//
// Returns -1 when the texture cannot be examined at all, which is different
// from "examined and glows nowhere".
//
//---------------------------------------------------------------------------

static float BrightFraction(FTextureID id, int* brightTexels = nullptr)
{
	if (brightTexels) *brightTexels = 0;
	if (!id.isValid() || !GPalette.HasGlobalBrightmap) return -1.0f;
	auto gtex = TexMan.GetGameTexture(id);
	if (!gtex) return -1.0f;
	auto tex = gtex->GetTexture();
	if (!tex || tex->isHardwareCanvas()) return -1.0f;

	FTextureBuffer buf = tex->CreateTexBuffer(0, CTF_Indexed);
	if (!buf.mBuffer || buf.mWidth <= 0 || buf.mHeight <= 0) return -1.0f;

	const uint8_t* remap = GPalette.GlobalBrightmap.Remap;
	const int white = GPalette.WhiteIndex;
	const int n = buf.mWidth * buf.mHeight;
	int bright = 0;
	for (int i = 0; i < n; i++)
		if (remap[buf.mBuffer[i]] == white) bright++;
	if (brightTexels) *brightTexels = bright;
	return (float)bright / (float)n;
}

//---------------------------------------------------------------------------
//
// Suggests a starting emissive value.
//
// A small glowing patch on a dark texture is a lamp and should be set high; a
// texture that glows almost everywhere is a screen or a sign and wants far
// less, or it becomes an area light the size of a wall. Measured on this
// renderer, useful values sit between about 0.001 and 1, so the suggestion
// stays inside that and is meant to be tuned rather than trusted.
//
//---------------------------------------------------------------------------

static float SuggestedScale(float fraction)
{
	if (fraction <= 0) return 0.0f;
	const float scale = 0.02f / fraction;
	return scale < 0.002f ? 0.002f : (scale > 0.2f ? 0.2f : scale);
}

// A handful of stray fullbright texels is not a light. Duke's art has them
// scattered through textures that plainly do not glow - a satellite dish, a
// broken ATM - and listing those buries the real lamps and signs. A surface
// has to commit to glowing before it is worth reporting.
static bool WorthReporting(float fraction, int texels)
{
	return fraction >= 0.005f && texels >= 8;
}

//---------------------------------------------------------------------------

static void NoteTexture(std::map<int, FTextureID>& used, FTextureID id)
{
	if (id.isValid()) used[id.GetIndex()] = id;
}

CCMD(rtx_detectemissive)
{
	if (gamestate != GS_LEVEL || sector.Size() == 0)
	{
		Printf("rtx_detectemissive: must be in a level\n");
		return;
	}
	if (!GPalette.HasGlobalBrightmap)
	{
		Printf("rtx_detectemissive: this game has no fullbright palette information\n");
		return;
	}

	// Every texture the level uses, walls and flats alike. Gathered by id so a
	// texture shared by a hundred surfaces is examined once.
	std::map<int, FTextureID> used;
	for (unsigned i = 0; i < sector.Size(); i++)
	{
		NoteTexture(used, sector[i].floortexture);
		NoteTexture(used, sector[i].ceilingtexture);
	}
	for (unsigned i = 0; i < ::wall.Size(); i++)
	{
		NoteTexture(used, ::wall[i].walltexture);
		NoteTexture(used, ::wall[i].overtexture);
	}

	FString dir = progdir + "rtx";
	CreatePath(dir.GetChars());
	FString path = progdir + "rtx/materials_detected.txt";
	FILE* f = fopen(path.GetChars(), "wb");
	if (!f)
	{
		Printf("rtx_detectemissive: cannot write %s\n", path.GetChars());
		return;
	}

	extern const char* RTXTileName(int texid);
	fprintf(f, "// Emissive surfaces found in %s by their fullbright texels.\n",
		RTXCurrentMapLabel());
	fprintf(f, "// Written to its own file: merge what you want into materials.txt.\n");
	fprintf(f, "// The values are a starting point, not a judgement - a texture that\n");
	fprintf(f, "// glows over most of its area is set low so it does not become a wall\n");
	fprintf(f, "// sized light.\n");

	// The level's walls and flats are only part of the picture: most of what
	// lights a Duke map is sprites - fire, signs, lamps - which are not in the
	// geometry at all. Every named tile is examined as well, so the list covers
	// the art a level can spawn and not only what it is built from.
	std::map<int, FTextureID> named;
	extern void RTXForEachTileName(void*, void (*)(void*, int, const char*));
	RTXForEachTileName(&named, [](void* c, int tile, const char*)
	{
		FString key;
		key.Format("#%05d", tile);
		FTextureID id = TexMan.CheckForTexture(key.GetChars(), ETextureType::Any);
		if (id.isValid()) (*(std::map<int, FTextureID>*)c)[id.GetIndex()] = id;
	});

	unsigned found = 0, examined = 0;
	auto report = [&](FTextureID id, bool inLevel)
	{
		int texels = 0;
		const float frac = BrightFraction(id, &texels);
		examined++;
		if (frac <= 0.0f || !WorthReporting(frac, texels)) return;

		auto gtex = TexMan.GetGameTexture(id);
		FString key = gtex ? gtex->GetName() : FString();
		if (key.IsEmpty()) return;
		const char* nice = RTXTileName(id.GetIndex());

		fprintf(f, "emissive \"%s\" %g 1 1 1 0\t// %s%.1f%% glows%s\n",
			key.GetChars(), SuggestedScale(frac),
			(nice && nice[0]) ? FStringf("%s, ", nice).GetChars() : "",
			frac * 100.0f, inLevel ? ", used by this level" : "");
		found++;
	};

	fprintf(f, "\n// Textures this level is built from:\n");
	for (const auto& e : used) report(e.second, true);

	fprintf(f, "\n// Named art that glows, which the level may spawn as sprites:\n");
	for (const auto& e : named)
		if (!used.count(e.first)) report(e.second, false);

	fclose(f);
	Printf("rtx_detectemissive: examined %u textures, %u glow -> rtx/materials_detected.txt\n",
		examined, found);
}
