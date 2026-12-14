//-------------------------------------------------------------------------
//
// Feeds the external lighting/texture editor.
//
// Explaining a lighting or texture problem from inside the game does not
// work: you can point a crosshair at a surface but not say which of the
// hundreds like it you mean, nor see the level's layout while you do it. So
// the level's geometry is exported for an editor that draws the map from
// above, and that editor drives this session through rtx/command.txt - no
// window ever has to take focus from whoever is playing.
//
//-------------------------------------------------------------------------

#include <map>
#include <set>
#include <vector>
#include "build.h"
#include "coreplayer.h"
#include "d_net.h"
#include "gamestate.h"
#include "mapinfo.h"
#include "cmdlib.h"
#include "i_time.h"
#include "c_dispatch.h"
#include "printf.h"
#include "texturemanager.h"
#include "coreactor.h"
#include "g_mapinfo.h"
#include "vm.h"
#include "filesystem.h"
#include "resourcefile.h"
#include "models/modeldata.h"
#include "buildtiles.h"
#include "gamefuncs.h"
#include "rendering/scene/hw_surfaceid.h"

FString RTXCanonicalMaterialName(const char* name);
const char* RTXCurrentMapLabel();

//---------------------------------------------------------------------------
//
// The name the ray tracer knows a texture by, so the editor's names line up
// with the ones in materials.txt.
//
//---------------------------------------------------------------------------

static FString TextureKey(FTextureID id)
{
	if (!id.isValid()) return FString();
	auto tex = TexMan.GetGameTexture(id);
	if (!tex) return FString();
	return RTXCanonicalMaterialName(tex->GetName().GetChars());
}

static void WriteJsonString(FILE* f, const char* s)
{
	fputc('"', f);
	for (const char* p = s; p && *p; p++)
	{
		if (*p == '"' || *p == '\\') fputc('\\', f);
		fputc(*p, f);
	}
	fputc('"', f);
}

//---------------------------------------------------------------------------
//
// Writes the level's plan to rtx/map.json: every sector with its heights and
// flat textures, every wall with its endpoints and textures. Surfaces are
// named exactly as the ray tracer names them, so the editor can look up what
// a polygon is currently set to.
//
//---------------------------------------------------------------------------

void RTXExportMap()
{
	if (gamestate != GS_LEVEL || sector.Size() == 0) return;

	FString dir = progdir + "rtx";
	CreatePath(dir.GetChars());
	FString tmp = progdir + "rtx/map.tmp";
	FString path = progdir + "rtx/map.json";
	FILE* f = fopen(tmp.GetChars(), "wb");
	if (!f) return;

	fprintf(f, "{\n  \"map\": ");
	WriteJsonString(f, RTXCurrentMapLabel());
	fprintf(f, ",\n  \"sectors\": [\n");
	for (unsigned i = 0; i < sector.Size(); i++)
	{
		const auto& s = sector[i];
		fprintf(f, "    {\"i\": %u, \"floorz\": %.3f, \"ceilingz\": %.3f, \"floortex\": ", i, s.floorz, s.ceilingz);
		WriteJsonString(f, TextureKey(s.floortexture).GetChars());
		fprintf(f, ", \"ceiltex\": ");
		WriteJsonString(f, TextureKey(s.ceilingtexture).GetChars());
		fprintf(f, ", \"walls\": [");
		for (unsigned w = 0; w < s.walls.Size(); w++)
			fprintf(f, "%s%d", w ? "," : "", ::wall.IndexOf(&s.walls[w]));
		fprintf(f, "]}%s\n", i + 1 < sector.Size() ? "," : "");
	}
	fprintf(f, "  ],\n  \"walls\": [\n");
	for (unsigned i = 0; i < ::wall.Size(); i++)
	{
		const auto& w = ::wall[i];
		const auto* p2 = w.point2Wall();
		fprintf(f, "    {\"i\": %u, \"x1\": %.3f, \"y1\": %.3f, \"x2\": %.3f, \"y2\": %.3f, "
			"\"sector\": %d, \"nextsector\": %d, \"tex\": ",
			i, w.pos.X, w.pos.Y, p2 ? p2->pos.X : w.pos.X, p2 ? p2->pos.Y : w.pos.Y,
			w.sector, w.nextsector);
		WriteJsonString(f, TextureKey(w.walltexture).GetChars());
		fprintf(f, ", \"overtex\": ");
		WriteJsonString(f, TextureKey(w.overtexture).GetChars());
		fprintf(f, "}%s\n", i + 1 < ::wall.Size() ? "," : "");
	}
	// Sprites as the level starts: where the fires, lamps and props are, so a
	// camera path can be aimed at them.
	fprintf(f, "  ],\n  \"sprites\": [\n");
	TSpriteIterator<DCoreActor> it;
	bool first = true;
	while (auto act = it.Next())
	{
		fprintf(f, "%s    {\"x\": %.2f, \"y\": %.2f, \"z\": %.2f, \"sector\": %d, \"stat\": %d, \"tex\": ",
			first ? "" : ",\n", act->spr.pos.X, act->spr.pos.Y, act->spr.pos.Z,
			act->insector() ? sector.IndexOf(act->sector()) : -1, (int)act->spr.statnum);
		WriteJsonString(f, TextureKey(act->spr.spritetexture()).GetChars());
		fprintf(f, ", \"class\": ");
		WriteJsonString(f, act->GetClass()->TypeName.GetChars());
		fprintf(f, "}");
		first = false;
	}
	fprintf(f, "\n  ]\n}\n");
	fclose(f);
	remove(path.GetChars());
	rename(tmp.GetChars(), path.GetChars());
	Printf("rtx: exported %u sectors, %u walls to rtx/map.json\n",
		sector.Size(), ::wall.Size());
}

