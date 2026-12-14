#pragma once


#include <stdint.h>
#include "vectors.h"

enum {
	HUDFLAG_HIDE = 1,
	HUDFLAG_NOBOB = 2,
	HUDFLAG_FLIPPED = 4,
	HUDFLAG_NODEPTH = 8,
};

struct ModelAnimation
{
	int startframe, endframe;
	int fpssc, flags;
};

struct ModelSkinDef
{
	uint8_t palette, flags;
	int32_t skinnum, surfnum;   // Skin identifier, surface number
	FTextureID texture;
	float param, specpower, specfactor;
};


struct ModelDescriptor
{
	unsigned modelID;

	// stuff that can get set from .DEF so we need to keep it.
	int shadeoff;
	int flags;
	float scale, bscale, zadd, yoffset;
	bool deleted;
	FGameTexture* texture;
	TArray<ModelAnimation> anims;
	TArray<ModelSkinDef> skins;
};

struct ModelTileFrame
{
	// maps build tiles to particular animation frames of a model
	int	modelid;
	int framenum;
	float smoothduration;
	int skinnum;
};



struct ModelManager
{
	TArray<ModelDescriptor> modelDescs;
	TMap<unsigned, ModelTileFrame> frameMap;

	// Keyed by tile number, not texture ID: the .def files are read while the
	// tile set is being built, before tiles have their texture IDs, so every
	// frame used to be filed under the same invalid ID and no tile ever had a
	// model. And '<<', not '<', or the palette never took part.
	unsigned FrameMapKey(int tile, unsigned palette)
	{
		return unsigned(tile) + (palette << 20);
	}

	// Interface for the .def parser
	int LoadModel(const char* fn);
	int SetMisc(int modelid, float scale, int shadeoff, float zadd, float yoffset, int flags);
	int DefineFrame(int modelid, const char* framename, int tilenum, int skinnum, float smoothduration, int pal);
	int DefineAnimation(int modelid, const char* framestart, const char* frameend, int fpssc, int flags);
	int DefineSkin(int modelid, const char* skinfn, int palnum, int skinnum, int surfnum, float param, float specpower, float specfactor, int flags);
	int DefineHud(int modelid, int tilex, FVector3 add, int angadd, int flags, int fov);
	int UndefineTile(int tile);
	int UndefineModel(int modelid);
	bool CheckModel(FTextureID tilenum, int pal)
	{
		return GetModel(tilenum, pal) != nullptr;
	}
	// A frame defined for this palette, else the one for all palettes.
	ModelTileFrame* GetModel(FTextureID tilenum, int pal);
};


inline ModelManager modelManager;
