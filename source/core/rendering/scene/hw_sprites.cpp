// 
//---------------------------------------------------------------------------
//
// Copyright(C) 2002-2016 Christoph Oelckers
// All rights reserved.
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU Lesser General Public License as published by
// the Free Software Foundation, either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU Lesser General Public License for more details.
//
// You should have received a copy of the GNU Lesser General Public License
// along with this program.  If not, see http://www.gnu.org/licenses/
//
//--------------------------------------------------------------------------
//
/*
** gl_sprite.cpp
** Sprite/Particle rendering
**
*/

#include "matrix.h"
//#include "models.h"
#include "vectors.h"
#include "texturemanager.h"
#include "basics.h"
#include "texinfo.h"

//#include "hw_models.h"
#include "hw_drawstructs.h"
#include "hw_drawinfo.h"
#include "hw_portal.h"
#include "flatvertices.h"
#include "hw_cvars.h"
#include "hw_clock.h"
#include "hw_material.h"
#include "hw_dynlightdata.h"
#include "hw_lightbuffer.h"
#include "hw_renderstate.h"
#include "hw_models.h"
#include "hw_viewpointbuffer.h"
#include "hw_voxels.h"
#include "coreplayer.h"
#include "d_net.h"
#include "buildtiles.h"
#include "model_md3.h"
#include "models/modeldata.h"
#include "palette.h"
#include "i_time.h"
#include "gamefuncs.h"
#include "gamehud.h"

//==========================================================================
//
// 
//
//==========================================================================

void HWSprite::DrawSprite(HWDrawInfo* di, FRenderState& state, bool translucent)
{
	bool additivefog = false;
	bool foglayer = false;

	if (translucent)
	{
		// The translucent pass requires special setup for the various modes.

		// for special render styles brightmaps would not look good - especially for subtractive.
		if (RenderStyle.BlendOp != STYLEOP_Add)
		{
			state.EnableBrightmap(false);
		}

		state.SetRenderStyle(RenderStyle);
		state.SetTextureMode(RenderStyle);
		state.AlphaFunc(Alpha_Greater, alphaThreshold);

		if (RenderStyle.BlendOp == STYLEOP_Add && RenderStyle.DestAlpha == STYLEALPHA_One)
		{
			additivefog = true;
		}
	}

#if 0
	if (dynlightindex == -1)	// only set if we got no light buffer index. This covers all cases where sprite lighting is used.
	{
		float out[3] = {};
		//di->GetDynSpriteLight(gl_light_sprites ? actor : nullptr, gl_light_particles ? particle : nullptr, out);
		//state.SetDynLight(out[0], out[1], out[2]);
	}
#endif


	if (RenderStyle.Flags & STYLEF_FadeToBlack)
	{
		fade = 0;
		additivefog = true;
	}

	if (RenderStyle.BlendOp == STYLEOP_RevSub || RenderStyle.BlendOp == STYLEOP_Sub)
	{
		if (!modelframe)
		{
			// non-black fog with subtractive style needs special treatment
			if (fade != 0)
			{
				foglayer = true;
				// Due to the two-layer approach we need to force an alpha test that lets everything pass
				state.AlphaFunc(Alpha_Greater, 0);
			}
		}
		else RenderStyle.BlendOp = STYLEOP_Fuzz;	// subtractive with models is not going to work.
	}

	SetLightAndFog(di, state, fade, palette, shade, visibility, alpha);


	if (modelframe == 0)
	{
		state.SetMaterial(texture, UF_Texture, 0, CLAMP_XY, TRANSLATION(Translation_Remap + curbasepal, palette).index(), -1);
		state.SetNormal(0, 0, 0);
		// The ray tracer needs to know whose sprite this is. Effects spawned
		// by the player firing - the muzzle flash and its spark - ride along
		// with the camera, so treating them as world lights washes out
		// whatever the player is facing. Ownership identifies them exactly;
		// a distance test cannot, because a fire the player stands next to
		// is just as close.
		const auto viewPlayer = PlayerArray[myconnectindex];
		const bool viewOwned = Sprite && viewPlayer && Sprite->ownerActor &&
			Sprite->ownerActor == viewPlayer->GetActor();
		state.SetSpriteDraw(true, viewOwned);
		// Which actor this billboard belongs to. A tile number alone does not
		// say what a sprite is, and animation frames often have no name at all.
		const char* spriteClass = Sprite && Sprite->ownerActor
			? Sprite->ownerActor->GetClass()->TypeName.GetChars() : nullptr;
		state.SetSpriteClass(spriteClass, Sprite ? Sprite->ownerActor : nullptr);
		if (screen->BuffersArePersistent())
		{
			CreateVertices(di);
		}
		state.SetLightIndex(-1);
		state.Draw(DT_TriangleStrip, vertexindex, 4);

		if (foglayer)
		{
			bool foggy = (GlobalMapFog || (fade & 0xffffff));
			auto ShadeDiv = lookups.tables[palette].ShadeFactor;
			if (ShadeDiv >= 1 / 1000.f && foggy)
			{
				// If we get here we know that we have colored fog and no fixed colormap.
				float density = GlobalMapFog ? GlobalFogDensity : 350.f - Scale(numshades - shade, 150, numshades);
				state.SetFog((GlobalMapFog) ? GlobalMapFog : fade, density * hw_density);
				state.SetTextureMode(TM_FOGLAYER);
				state.SetRenderStyle(STYLE_Translucent);
				state.Draw(DT_TriangleStrip, vertexindex, 4);
				state.SetTextureMode(TM_NORMAL);
			}
		}
		state.SetSpriteDraw(false);
		state.SetSpriteClass(nullptr);
	}
	else
	{
		FHWModelRenderer mr(state, dynlightindex);
		if (modelframe < 0)
		{
			state.mModelMatrix = rotmat;

			auto model = voxel->model;
			state.SetDepthFunc(DF_LEqual);
			state.EnableTexture(true);
			model->BuildVertexBuffer(&mr);
			bool mirrored = ((Sprite->cstat & CSTAT_SPRITE_XFLIP) != 0) ^ ((Sprite->cstat & CSTAT_SPRITE_YFLIP) != 0) ^ portalState.isMirrored();
			mr.BeginDrawModel(RenderStyle, 0, rotmat, mirrored);
			TArray<VSMatrix> a;
			mr.SetupFrame(model, 0, 0, 0, a, 0);
			model->RenderFrame(&mr, TexMan.GetGameTexture(model->GetPaletteTexture()), 0, 0, 0.f, TRANSLATION(Translation_Remap + curbasepal, palette), nullptr, a, 0);
			mr.EndDrawModel(RenderStyle, 0);
			state.SetDepthFunc(DF_Less);
			state.SetVertexBuffer(screen->mVertexData);

		}
		else
		{
			DrawModel(di, state);
		}
		state.SetObjectColor(0xffffffff);
		state.SetVertexBuffer(screen->mVertexData);
	}

	if (translucent)
	{
		state.EnableBrightmap(true);
		state.SetRenderStyle(STYLE_Translucent);
		state.SetTextureMode(TM_NORMAL);
	}

	state.SetObjectColor(0xffffffff);
	state.SetAddColor(0);
	state.EnableTexture(true);
	state.SetDynLight(0, 0, 0);
}