CCMD(rtx_exportmap)
{
	RTXExportMap();
}

// Exported once per level, when the map the exporter last wrote no longer
// matches the one being played.
void RTXExportMapIfChanged()
{
	extern void RTXEnsureClassTiles();
	RTXEnsureClassTiles();
	static FString lastMap;
	if (gamestate != GS_LEVEL) return;
	const char* label = RTXCurrentMapLabel();
	if (!label || !label[0] || lastMap.Compare(label) == 0) return;
	lastMap = label;
	RTXExportMap();
}

//---------------------------------------------------------------------------
//
// Puts the player in a sector chosen on the editor's map.
//
// This is the reliable way to move: rooms in Build are stacked at the same
// x/y, so coordinates alone are ambiguous and a warp guessing its own sector
// lands one floor out. A click on the plan names the sector outright, and the
// height comes from that sector's floor rather than from a remembered z.
//
//---------------------------------------------------------------------------

//---------------------------------------------------------------------------
//
// The player's own body, for the ray tracer to cast a shadow from.
//
// In first person the player's sprite is never drawn, so the draw capture -
// which is where all the other shadow casters come from - never sees it, and
// the one thing always standing in the light casts nothing. This reports the
// body directly instead.
//
// Returned in the game's own coordinates. The renderer converts: it works in
// (x, z, -y), which is not obvious and is worth converting in exactly one
// place.
//
//---------------------------------------------------------------------------

bool RTXPlayerShadowBody(float* x, float* y, float* zFeet, float* zHead, float* radius)
{
	if (gamestate != GS_LEVEL) return false;
	const auto p = PlayerArray[myconnectindex];
	const auto pActor = p ? p->GetActor() : nullptr;
	if (!pActor) return false;

	*x = (float)pActor->spr.pos.X;
	*y = (float)pActor->spr.pos.Y;
	// Build's vertical runs downwards, so the head is the smaller value.
	*zFeet = (float)pActor->spr.pos.Z;
	*zHead = (float)(pActor->spr.pos.Z - 64.0);
	// clipdist is the collision radius, which is about the width of the body
	// and does not vary with the sprite frame - a shadow that changed size as
	// the walk cycle played would be worse than none.
	const double r = pActor->clipdist > 0 ? pActor->clipdist : 16.0;
	*radius = (float)r;
	return true;
}

//---------------------------------------------------------------------------
//
// Duke's body for the shadow: the High Resolution Pack's model
// (1405_duke2013.md3), read straight from the pack. Raze does not draw
// models, so the path tracer would otherwise only have a box to cast.
// Shadow rays see it; the camera does not (first person).
//
//---------------------------------------------------------------------------

struct RTXModelFrame { std::vector<float> tris; float minZ = 0, maxZ = 0; };
static std::vector<RTXModelFrame> sDukeFrames;
static std::map<FString, int> sDukeFrameByName;
static bool sDukeTried = false;

static void LoadDukeModel()
{
	sDukeTried = true;
	// From the High Resolution Pack - loaded with the game, or, when it is not
	// (a mod that is not made for it, Classic art), straight from the pack's
	// zip: the shadow is Duke's shape either way, not two crossed boards.
	static const char* const kPath = "highres/sprites/characters/1405_duke2013.md3";
	FileSys::FileData data;
	const int lump = fileSystem.FindFile(kPath);
	if (lump >= 0) data = fileSystem.ReadFile(lump);
	else
	{
		extern FString LauncherFindHRP();
		const FString zip = LauncherFindHRP();
		std::unique_ptr<FileSys::FResourceFile> rf(zip.Len() ? FileSys::FResourceFile::OpenResourceFile(zip.GetChars(), true) : nullptr);
		const int e = rf ? rf->FindEntry(kPath) : -1;
		if (e < 0) return;
		data = rf->Read(e);
	}
	const uint8_t* b = (const uint8_t*)data.data();
	const size_t size = data.size();
	auto i32 = [&](size_t o) { int32_t v = 0; if (o + 4 <= size) memcpy(&v, b + o, 4); return v; };
	if (size < 108 || memcmp(b, "IDP3", 4) != 0) return;
	const int numFrames = i32(76), numSurfaces = i32(84), ofsFrames = i32(92), ofsSurfaces = i32(100);
	if (numFrames <= 0 || numFrames > 4096) return;
	sDukeFrames.assign(numFrames, {});
	for (int f = 0; f < numFrames; f++)
	{
		char name[17] = {};
		const size_t o = (size_t)ofsFrames + (size_t)f * 56 + 40;
		if (o + 16 <= size) memcpy(name, b + o, 16);
		sDukeFrameByName[FString(name).MakeLower()] = f;
		sDukeFrames[f].minZ = FLT_MAX;
		sDukeFrames[f].maxZ = -FLT_MAX;
	}
	size_t so = (size_t)ofsSurfaces;
	for (int si = 0; si < numSurfaces && so + 108 <= size; si++)
	{
		const int sFrames = i32(so + 72), numVerts = i32(so + 80), numTris = i32(so + 84);
		const int ofsTris = i32(so + 88), ofsXYZ = i32(so + 100), ofsEnd = i32(so + 104);
		if (sFrames == numFrames && numVerts > 0 && numTris > 0)
			for (int f = 0; f < numFrames; f++)
			{
				auto& out = sDukeFrames[f];
				auto vert = [&](int v, float* p)
				{
					const size_t o = so + ofsXYZ + ((size_t)f * numVerts + v) * 8;
					int16_t xyz[3] = {};
					if (o + 6 <= size) memcpy(xyz, b + o, 6);
					for (int k = 0; k < 3; k++) p[k] = xyz[k] / 64.0f;
				};
				for (int t = 0; t < numTris; t++)
				{
					const size_t o = so + ofsTris + (size_t)t * 12;
					for (int k = 0; k < 3; k++)
					{
						const int v = i32(o + k * 4);
						float p[3] = {};
						if (v >= 0 && v < numVerts) vert(v, p);
						out.tris.insert(out.tris.end(), p, p + 3);
						out.minZ = (std::min)(out.minZ, p[2]);
						out.maxZ = (std::max)(out.maxZ, p[2]);
					}
				}
			}
		if (ofsEnd <= 0) break;
		so += ofsEnd;
	}
	Printf("rtx: Duke's model for his shadow: %d frames, %zu triangles\n", numFrames,
		sDukeFrames.empty() ? (size_t)0 : sDukeFrames[0].tris.size() / 9);
}