//==========================================================================
//
// 
//
//==========================================================================

void HWSprite::CalculateVertices(HWDrawInfo* di, FVector3* v, DVector3* vp)
{
	const auto& HWAngles = di->Viewpoint.HWAngles;

#if 0 // maybe later, it's a bit more tricky with Build.
	// [BB] Billboard stuff
	const bool drawWithXYBillboard = false;
	const bool drawBillboardFacingCamera = false;


	// [Nash] check for special sprite drawing modes
	if (drawWithXYBillboard || drawBillboardFacingCamera)
	{
		// Compute center of sprite
		float xcenter = (x1 + x2) * 0.5;
		float ycenter = (y1 + y2) * 0.5;
		float zcenter = (z1 + z2) * 0.5;
		float xx = -xcenter + x;
		float zz = -zcenter + z;
		float yy = -ycenter + y;
		Matrix3x4 mat;
		mat.MakeIdentity();
		mat.Translate(xcenter, zcenter, ycenter); // move to sprite center

												  // Order of rotations matters. Perform yaw rotation (Y, face camera) before pitch (X, tilt up/down).
		if (drawBillboardFacingCamera)
		{
			// [CMB] Rotate relative to camera XY position, not just camera direction,
			// which is nicer in VR
			float xrel = xcenter - vp->X;
			float yrel = ycenter - vp->Y;
			float absAngleDeg = RAD2DEG(atan2(-yrel, xrel));
			float counterRotationDeg = 270. - HWAngles.Yaw.Degrees; // counteracts existing sprite rotation
			float relAngleDeg = counterRotationDeg + absAngleDeg;

			mat.Rotate(0, 1, 0, relAngleDeg);
		}

		// [fgsfds] calculate yaw vectors
		float yawvecX = 0, yawvecY = 0, rollDegrees = 0;
		float angleRad = (270. - HWAngles.Yaw).Radians();

		if (drawWithXYBillboard)
		{
			// Rotate the sprite about the vector starting at the center of the sprite
			// triangle strip and with direction orthogonal to where the player is looking
			// in the x/y plane.
			mat.Rotate(-sin(angleRad), 0, cos(angleRad), -HWAngles.Pitch.Degrees);
		}

		mat.Translate(-xcenter, -zcenter, -ycenter); // retreat from sprite center
		v[0] = mat * FVector3(x1, z1, y1);
		v[1] = mat * FVector3(x2, z1, y2);
		v[2] = mat * FVector3(x1, z2, y1);
		v[3] = mat * FVector3(x2, z2, y2);
	}
	else // traditional "Y" billboard mode
#endif
	{
		v[0] = FVector3(x1, z1, y1);
		v[1] = FVector3(x2, z1, y2);
		v[2] = FVector3(x1, z2, y1);
		v[3] = FVector3(x2, z2, y2);
	}
}

//==========================================================================
//
// 
//
//==========================================================================

void HWSprite::CreateVertices(HWDrawInfo* di)
{
	if (modelframe == 0)
	{
		FVector3 v[4];
		CalculateVertices(di, v, &di->Viewpoint.Pos);
		auto vert = screen->mVertexData->AllocVertices(4);
		auto vp = vert.first;
		vertexindex = vert.second;

		vp[0].Set(v[0][0], v[0][1], v[0][2], ul, vt);
		vp[1].Set(v[1][0], v[1][1], v[1][2], ur, vt);
		vp[2].Set(v[2][0], v[2][1], v[2][2], ul, vb);
		vp[3].Set(v[3][0], v[3][1], v[3][2], ur, vb);
	}
}

//==========================================================================
//
// 
//
//==========================================================================

inline void HWSprite::PutSprite(HWDrawInfo* di, bool translucent)
{
	if (translucent && texture && (hw_int_useindexedcolortextures || !checkTranslucentReplacement(texture->GetID(), palette))) alphaThreshold = texture->alphaThreshold;
	else alphaThreshold = 0;

	/*
	if (modelframe == 1 && gl_light_sprites)
	{
		hw_GetDynModelLight(actor, lightdata);
		dynlightindex = screen->mLights->UploadLights(lightdata);
	}
	else*/
		dynlightindex = -1;

	rendered_sprites++;
	vertexindex = -1;
	if (!screen->BuffersArePersistent())
	{
		CreateVertices(di);
	}
	di->AddSprite(this, translucent);
}

//==========================================================================
//
// 
//
//==========================================================================