// The actors that have a High Resolution Pack model, and where they are:
// for finding a scene to look at them in. "rtx_models <class>" filters.
CCMD(rtx_models)
{
	if (gamestate != GS_LEVEL) return;
	TSpriteIterator<DCoreActor> it;
	int n = 0;
	while (auto a = it.Next())
	{
		if (!modelManager.CheckModel(a->spr.spritetexture(), a->spr.pal)) continue;
		const char* cls = a->GetClass()->TypeName.GetChars();
		if (argv.argc() > 1 && stricmp(argv[1], cls)) continue;
		auto tex = TexMan.GetGameTexture(a->spr.spritetexture());
		Printf("rtx_models: %s %s at %.1f %.1f %.1f sector %d\n", cls, tex ? tex->GetName().GetChars() : "?",
			a->spr.pos.X, a->spr.pos.Y, a->spr.pos.Z, a->sectno());
		n++;
	}
	Printf("rtx_models: %d actors (%d models, %d tile frames defined)\n", n, (int)modelManager.modelDescs.Size(),
		(int)modelManager.frameMap.CountUsed());
}

// The model posed where the player stands, in the ray tracer's space
// (x, -z, -y), animated: idle when still, the run cycle when moving.
CVAR(Float, rtx_player_model_offset, 0.0f, 0)	// debug: move the shadow body this far ahead to look at it
bool RTXPlayerModelTris(std::vector<float>& out)
{
	if (gamestate != GS_LEVEL) return false;
	if (!sDukeTried) LoadDukeModel();
	if (sDukeFrames.empty()) return false;
	const auto p = PlayerArray[myconnectindex];
	const auto pActor = p ? p->GetActor() : nullptr;
	if (!pActor) return false;

	const double x = pActor->spr.pos.X, y = pActor->spr.pos.Y, z = pActor->spr.pos.Z;
	static double lastX = x, lastY = y;
	static uint64_t lastMs = I_msTime();
	static float speed = 0;
	const uint64_t now = I_msTime();
	if (now > lastMs)
	{
		const double moved = sqrt((x - lastX) * (x - lastX) + (y - lastY) * (y - lastY));
		speed = (float)(moved / ((now - lastMs) / 1000.0));
		lastX = x; lastY = y; lastMs = now;
	}
	// Idle: frame5..frame10 at 3 a second; running: frame30..frame49 at 30.
	const bool running = speed > 20.0f;
	const int first = running ? 30 : 5, count = running ? 20 : 6, fps = running ? 30 : 3;
	FString name;
	name.Format("frame%d", first + (int)((now * fps / 1000) % count));
	auto it = sDukeFrameByName.find(name);
	const RTXModelFrame& fr = sDukeFrames[it != sDukeFrameByName.end() ? it->second : 0];
	if (fr.tris.empty() || fr.maxZ <= fr.minZ) return false;

	// Sized to the player: about 58 units from the feet to the top of the head.
	const float s = 58.0f / (fr.maxZ - fr.minZ);
	const double a = pActor->spr.Angles.Yaw.Radians();
	const float ca = (float)cos(a), sa = (float)sin(a);
	// Build: x east, y south, z down. Model: x forward, y left, z up.
	const float fwd[3] = { ca, 0.0f, -sa }, left[3] = { sa, 0.0f, ca };
	const float ahead = rtx_player_model_offset;
	const size_t n = fr.tris.size() / 3 * 3, at = out.size();
	out.resize(at + n);		// written in place: a push_back per float was most of the shadow's cost
	float* o = out.data() + at;
	for (size_t i = 0; i < n; i += 3)
	{
		const float mx = fr.tris[i] * s + ahead, my = fr.tris[i + 1] * s, mz = (fr.tris[i + 2] - fr.minZ) * s;
		o[i] = (float)x + mx * fwd[0] + my * left[0];
		o[i + 1] = (float)-z + mz;		// the ray tracer's y is up: -z
		o[i + 2] = (float)-y + mx * fwd[2] + my * left[2];
	}
	return true;
}

//---------------------------------------------------------------------------
//
// A hash of everything static geometry is built from.
//
// The ray tracer keeps the level's walls and flats in a bottom-level
// acceleration structure across frames instead of rebuilding them every frame.
// This is how it knows when that is no longer valid: it covers the shapes
// (floor and ceiling heights, slopes, wall positions), what is drawn on them
// (textures, palettes, shade) and the flags that change how they are drawn.
//
// Doors, lifts, moving floors and animated flats all move one of these, so a
// change here is exactly the set of things that must invalidate the cache.
// Sprites are not included - they are rebuilt every frame regardless.
//
//---------------------------------------------------------------------------

uint64_t RTXStaticWorldHash()
{
	if (gamestate != GS_LEVEL) return 0;

	uint64_t h = 1469598103934665603ull;			// FNV-1a
	auto mix = [&h](uint64_t v)
	{
		h ^= v;
		h *= 1099511628211ull;
	};
	auto mixf = [&mix](double d)
	{
		// Quantised: a floor interpolating between two heights would otherwise
		// invalidate the cache on every frame of its travel, which it should -
		// but float noise on a stationary one should not.
		mix((uint64_t)(int64_t)(d * 16.0));
	};

	mix(sector.Size());
	for (unsigned i = 0; i < sector.Size(); i++)
	{
		const auto& s = sector[i];
		mixf(s.floorz); mixf(s.ceilingz);
		mixf(s.floorheinum); mixf(s.ceilingheinum);
		mix(s.floortexture.GetIndex()); mix(s.ceilingtexture.GetIndex());
		mix((uint64_t)(uint8_t)s.floorshade); mix((uint64_t)(uint8_t)s.ceilingshade);
		mix(s.floorpal); mix(s.ceilingpal);
		mix(s.floorstat); mix(s.ceilingstat);
		mixf(s.floorxpan_); mixf(s.floorypan_);
		mixf(s.ceilingxpan_); mixf(s.ceilingypan_);
	}
	mix(::wall.Size());
	for (unsigned i = 0; i < ::wall.Size(); i++)
	{
		const auto& w = ::wall[i];
		mixf(w.pos.X); mixf(w.pos.Y);
		mix(w.walltexture.GetIndex()); mix(w.overtexture.GetIndex());
		mix((uint64_t)(uint8_t)w.shade); mix(w.pal);
		mix(w.cstat);
		mixf(w.xpan_); mixf(w.ypan_);
		mixf(w.xrepeat); mixf(w.yrepeat);
	}
	return h;
}

CCMD(rtx_place)
{
	if (argv.argc() < 4)
	{
		Printf("rtx_place <sector> <x> <y> [yaw] [pitch] [eye z]: stand in a sector chosen on the map\n");
		return;
	}
	if (gamestate != GS_LEVEL)
	{
		Printf("rtx_place: must be in a level\n");
		return;
	}
	const int sectnum = atoi(argv[1]);
	if (sectnum < 0 || sectnum >= (int)sector.Size())
	{
		Printf("rtx_place: sector %d out of range\n", sectnum);
		return;
	}
	const auto p = PlayerArray[myconnectindex];
	const auto pActor = p ? p->GetActor() : nullptr;
	if (!pActor)
	{
		Printf("rtx_place: no player actor\n");
		return;
	}

	auto* sect = &sector[sectnum];
	ChangeActorSect(pActor, sect);
	// The game may hold its own idea of which sector the player is in; without
	// telling it, the next tic clips against the old sector and drags the player
	// back - which is what every failed placement in this project turned out to
	// be.
	p->SyncSectorAfterTeleport(sect);
	DVector3 dest(atof(argv[2]), atof(argv[3]), sect->floorz);
	pActor->spr.pos = dest;
	if (argv.argc() > 4) pActor->spr.Angles.Yaw = DAngle::fromDeg(atof(argv[4]));
	// Optional pitch and eye height, for a camera path recorded frame by frame
	// with the playsim frozen (tools/record_showcase.py): nothing then moves
	// the player off the given eye position.
	if (argv.argc() > 5) pActor->spr.Angles.Pitch = DAngle::fromDeg(atof(argv[5]));
	if (argv.argc() > 6)
	{
		pActor->spr.pos.Z = atof(argv[6]) - pActor->viewzoffset;
		pActor->vel.Zero();
	}
	p->ViewAngles.Yaw = nullAngle;
	p->ViewAngles.Pitch = nullAngle;
	p->ViewAngles.Roll = nullAngle;
	pActor->backuploc();
	Printf("rtx_place: sector %d at %.2f %.2f %.2f\n", sectnum, dest.X, dest.Y, dest.Z);
}