void HWSprite::Process(HWDrawInfo* di, tspritetype* spr, sectortype* sector, int thruportal)
{
	if (spr == nullptr)
		return;

	auto tex = TexMan.GetGameTexture(spr->spritetexture());
	if (!tex || !tex->isValid()) return;

	texture = tex;
	Sprite = spr;

	modelframe = 0;
	dynlightindex = -1;
	shade = spr->shade;
	palette = spr->pal;
	fade = lookups.getFade(sector->floorpal);	// fog is per sector.
	visibility = sectorVisibility(sector);

	SetSpriteTranslucency(spr, alpha, RenderStyle);

	x = spr->pos.X;
	z = -spr->pos.Z;
	y = -spr->pos.Y;
	auto vp = di->Viewpoint;

	if ((vp.Pos.XY() - DVector2(x, y)).LengthSquared() < 0.125) return;

	if (modelframe == 0)
	{
		int flags = spr->cstat;

		int xsize, ysize, tilexoff, tileyoff;
		const TileOffs* tofs;

		if (hw_hightile && (tofs = GetHiresOffset(spr->spritetexture())))
		{
			xsize = tofs->xsize;
			ysize = tofs->ysize;
			tilexoff = tofs->xoffs;
			tileyoff = tofs->yoffs;
		}
		else
		{
			xsize = (int)tex->GetDisplayWidth();
			ysize = (int)tex->GetDisplayHeight();
			tilexoff = (int)tex->GetDisplayLeftOffset();
			tileyoff = (int)tex->GetDisplayTopOffset();

		}

		int heinum = 0; // tspriteGetSlope(tspr); // todo: slope sprites

		if (heinum == 0)
		{
			tilexoff += spr->xoffset;
			tileyoff += spr->yoffset;
		}

		// convert to render space.
		float sx = (float)spr->scale.X * 0.8f; // weird Build fuckery. Face sprites are rendered at 80% width only.
		float sy = (float)spr->scale.Y;
		float width = xsize * sx;
		float height = ysize * sy;
		float xoff = tilexoff * sx;
		float yoff = tileyoff * sy;

		if (xsize & 1) xoff -= sx * 0.5f;  // Odd xspans (taken from polymost as-is)

		if (spr->cstat & CSTAT_SPRITE_YCENTER)
		{
			yoff -= height * 0.5f;
			if (ysize & 1) yoff -= sy * 0.5f;  // Odd yspans (taken from polymost as-is)
		}

		if (flags & CSTAT_SPRITE_XFLIP) xoff = -xoff;
		//if (flags & CSTAT_SPRITE_YFLIP) yoff = -yoff; According to Polymost this must not be done.

		ul = (spr->cstat & CSTAT_SPRITE_XFLIP) ? 0.f : 1.f;
		ur = (spr->cstat & CSTAT_SPRITE_XFLIP) ? 1.f : 0.f;
		vt = (spr->cstat & CSTAT_SPRITE_YFLIP) ? 0.f : 1.f;
		vb = (spr->cstat & CSTAT_SPRITE_YFLIP) ? 1.f : 0.f;
		if (tex->isHardwareCanvas()) std::swap(vt, vb);

		float viewvecX = vp.ViewVector.X;
		float viewvecY = vp.ViewVector.Y;

		x = spr->pos.X;
		y = -spr->pos.Y;
		z = -spr->pos.Z;

		x1 = x - viewvecY * (xoff - (width * 0.5f));
		x2 = x - viewvecY * (xoff + (width * 0.5f));
		y1 = y + viewvecX * (xoff - (width * 0.5f));
		y2 = y + viewvecX * (xoff + (width * 0.5f));

		z1 = z + yoff;
		z2 = z + height + yoff;
		if (z1 < z2)
		{
			// Make sure that z1 is the higher one. Some utilities expect it to be oriented this way.
			std::swap(z1, z2);
			std::swap(vt, vb);
		}
	}
	else
	{
		x1 = x2 = x;
		y1 = y2 = y;
		z1 = z2 = z;
		texture = nullptr;
	}

	depth = (float)((x - vp.Pos.X) * vp.TanCos + (y - vp.Pos.Y) * vp.TanSin);

#if 0 // huh?
	if ((texture && texture->GetTranslucency()) || (RenderStyle.Flags & STYLEF_RedIsAlpha) || (modelframe && spr->RenderStyle != DefaultRenderStyle()))
	{
		if (hw_styleflags == STYLEHW_Solid)
		{
			RenderStyle.SrcAlpha = STYLEALPHA_Src;
			RenderStyle.DestAlpha = STYLEALPHA_InvSrc;
		}
		hw_styleflags = STYLEHW_NoAlphaTest;
	}
#endif

	PutSprite(di, true);
}


//==========================================================================
//
// 
//
//==========================================================================

bool HWSprite::ProcessVoxel(HWDrawInfo* di, voxmodel_t* vox, tspritetype* spr, sectortype* sector, bool rotate)
{
	Sprite = spr;
	auto ownerActor = spr->ownerActor;

	texture = nullptr;
	modelframe = -1;
	dynlightindex = -1;
	shade = spr->shade;
	palette = spr->pal;
	fade = lookups.getFade(sector->floorpal);	// fog is per sector.
	visibility = sectorVisibility(sector);
	voxel = vox;

	auto ang = spr->Angles.Yaw + ownerActor->sprext.rot.Yaw;
	if ((spr->clipdist & TSPR_MDLROTATE) || rotate)
	{
		int myclock = (PlayClock << 3) + MulScale(4 << 3, (int)di->Viewpoint.TicFrac, 16);
		ang += DAngle::fromBuild(myclock);
	}


	if (!vox || (spr->cstat & CSTAT_SPRITE_ALIGNMENT_MASK) == CSTAT_SPRITE_ALIGNMENT_FLOOR) return false;

	SetSpriteTranslucency(spr, alpha, RenderStyle);


	FVector3 scalevec = { voxel->scale, voxel->scale, voxel->scale };
	FVector3 translatevec = { 0, 0, voxel->zadd * voxel->scale };

	float basescale = voxel->bscale;
	float sprxscale = (float)spr->scale.X * 0.8f * basescale;
	if ((spr->ownerActor->spr.cstat & CSTAT_SPRITE_ALIGNMENT_MASK) == CSTAT_SPRITE_ALIGNMENT_WALL)
	{
		sprxscale *= 1.25f;
		auto rvec = ownerActor->sprext.rot.Yaw.ToVector();
		translatevec.Y -= spr->xoffset * rvec.X / 64;
		translatevec.X += spr->xoffset * rvec.Y / 64;
	}

	if (spr->cstat & CSTAT_SPRITE_YFLIP) 
	{ 
		scalevec.Z = -scalevec.Z; 
		translatevec.Z = -translatevec.Z; 
	}
	if (spr->cstat & CSTAT_SPRITE_XFLIP)
	{
		scalevec.X = -scalevec.X;
		translatevec.X = -translatevec.X;
		translatevec.Y = -translatevec.Y;
	}

	scalevec.X *= sprxscale; 
	translatevec.X *= sprxscale; 
	scalevec.Y *= sprxscale; 
	translatevec.Y *= sprxscale;
	float sprzscale = (float)spr->scale.Y * basescale;
	scalevec.Z *= sprzscale; 
	translatevec.Z *= sprzscale;

	float zpos = (float)(spr->pos.Z + ownerActor->sprext.position_offset.Z);
	float zscale = ((spr->cstat & CSTAT_SPRITE_YFLIP) && (spr->ownerActor->spr.cstat & CSTAT_SPRITE_ALIGNMENT_MASK) != 0) ? -1.f : 1.f;
	zpos -= (spr->yoffset * spr->scale.Y) * zscale * basescale;

	x = (spr->pos.X + ownerActor->sprext.position_offset.X);
	z = -zpos;
	y = -(spr->pos.Y + ownerActor->sprext.position_offset.Y);

	float zoff = voxel->siz.Z * .5f;
	if (!(spr->cstat & CSTAT_SPRITE_YCENTER))
		zoff += voxel->piv.Z;
	else if ((spr->cstat & CSTAT_SPRITE_ALIGNMENT_MASK) != CSTAT_SPRITE_ALIGNMENT_SLAB)
	{
		zoff += voxel->piv.Z;
		zoff -= voxel->siz.Z * .5f;
	}
	if (spr->cstat & CSTAT_SPRITE_YFLIP) zoff = voxel->siz.Z - zoff;

	rotmat.loadIdentity();
	rotmat.translate(x + translatevec.X, z - translatevec.Z, y - translatevec.Y);
	rotmat.rotate(ang.Degrees() - 90., 0, 1, 0);
	rotmat.scale(scalevec.X, scalevec.Z, scalevec.Y);
	// Apply pivot last
	rotmat.translate(-voxel->piv.X, zoff, voxel->piv.Y);



	auto vp = di->Viewpoint;
	depth = (float)((x - vp.Pos.X) * vp.TanCos + (y - vp.Pos.Y) * vp.TanSin);
	PutSprite(di, spriteHasTranslucency(Sprite));
	return true;
}

//==========================================================================
//
// High Resolution Pack models (MD3) in place of sprites.
//
// Raze parses the .def model blocks into modelManager but never drew them.
// The pose is computed here on the CPU and drawn as plain textured
// triangles from the sprite vertex stream, so it needs no model shaders and
// the ray tracer captures it like any other draw: with its skin, in the
// acceleration structure for camera and shadow rays alike, and with motion
// from frame to frame keyed on the actor (vertex counts never change
// between an MD3's frames).
//
// Placement follows EDuke32's md3draw: model units (x forward, y left, z
// up) times 0.64 x the def's scale x the sprite's repeat; zadd and yoffset
// are in model units; the model's z = 0 stands at the sprite's z, half the
// tile lower for a centred sprite. Animation is EDuke32's too: the tile picks
// a frame, an "anim" starting at that frame plays from when the actor first
// showed it, blended between neighbouring frames.
//
//==========================================================================

// Beyond this distance an actor keeps its sprite. The ray tracer takes in
// every actor in the level each frame, near or not, and models are hundreds to
// thousands of triangles each: E1L1 went from 22k to 170k triangles, most of
// them rooms away. Far off, a model covers a few pixels anyway. 0 = no limit.
#ifdef _WIN32
bool RTXTextureEmits(FTextureID tex);	// the D3D12 path tracer: an authored light
#else
static bool RTXTextureEmits(FTextureID) { return false; }
#endif

CVARD(Float, hw_models_behind, 384.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "behind the camera, models only this close (map units); -1 = no limit")
CVARD(Bool, hw_models_unseen, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "pose models the camera cannot see too (ray tracing captures the whole map); off = their sprite stands in")
CVARD(Float, hw_models_light_distance, 2048.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "a glowing model stays a model, seen or not, only this close (map units); 0 = everywhere")
CVARD(Float, hw_models_distance, 1024.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "draw HD-pack models only this close (map units), sprites beyond; 0 = everywhere")

static const ModelAnimation* ModelAnimAt(const ModelDescriptor& md, int framenum)
{
	for (auto& a : md.anims)
		if (a.startframe == framenum) return a.fpssc > 0 && a.endframe >= a.startframe ? &a : nullptr;
	return nullptr;
}

static void ModelAnimFrames(const ModelAnimation& anim, uint32_t elapsed, int& f0, int& f1, float& inter)
{
	const int64_t len = int64_t(anim.endframe + 1 - anim.startframe) << 16;
	int64_t t = int64_t(elapsed) * anim.fpssc;			// 16.16 frames
	if (anim.flags & 1) t = min(t, len - 65536);		// one-shot: hold the last frame
	else t %= len;
	f0 = anim.startframe + int(t >> 16);
	f1 = f0 < anim.endframe ? f0 + 1 : ((anim.flags & 1) ? f0 : anim.startframe);
	inter = float(t & 65535) / 65536.f;
}