//---------------------------------------------------------------------------
//
// Freezing and single-stepping the playsim.
//
// Animated things are the hardest to light: a fire cycles its tiles, an
// explosion lasts a moment, a door moves. Holding the playsim still lets a
// particular frame be judged and edited, and stepping advances it one tic at
// a time to check the frames either side. The renderer keeps drawing while
// frozen, so the ray traced result is still live.
//
//---------------------------------------------------------------------------

static bool sPlaysimFrozen = false;
static int sPlaysimSteps = 0;
// A freeze releases itself. A tool that can stop the game must not be able to
// leave it stopped: a script that died between freezing and unfreezing left
// the game wedged with no way back except quitting it.
static uint64_t sFreezeUntil = 0;		// 0 = hold until told otherwise
static const uint64_t FREEZE_TIMEOUT_MS = 120000;

// Asked once per tic by the main loop, and consumes a step when one is
// pending - so only the loop may call it.
bool RTXPlaysimFrozen()
{
	if (!sPlaysimFrozen) return false;
	if (sFreezeUntil && I_msTime() > sFreezeUntil)
	{
		sPlaysimFrozen = false;
		sPlaysimSteps = 0;
		Printf("rtx_freeze: released automatically after %llus\n",
			(unsigned long long)(FREEZE_TIMEOUT_MS / 1000));
		return false;
	}
	if (sPlaysimSteps > 0)
	{
		sPlaysimSteps--;
		return false;			// let exactly this tic through
	}
	return true;
}

// The same answer without consuming anything, for reporting.
// Whether a wall texture is a TV or monitor screen.
//
// The game already knows: its breakables table gives every screen the same
// handler, DukeBreakWalls.ScreenBreak - that is what shatters them with the
// glass sound. Asking it covers the animated screens, the noise screens, the
// OJ and FEMPIC monitors and whatever a mod adds, where a list of names would
// cover only what someone remembered to write down.
bool RTXIsScreenTexture(int textureIndex)
{
	const BreakWallRec* rec = breakWallMap.CheckKey(textureIndex);
	if (!rec || !rec->handler) return false;
	const char* name = rec->handler->PrintableName ? rec->handler->PrintableName : rec->handler->Name.GetChars();
	return name && strstr(name, "ScreenBreak") != nullptr;
}

bool RTXPlaysimIsFrozen()
{
	return sPlaysimFrozen;
}

// Counts only the tics that actually advanced the world. gametic keeps
// climbing while frozen because it counts network tics, so it cannot show
// whether animation is moving.
static int sPlaysimTics = 0;
void RTXPlaysimTicked() { sPlaysimTics++; }
int RTXPlaysimTicCount() { return sPlaysimTics; }

// The editor holds the playsim still while it is open.
//
// It used to do that with the console "pause" command, which is a toggle
// routed through the network path: pausing stops the tics that would carry the
// unpause, so leaving the editor left the game stopped and unable to move.
// This sets the state directly, and only releases what it took.
static bool sEditorFroze = false;

void RTXFreezeForEditor(bool on)
{
	if (on)
	{
		if (sPlaysimFrozen) return;			// someone else already holds it
		sPlaysimFrozen = true;
		sPlaysimSteps = 0;
		sFreezeUntil = 0;					// held for as long as the editor is open
		sEditorFroze = true;
	}
	else if (sEditorFroze)
	{
		sPlaysimFrozen = false;
		sPlaysimSteps = 0;
		sFreezeUntil = 0;
		sEditorFroze = false;
	}
}