static void ActorAnimFrames(const ModelDescriptor& md, const ModelTileFrame& pt, DCoreActor* actor, int& f0, int& f1, float& inter)
{
	f0 = f1 = pt.framenum;
	inter = 0;
	const ModelAnimation* anim = ModelAnimAt(md, pt.framenum);
	if (!anim || !actor) return;

	const uint32_t now = (uint32_t)I_msTime();
	if (actor->sprext.mdanimcur != anim->startframe)
	{
		actor->sprext.mdanimcur = (int16_t)anim->startframe;
		actor->sprext.mdanimtims = now;
	}
	if (actor->sprext.renderflags & SPREXT_NOMDANIM) return;
	ModelAnimFrames(*anim, now - actor->sprext.mdanimtims, f0, f1, inter);
}

// EDuke32's mdloadskin priorities: this palette before palette 0, this skin
// number before skin 0, this surface before any. Glow maps only come as
// such, and only for their own surface.
static FGameTexture* ModelSkin(const ModelDescriptor& md, int pal, int skinnum, int surf, bool glow)
{
	const ModelSkinDef* best = nullptr;
	int bestScore = -1;
	for (auto& sk : md.skins)
	{
		bool palHit, pal0;
		if (glow) { palHit = sk.palette == GLOWPAL; pal0 = false; if (!palHit || sk.surfnum != surf) continue; }
		else { palHit = sk.palette == pal; pal0 = sk.palette == 0; }
		if (!palHit && !pal0) continue;
		const bool num = sk.skinnum == skinnum, num0 = sk.skinnum == 0, s = sk.surfnum == surf;
		int score = -1;
		if (palHit && num && s) score = 7;
		else if (pal0 && num && s) score = 6;
		else if (palHit && num0 && s) score = 5;
		else if (pal0 && num0 && s) score = 4;
		else if (pal0 && num) score = 2;
		else if (palHit && num0) score = 1;
		else if (pal0 && num0) score = 0;
		if (score > bestScore) { bestScore = score; best = &sk; }
	}
	return best ? TexMan.GetGameTexture(best->texture, true) : nullptr;
}

static FMD3Model* TileModel(FTextureID tile, int pal, ModelDescriptor** desc = nullptr, ModelTileFrame** frame = nullptr)
{
	auto pt = modelManager.GetModel(tile, pal);
	if (!pt || (unsigned)pt->modelid >= modelManager.modelDescs.Size()) return nullptr;
	auto& md = modelManager.modelDescs[pt->modelid];
	if (md.deleted || md.modelID >= Models.Size()) return nullptr;
	auto mdl = dynamic_cast<FMD3Model*>(Models[md.modelID]);
	if (!mdl || (unsigned)pt->framenum >= mdl->Frames.Size()) return nullptr;
	if (desc) *desc = &md;
	if (frame) *frame = pt;
	return mdl;
}

// Whether the camera can see any of a sprite: a line of sight to one of five
// points on it (top, middle and bottom, and either side of the middle), so a
// model does not turn into its sprite while part of it still shows. Beyond
// `near` it must also be inside the view's width; closer, its shadow can fall
// into the view from the side.
static bool CameraSees(HWDrawInfo* di, tspritetype* spr, sectortype* sector, bool near)
{
	auto& vp = di->Viewpoint;
	auto tex = TexMan.GetGameTexture(spr->spritetexture());
	const double h = tex ? tex->GetDisplayHeight() * spr->scale.Y : 64, r = tex ? tex->GetDisplayWidth() * spr->scale.X * 0.5 : 16;

	// r_fov is the width of a 4:3 view; a wider screen sees further to the side.
	const double dx = spr->pos.X - vp.Pos.X, dy = -spr->pos.Y - vp.Pos.Y;
	const double ahead = dx * vp.ViewVector.X + dy * vp.ViewVector.Y, aside = fabs(dx * vp.ViewVector.Y - dy * vp.ViewVector.X);
	const double widen = (std::max)(1.0, double(screen->GetWidth()) / (std::max)(1, screen->GetHeight()) * 0.75) * 1.15;
	if (!near && aside - r > ahead * tan(vp.FieldOfView.Radians() * 0.5) * widen) return false;

	const int eyeSect = vp.SectNums ? vp.SectNums[0] : vp.SectCount;
	if (!validSectorIndex(eyeSect)) return true;
	const DVector3 eye(vp.Pos.X, -vp.Pos.Y, -vp.Pos.Z);
	const double bottom = spr->pos.Z + ((spr->cstat & CSTAT_SPRITE_YCENTER) ? h * 0.5 : 0);
	const DVector2 side = (spr->pos.XY() - eye.XY()).Rotated90CCW().Unit() * r;
	const DVector3 mid(spr->pos.XY(), bottom - h * 0.5);
	const DVector3 points[5] = { { spr->pos.XY(), bottom - h * 0.9 }, mid, { spr->pos.XY(), bottom - h * 0.1 },
		mid + DVector3(side, 0), mid - DVector3(side, 0) };
	for (int i = 0; i < 5; i++)
	{
		auto sect = sector;
		if (i >= 3) updatesector(points[i].XY(), &sect);
		if (sect && cansee(eye, &::sector[eyeSect], points[i], sect)) return true;
	}
	return false;
}

bool HWSprite::ProcessModel(HWDrawInfo* di, tspritetype* spr, sectortype* sector)
{
	// Posed into the stream buffer at draw time, which only works while it stays mapped.
	if (!screen->BuffersArePersistent()) return false;
	if ((spr->cstat & CSTAT_SPRITE_ALIGNMENT_MASK) == CSTAT_SPRITE_ALIGNMENT_FLOOR) return false;
	if (!spr->ownerActor || !TileModel(spr->spritetexture(), spr->pal)) return false;

	Sprite = spr;
	texture = nullptr;
	voxel = nullptr;
	modelframe = 1;
	dynlightindex = -1;
	shade = spr->shade;
	palette = spr->pal;
	fade = lookups.getFade(sector->floorpal);
	visibility = sectorVisibility(sector);
	SetSpriteTranslucency(spr, alpha, RenderStyle);

	x = float(spr->pos.X + spr->ownerActor->sprext.position_offset.X);
	z = float(-(spr->pos.Z + spr->ownerActor->sprext.position_offset.Z));
	y = float(-(spr->pos.Y + spr->ownerActor->sprext.position_offset.Y));
	auto& vp = di->Viewpoint;
	const double dist2 = (vp.Pos.XY() - DVector2(x, y)).LengthSquared();
	// A model tagged as a light (a lamp) always stays a model: its sprite emits
	// from a different shape and area, so swapping it by where the camera is
	// made the room it lights change brightness as the player moved - E1L5's
	// corridor lamp was half as bright in view as out of it.
	// Only within hw_models_light_distance: Shrapnel City has 268 atomic
	// healths, glowing and spinning, and every one was posed every frame from
	// anywhere in the map - 110k triangles and 15k light-tree entries. Further
	// out the swap happens at a fixed distance, not with the view, so nothing
	// changes as the player turns.
	const bool emits = di->rtGlobalPass && (hw_models_light_distance <= 0 || dist2 <= double(hw_models_light_distance) * hw_models_light_distance)
		&& RTXTextureEmits(spr->spritetexture());
	if (!emits && hw_models_distance > 0 && dist2 > double(hw_models_distance) * hw_models_distance) return false;
	// The player's own body, with the camera inside it (as in Process).
	if (dist2 < 0.125) return true;
	depth = (float)((x - vp.Pos.X) * vp.TanCos + (y - vp.Pos.Y) * vp.TanSin);
	// Behind the camera and not close: its shadow or reflection is all that
	// could show, and the sprite's stand-in does for that at a fraction of the
	// cost - a model is a couple of thousand triangles posed every frame.
	if (!emits && depth < 0 && hw_models_behind >= 0 && dist2 > double(hw_models_behind) * hw_models_behind) return false;
	// Out of the camera's sight, for the same reason. The ray tracer's capture
	// takes in the whole map, so every enemy in the rooms around was posed
	// every frame for nothing: E4L9's crowd cost 8 ms.
	if (di->rtGlobalPass && !emits && !hw_models_unseen && !CameraSees(di, spr, sector, hw_models_behind < 0 || dist2 <= double(hw_models_behind) * hw_models_behind))
		return false;
	PutSprite(di, (spr->cstat & CSTAT_SPRITE_TRANSLUCENT) || spr->ownerActor->sprext.alpha);
	return true;
}

// Where a model's space (x forward, y left, z up) lands in the renderer's
// (x, up, -y): one vector per axis, and its origin.
struct ModelPlace { FVector3 x, y, z, origin; };

static void DrawMD3(FRenderState& state, FMD3Model* mdl, const ModelDescriptor& md, const ModelTileFrame& pt, int pal,
	FGameTexture* tile, int f0, int f1, float inter, const ModelPlace& at, bool hud = false, bool flipped = false)
{
	const int numFrames = (int)mdl->Frames.Size();
	if (f0 >= numFrames) f0 = pt.framenum;
	if (f1 >= numFrames) f1 = f0;

	// Normals take the inverse of the scale, which is not uniform. Their length
	// does not matter: packing divides by it.
	FVector3 nx = at.y ^ at.z, ny = at.z ^ at.x, nz = at.x ^ at.y;
	if ((nx | at.x) < 0) { nx = -nx; ny = -ny; nz = -nz; }

	static TArray<FVector3> pos;
	static TArray<uint32_t> packed, triNormals;
	static TArray<FFlatVertex> verts;
	state.SetNormal(0, 0, 0);

	for (unsigned si = 0; si < mdl->Surfaces.Size(); si++)
	{
		auto& s = mdl->Surfaces[si];
		if (s.numTriangles == 0 || s.numVertices == 0 || s.Vertices.Size() < s.numVertices * (unsigned)numFrames) continue;
		FGameTexture* skin = ModelSkin(md, pal, pt.skinnum, si, false);
		if (!skin && s.numSkins && s.Skins[0].isValid()) skin = TexMan.GetGameTexture(s.Skins[0], true);
		if (!skin || !skin->isValid()) continue;

		pos.Resize(s.numVertices);
		packed.Resize(s.numVertices);
		const auto* v0 = &s.Vertices[f0 * s.numVertices];
		const auto* v1 = &s.Vertices[f1 * s.numVertices];
		for (unsigned i = 0; i < s.numVertices; i++)
		{
			const float vx = v0[i].x + (v1[i].x - v0[i].x) * inter;
			const float vy = v0[i].y + (v1[i].y - v0[i].y) * inter;
			const float vz = v0[i].z + (v1[i].z - v0[i].z) * inter;
			pos[i] = at.origin + at.x * vx + at.y * vy + at.z * vz;
			const FVector3 n = nx * (v0[i].nx + (v1[i].nx - v0[i].nx) * inter)
				+ ny * (v0[i].ny + (v1[i].ny - v0[i].ny) * inter)
				+ nz * (v0[i].nz + (v1[i].nz - v0[i].nz) * inter);
			packed[i] = PackOctNormal(&n.X);
		}

		const unsigned count = s.numTriangles * 3;
		verts.Resize(count);
		triNormals.Resize(count);
		for (unsigned t = 0; t < s.numTriangles; t++)
			for (int k = 0; k < 3; k++)
			{
				unsigned vi = (unsigned)s.Tris[t].VertIndex[k];
				if (vi >= s.numVertices) vi = 0;
				const unsigned o = t * 3 + k;
				verts[o].Set(pos[vi].X, pos[vi].Y, pos[vi].Z, s.Texcoords[vi].s, s.Texcoords[vi].t);
				triNormals[o] = packed[vi];
			}

		auto alloc = screen->mVertexData->AllocVertices(count);
		memcpy(alloc.first, verts.Data(), count * sizeof(FFlatVertex));

		const FModelDrawInfo info = { verts.Data(), triNormals.Data(), &s, tile, ModelSkin(md, pal, pt.skinnum, si, true), hud };
		// Each hand has no actor to be known by from frame to frame (for its motion).
		if (hud) state.SetSpriteClass(nullptr, (const char*)&s + flipped);
		state.SetMaterial(skin, UF_Skin, 0, CLAMP_NONE, 0, -1);
		state.SetModelDraw(&info);
		state.SetLightIndex(-1);
		state.Draw(DT_Triangles, alloc.second, count);
	}
	state.SetModelDraw(nullptr);
	state.SetSpriteDraw(false);
	state.SetSpriteClass(nullptr);
}