CCMD(rtx_freeze)
{
	if (argv.argc() > 1) sPlaysimFrozen = atoi(argv[1]) != 0;
	else sPlaysimFrozen = !sPlaysimFrozen;
	sPlaysimSteps = 0;
	// A second argument of 0 holds indefinitely; anything else, including
	// nothing, releases on its own so a crashed tool cannot strand the game.
	const bool indefinite = argv.argc() > 2 && atoi(argv[2]) == 0;
	sFreezeUntil = (sPlaysimFrozen && !indefinite) ? I_msTime() + FREEZE_TIMEOUT_MS : 0;
	Printf("rtx_freeze: playsim %s%s\n", sPlaysimFrozen ? "frozen" : "running",
		(sPlaysimFrozen && !indefinite) ? " (releases itself in 120s)" : "");
}

CCMD(rtx_step)
{
	if (!sPlaysimFrozen)
	{
		sPlaysimFrozen = true;
		Printf("rtx_step: froze the playsim\n");
	}
	sPlaysimSteps += argv.argc() > 1 ? (std::max)(1, atoi(argv[1])) : 1;
	if (sFreezeUntil) sFreezeUntil = I_msTime() + FREEZE_TIMEOUT_MS;
	Printf("rtx_step: advancing %d tic(s)\n", sPlaysimSteps);
}

//---------------------------------------------------------------------------
//
// Which tiles each actor class draws itself with.
//
// Duke animates an effect by changing the actor frame, so the frames of an
// explosion are separate tiles that only the class relates - the name table
// names the first one and nothing names the rest. Tagging a whole effect
// therefore has to go through the class.
//
// The registry is filled from actors that actually get drawn, taking the
// sprite set from the instance. Walking the class table to find the same
// information crashed the game.
//
//---------------------------------------------------------------------------

// class -> the material keys it has been seen drawn with.
//
// The declared sprite set is not enough: Duke advances an effect by writing
// the frame directly, so DukeExplosion2 declares one tile and is drawn with a
// dozen. Nothing in the data relates them, so they are learned from actual
// draws and remembered, which is why an effect only has to play once.
static std::map<FString, std::set<FString>> sClassMaterials;
static bool sClassDirty = false;

void RTXNoteClassMaterial(const char* cls, const char* material)
{
	if (!cls || !cls[0] || !material || !material[0]) return;
	auto& set = sClassMaterials[cls];
	if (set.insert(material).second) sClassDirty = true;
}

// Written whole rather than appended: a class gains frames over time, so the
// line for it changes rather than growing a new one.
void RTXSaveClassMaterials()
{
	if (!sClassDirty) return;
	sClassDirty = false;
	FString dir = progdir + "rtx";
	CreatePath(dir.GetChars());
	FString path = progdir + "rtx/classtiles.txt";
	FILE* f = fopen(path.GetChars(), "wb");
	if (!f) return;
	for (const auto& e : sClassMaterials)
	{
		fprintf(f, "%s", e.first.GetChars());
		for (const auto& m : e.second) fprintf(f, " %s", m.GetChars());
		fprintf(f, "\n");
	}
	fclose(f);
}

void RTXLoadClassTiles()
{
	FString path = progdir + "rtx/classtiles.txt";
	FILE* f = fopen(path.GetChars(), "r");
	if (!f) return;
	char line[8192];
	while (fgets(line, sizeof line, f))
	{
		char* tok = strtok(line, " \r\n\t");
		if (!tok) continue;
		FString cls = tok;
		while ((tok = strtok(nullptr, " \r\n\t")))
			if (tok[0]) sClassMaterials[cls].insert(tok);
	}
	fclose(f);
	if (!sClassMaterials.empty())
		Printf("rtx: %u actor classes known from earlier sessions\n", (unsigned)sClassMaterials.size());
}

// Loaded once, before anything asks. Patterns are expanded by class when the
// material overrides load, and with the intro cutscene skipped that happens
// before the first level frame - the classes were not known yet, so no
// DukeFire frame got its light.
void RTXEnsureClassTiles()
{
	static bool loaded = false;
	if (loaded) return;
	loaded = true;
	RTXLoadClassTiles();
}