void HWSprite::DrawModel(HWDrawInfo* di, FRenderState& state)
{
	ModelDescriptor* md;
	ModelTileFrame* pt;
	auto spr = Sprite;
	auto mdl = TileModel(spr->spritetexture(), spr->pal, &md, &pt);
	if (!mdl) return;
	mdl->EnsureGeometry();
	auto owner = spr->ownerActor;

	int f0, f1;
	float inter;
	ActorAnimFrames(*md, *pt, owner, f0, f1, inter);

	auto tile = TexMan.GetGameTexture(spr->spritetexture());
	const bool xflip = spr->cstat & CSTAT_SPRITE_XFLIP, yflip = spr->cstat & CSTAT_SPRITE_YFLIP;
	const float sxy = float(spr->scale.X) * 0.64f * md->bscale, sz = float(spr->scale.Y) * 0.64f * md->bscale;
	if (sxy == 0 || sz == 0) return;
	const double tileH = tile ? tile->GetDisplayHeight() * spr->scale.Y : 0;

	// Where z = 0 of the model goes, in Build's z (down).
	double k0 = spr->pos.Z + owner->sprext.position_offset.Z;
	k0 -= spr->yoffset * spr->scale.Y * ((yflip && (owner->spr.cstat & CSTAT_SPRITE_ALIGNMENT_MASK)) ? -1 : 1);
	if (spr->cstat & CSTAT_SPRITE_YCENTER) k0 += tileH * 0.5;
	if (yflip) k0 -= tileH;
	const float zs = yflip ? -1.f : 1.f;
	const float zoff = md->zadd * zs + md->yoffset;

	auto ang = spr->Angles.Yaw + owner->sprext.rot.Yaw;
	if (spr->clipdist & TSPR_MDLROTATE)
		ang += DAngle::fromBuild((PlayClock << 3) + MulScale(4 << 3, (int)di->Viewpoint.TicFrac, 16));
	const float ca = (float)ang.Cos(), sa = (float)ang.Sin();
	const float px = x, py = float(-k0), pz = y;		// x, up, -y: the renderer's space

	// Build's y points south, so facing angle a, forward is (cos a, -sin a) in
	// x/-y and left is (sin a, cos a).
	const float flip = xflip ? -1.f : 1.f;
	const ModelPlace at = { { sxy * ca, 0, -sxy * sa }, { flip * sxy * sa, 0, flip * sxy * ca }, { 0, zs * sz, 0 },
		{ px, py + zoff * sz, pz } };
	const auto viewPlayer = PlayerArray[myconnectindex];
	const bool viewOwned = viewPlayer && owner == viewPlayer->GetActor();
	state.SetSpriteDraw(true, viewOwned);
	state.SetSpriteClass(owner->GetClass()->TypeName.GetChars(), owner);
	DrawMD3(state, mdl, *md, *pt, palette, tile, f0, f1, inter, at);
}

//==========================================================================
//
// First-person weapons as High Resolution Pack models, in the path traced scene.
//
// hud_drawsprite hands over every weapon sprite before the scene is drawn. One
// whose tile has a model with a "hud" block is kept here and drawn as geometry
// right in front of the camera, where the level's light reaches it.
//
// Placement is EDuke32's polymost_dorotatespritemodel, which the blocks were
// written against: a view of its own (the block's fov, else 90 degrees) with
// the model at the block's offset plus the sprite's place on the screen. Here
// the game's one camera has to see both, so the weapon is squeezed sideways to
// cover the same part of the picture, and shrunk towards the eye, which changes
// nothing on the screen but keeps it out of the walls.
//
//==========================================================================

#ifdef _WIN32
bool RTXWantsGlobalGeometry();
#else
static bool RTXWantsGlobalGeometry() { return false; }
#endif

CVARD(Bool, hw_hudmodels, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "ray tracing: draw the weapon in your hands as the High Resolution Pack's 3D model")

struct HudModel { FTextureID tile; int pal, shade; float x, y, scale, angle; bool flipped; };
static TArray<HudModel> hudModels;

void ClearHudModels()
{
	hudModels.Clear();
}