void RTXForEachClassMaterial(void* ctx, void (*fn)(void*, const char*, const char*))
{
	RTXEnsureClassTiles();
	for (const auto& e : sClassMaterials)
		for (const auto& m : e.second) fn(ctx, e.first.GetChars(), m.GetChars());
}

//---------------------------------------------------------------------------
//
// For the displacement: does the surface across this outer edge of a
// displaced wall or floor stand up on its room side - a wall on the floor, a
// step up, an inside corner between walls?
//
// There the relief can run right up to the edge: the gap carving opens is
// closed by a strip lying in the other surface's plane, below or behind it,
// so the stones go on into the wall. Not at an outside corner (a ledge's lip,
// a pillar's edge): there the strip would lie flat over the other surface's
// own relief. Nor where the next surface carries on in the same plane (the
// next sector's floor at the same height, a straight wall's next stretch):
// both of those fade out instead, or the seam is a slit.
//
// a, b and out (the surface's normal, into the room) are in the renderer's
// space, which is (x, -z, -y) of the game's.
//
//---------------------------------------------------------------------------

bool RTXEdgeTurns(uint32_t surfaceId, const float* a, const float* b, const float* out)
{
	if (gamestate != GS_LEVEL || surfaceId == RTX_SURF_NONE) return false;
	const uint32_t index = surfaceId & RTX_SURF_INDEX;
	const DVector2 pa(a[0], -a[2]), pb(b[0], -b[2]), mid = (pa + pb) / 2;
	auto distToLine = [](const DVector2& p, const DVector2& s, const DVector2& e)
	{
		const DVector2 d = e - s;
		const double l2 = d.LengthSquared();
		if (l2 < 1e-9) return (p - s).Length();
		const double t = clamp(((p - s).dot(d)) / l2, -0.01, 1.01);
		return (p - (s + d * t)).Length();
	};
	if ((surfaceId & RTX_SURF_KIND) == RTX_SURF_FLAT)
	{
		const unsigned si = index / 2;
		if (si >= sector.Size()) return false;
		const sectortype* sec = &sector[si];
		const bool ceiling = (index & 1) != 0;
		for (const auto& w : sec->walls)
		{
			if (distToLine(pa, w.pos, w.point2Wall()->pos) > 0.5 || distToLine(pb, w.pos, w.point2Wall()->pos) > 0.5) continue;
			if (!w.twoSided()) return true;		// a solid wall stands on this edge
			const sectortype* next = w.nextSector();
			const double here = ceiling ? getceilzofslopeptr(sec, mid) : getflorzofslopeptr(sec, mid);
			const double there = ceiling ? getceilzofslopeptr(next, mid) : getflorzofslopeptr(next, mid);
			// The next plane is further into the room (the renderer's up is the
			// game's -z): a step up from a floor, a ceiling coming down.
			return (here - there) * out[1] > 0.5;
		}
		return false;
	}
	const unsigned wi = index / 8;
	if (wi >= wall.Size()) return false;
	const walltype& w = wall[wi];
	if ((pa - pb).Length() > 0.5)
	{
		// The top or bottom: an inside corner if it is where the wall's own
		// sector's floor or ceiling meets it, not the lip of the next sector's.
		const sectortype* sec = w.sectorp();
		const double z = -(a[1] + b[1]) * 0.5;
		return fabs(z - getflorzofslopeptr(sec, mid)) < 0.5 || fabs(z - getceilzofslopeptr(sec, mid)) < 0.5;
	}
	// A side: the wall it shares that corner with, and which way that one goes
	// from the corner. Into the room is an inside corner.
	const bool atStart = (pa - w.pos).Length() < (pa - w.point2Wall()->pos).Length();
	const walltype* other = atStart ? w.lastWall() : w.point2Wall();
	const DVector2 away = (atStart ? other->pos - w.pos : other->point2Wall()->pos - other->pos).Unit();
	const DVector2 roomSide(out[0], -out[2]);
	const DVector2 along = w.delta().Unit();
	return away.dot(roomSide) > 0.7 * roomSide.Length() && fabs(away.dot(along)) < 0.7;	// turns by more than about 45 degrees, inward
}