// Whether the weapon sprite is taken care of: to be drawn as a model, or hidden because another one includes it.
bool QueueHudModel(double sx, double sy, double sz, double a, FTextureID texid, int shade, int pal, int dastat)
{
	// Only the path tracer: the other renderers would need the depth buffer cleared for it.
	if (!hw_models || !hw_hudmodels || (dastat & RS_TRANS1) || !RTXWantsGlobalGeometry() || !screen->BuffersArePersistent()) return false;
	const bool flipped = dastat & RS_XFLIPHUD;
	auto hud = modelManager.GetHud(texid, flipped);
	ModelDescriptor* md;
	if (!TileModel(texid, pal, &md)) return false;
	// The weapon's other tiles have no place of their own: the chaingun's flash
	// is drawn behind the sprite, and would be in front of the model.
	// A sprite only its mirror image has a place for (half the scuba mask) stays.
	if (!hud) return md->hud && !modelManager.GetHud(texid, !flipped);
	if (hud->flags & HUDFLAG_HIDE) return true;

	if (dastat & RS_TOPLEFT)
	{
		// Away from the middle of the picture, not towards it: that is what EDuke32 does, and the offsets allow for it.
		auto tex = TexMan.GetGameTexture(texid);
		sx -= (tex->GetDisplayWidth() * 0.5 + tex->GetDisplayLeftOffset()) * sz;
		sy -= (tex->GetDisplayHeight() * 0.5 + tex->GetDisplayTopOffset()) * sz;
	}
	hudModels.Push({ texid, pal, shade, float(sx / 160 - 1), float(sy / 100 - 1), float(sz), float(a * (M_PI / 180)), flipped });
	return true;
}

void DrawHudModels(HWDrawInfo* di, FRenderState& state)
{
	static TMap<unsigned, std::pair<int, uint32_t>> playing;	// model and hand: the frame shown, and since when
	const uint32_t now = (uint32_t)I_msTime();
	const float* view = di->VPUniforms.mViewMatrix.get();
	const float* proj = di->VPUniforms.mProjectionMatrix.get();
	// Walls stay about 10 map units from the eye, so what is drawn this frame is
	// shrunk, all by the same amount, to end before that.
	const float reach = 8.f;
	struct Posed { const HudModel* h; FMD3Model* mdl; ModelDescriptor* md; ModelTileFrame* pt; FGameTexture* tile; int f0, f1; float inter; ModelPlace at; };
	static TArray<Posed> posed;
	posed.Clear();
	float farthest = 1.f;
	const FVector3 eye((float)di->Viewpoint.Pos.X, (float)di->Viewpoint.Pos.Z, (float)di->Viewpoint.Pos.Y);

	for (auto& h : hudModels)
	{
		ModelDescriptor* md;
		ModelTileFrame* pt;
		auto mdl = TileModel(h.tile, h.pal, &md, &pt);
		auto hud = modelManager.GetHud(h.tile, h.flipped);
		if (!mdl || !hud) continue;
		mdl->EnsureGeometry();

		auto& play = playing[pt->modelid * 2 + h.flipped];
		if (play.first != pt->framenum + 1) play = { pt->framenum + 1, now };
		int f0 = pt->framenum, f1 = f0;
		float inter = 0;
		if (auto anim = ModelAnimAt(*md, f0)) ModelAnimFrames(*anim, now - play.second, f0, f1, inter);

		// The blocks' space: right, up, forward.
		FVector3 anchor = { hud->add.X, hud->add.Y, hud->add.Z };
		if (!(hud->flags & HUDFLAG_NOBOB)) { anchor.X += h.x; anchor.Y += h.y; }
		anchor.Y *= -0.8f;
		auto tile = TexMan.GetGameTexture(h.tile);
		const float unit = 0.005f * md->bscale;
		const float t = float(hud->angadd * (M_PI / 1024)), ct = cosf(t), st = sinf(t);
		ModelPlace m = { { st * unit, 0, ct * unit }, { -ct * unit, 0, st * unit }, { 0, unit, 0 }, { 0, 0, 0 } };
		m.origin = m.z * (md->zadd + md->yoffset);
		if (h.flipped)
		{
			// EDuke32 turns the mirrored hand upside down and the picture back: a mirror image, hung from the tile's top.
			m.x.X = -m.x.X; m.y.X = -m.y.X; m.z.X = -m.z.X; m.origin.X = -m.origin.X;
			if (tile) anchor.Y -= float(tile->GetDisplayHeight() / 128);
		}

		// From that space's view to the game's: the same place in the picture, at the same depth.
		const float f = hud->fov > 0 ? 1.f / tanf(hud->fov * 2.56f * float(M_PI / 4096)) : 1.f;
		const float side = f * (4.f / 3.f) / proj[5] * h.scale;
		const float ca = cosf(h.angle), sa = sinf(h.angle);
		auto place = [&](const FVector3& v)		// a direction; the eye is the origin
		{
			const FVector3 e(v.X * side, v.Y * side, -v.Z);
			return FVector3(view[0] * e.X + view[1] * e.Y + view[2] * e.Z, view[4] * e.X + view[5] * e.Y + view[6] * e.Z,
				view[8] * e.X + view[9] * e.Y + view[10] * e.Z);
		};
		auto roll = [&](const FVector3& v) { return FVector3(v.X * ca - v.Y * sa, v.Y * ca + v.X * sa, v.Z); };
		const ModelPlace at = { place(roll(m.x)), place(roll(m.y)), place(roll(m.z)), place(roll(m.origin) + anchor) };
		for (auto& surf : mdl->Surfaces)
		{
			if (surf.Vertices.Size() < (f0 + 1) * surf.numVertices) continue;
			for (unsigned i = 0; i < surf.numVertices; i++)
			{
				const auto& v = surf.Vertices[f0 * surf.numVertices + i];
				farthest = max(farthest, (float)(at.origin + at.x * v.x + at.y * v.y + at.z * v.z).LengthSquared());
			}
		}
		posed.Push({ &h, mdl, md, pt, tile, f0, f1, inter, at });
	}

	const float k = reach / sqrtf(farthest);
	for (auto& p : posed)
	{
		const ModelPlace at = { p.at.x * k, p.at.y * k, p.at.z * k, eye + p.at.origin * k };
		const float light = PalEntry(shadeToLight(p.h->shade)).r / 255.f;	// for d3d12_rt_hud_fill
		state.SetColor(light, light, light, 1.f);
		state.SetSpriteDraw(true, true);	// the viewer's own: its glow lights nothing
		DrawMD3(state, p.mdl, *p.md, *p.pt, p.h->pal, p.tile, p.f0, p.f1, p.inter, at, true, p.h->flipped);
	}
}
