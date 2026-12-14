//-------------------------------------------------------------------------
/*
Copyright (C) 2023 Christoph Oelckers
Copyright (C) 2023 Mitchell Richters

This is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.

*/
//------------------------------------------------------------------------- 

#include "gameinput.h"
#include "mapinfo.h"
#include "gamestate.h"
#include "cmdlib.h"
#include "i_time.h"
#include "c_cvars.h"


//---------------------------------------------------------------------------
//
// Input constants used throughout associated functions.
//
//---------------------------------------------------------------------------

// Looking speed (in Build angle).
// Duke:     152 * 30 = 4560;
static constexpr double YAW_LOOKINGSPEED = mapangle(152).Degrees() * 30.;

// Rotating speed (in Build angle).
// Duke:      24 * 30 = 720 (halved for a consistent YAW_LOOKRETURN value)
static constexpr double YAW_ROTATESPEED = mapangle(24).Degrees() * 0.5 * 30.;

// Look return speed (in Build angle).
// Duke: (1 / 4) * 30 = 7.5;
static constexpr double YAW_LOOKRETURN = 0.25 * 30.;

// Look return push (in Build angle).
// Duke:       1 * 30 = 30;
// SW:         1 * 40 = 40;
// Average: 35.;
static constexpr double YAW_LOOKRETURNPUSH = ((mapangle(1).Degrees() * 30.) + (mapangle(1).Degrees() * 40.)) * 0.5;

// Spin standing speed (in Build angle).
// Duke:     128 * 30 = 3840;
// Blood:    128 * 30 = 3840;
static constexpr double YAW_SPINSTAND = mapangle(128).Degrees() * 30.;
static constexpr double YAW_SPINCROUCH = YAW_SPINSTAND * 0.5;

// Look speed (in Build tangent).
// Duke:     12 * 30 = 360;
// SW:       16 * 40 = 640;
// Average: 500.;
static const double PITCH_LOOKSPEED = ((maphoriz(12).Degrees() * 30.) + (maphoriz(16).Degrees() * 40.)) * 0.5;
static const double PITCH_AIMSPEED = PITCH_LOOKSPEED * 0.5;

// Return to centre speed (in Build tangent).
// Duke: (1 / 3) * 30 = 10;
// SW:   (1 / 4) * 40 = 10;
// Average: 10.;
static constexpr double PITCH_CENTERSPEED = ((((1. / 3.) * 30.) + ((1. / 4.) * 40.)) * 0.5) + (3. / 4.); // Plus additional sine offset compensation.

// Horizoff centre speed (in Build tangent).
// Duke: (1 / 8) * 30 = 3.75;
// SW:   (1 / 8) * 40 = 5;
// Average: 4.375;
static constexpr double PITCH_HORIZOFFSPEED = (((1. / 8.) * 30.) + ((1. / 8.) * 40.)) * 0.5;

// Horizoff climb maximum (in Build tangent).
// SW:                = 100;
static const DAngle PITCH_HORIZOFFCLIMB = -maphoriz(100);

// Horizon offset push (in Build tangent).
// Duke:       1 * 30 = 30;
// SW:         1 * 40 = 40;
// Average: 35.;
static const double PITCH_HORIZOFFPUSH = ((maphoriz(1).Degrees() * 30.) + (maphoriz(1).Degrees() * 40.)) * 0.5;

// Constants for new input features, not in the original games.
static const double SCALETOZEROPUSH = (PITCH_HORIZOFFPUSH + YAW_LOOKRETURNPUSH) * 0.5 * (2. / 9.);
static constexpr DAngle PITCH_CNTRSINEOFFSET = DAngle90 * (1. / 8.);
static constexpr DAngle ROLL_TILTAVELMAX = DAngle::fromDeg((90. / 32.) * 1.5);
static constexpr double ROLL_TILTAVELSCALE = (1966426. / 12000000.);
static constexpr double ROLL_TILTRETURN = 15.;


//---------------------------------------------------------------------------
//
// CVARs to control view rolling.
//
//---------------------------------------------------------------------------

EXTERN_CVAR(Int, vr_mode)
CVAR(Float, cl_viewtiltscale, 1.f, CVAR_GLOBALCONFIG | CVAR_ARCHIVE);
CUSTOM_CVAR(Int, cl_viewtilting, 0, CVAR_GLOBALCONFIG | CVAR_ARCHIVE)
{
	if (self < 0) self = 0;
	else if (self > 3) self = 3;
}


//---------------------------------------------------------------------------
//
// Adjust player's pitch by way of keyboard input.
//
//---------------------------------------------------------------------------

void DCorePlayer::doPitchInput()
{
	// Add player's mouse/device input.
	if (cmd.ucmd.ang.Pitch.Degrees())
	{
		actor->spr.Angles.Pitch += cmd.ucmd.ang.Pitch * gameInput.SyncInput();
		cmd.ucmd.actions &= ~SB_CENTERVIEW;
	}

	// Set up a myriad of bools.
	const auto aimingUp = (cmd.ucmd.actions & SB_LOOK_UP) == SB_AIM_UP;
	const auto aimingDown = (cmd.ucmd.actions & SB_LOOK_DOWN) == SB_AIM_DOWN;
	const auto lookingUp = (cmd.ucmd.actions & SB_LOOK_UP) == SB_LOOK_UP;
	const auto lookingDown = (cmd.ucmd.actions & SB_LOOK_DOWN) == SB_LOOK_DOWN;

	// Process keyboard input.
	if (const auto aiming = aimingDown - aimingUp)
	{
		actor->spr.Angles.Pitch += getTicrateAngle(PITCH_AIMSPEED * aiming);
		cmd.ucmd.actions &= ~SB_CENTERVIEW;
	}
	if (const auto looking = lookingDown - lookingUp)
	{
		actor->spr.Angles.Pitch += getTicrateAngle(PITCH_LOOKSPEED * looking);
		cmd.ucmd.actions |= SB_CENTERVIEW;
	}

	// Do return to centre.
	if ((cmd.ucmd.actions & SB_CENTERVIEW) && !(lookingUp || lookingDown))
	{
		const auto pitch = abs(actor->spr.Angles.Pitch);
		const auto scale = pitch > PITCH_CNTRSINEOFFSET ? (pitch - PITCH_CNTRSINEOFFSET).Cos() : 1.;
		if (scaleAngleToZero(actor->spr.Angles.Pitch, PITCH_CENTERSPEED * scale))
		{
			cmd.ucmd.actions &= ~SB_CENTERVIEW;
		}
	}

	// clamp before we finish, factoring in the player's view pitch offset.
	const auto maximum = GetMaxPitch() - ViewAngles.Pitch * (ViewAngles.Pitch < nullAngle);
	const auto minimum = GetMinPitch() - ViewAngles.Pitch * (ViewAngles.Pitch > nullAngle);
	actor->spr.Angles.Pitch = clamp(actor->spr.Angles.Pitch, maximum, minimum);
}


//---------------------------------------------------------------------------
//
// Adjust player's yaw by way of keyboard input.
//
//---------------------------------------------------------------------------

void DCorePlayer::doYawInput()
{
	// Add player's mouse/device input.
	actor->spr.Angles.Yaw += cmd.ucmd.ang.Yaw * gameInput.SyncInput();

	if (cmd.ucmd.actions & SB_TURNAROUND)
	{
		if (YawSpin == nullAngle)
		{
			// currently not spinning, so start a spin
			YawSpin = -DAngle180;
		}
		cmd.ucmd.actions &= ~SB_TURNAROUND;
	}

	if (YawSpin < nullAngle)
	{
		// return spin to 0
		DAngle add = getTicrateAngle(!(cmd.ucmd.actions & SB_CROUCH) ? YAW_SPINSTAND : YAW_SPINCROUCH);
		YawSpin += add;
		if (YawSpin > nullAngle)
		{
			// Don't overshoot our target. With variable factor this is possible.
			add -= YawSpin;
			YawSpin = nullAngle;
		}
		actor->spr.Angles.Yaw += add;
	}
}


//---------------------------------------------------------------------------
//
// Player's slope tilt when playing without a mouse and on a slope.
//
//---------------------------------------------------------------------------

void DCorePlayer::doViewPitch(const bool climbing)
{
	if (cl_slopetilting && canSlopeTilt())
	{
		const auto actorsect = actor->sector();
		if (actorsect && (actorsect->floorstat & CSTAT_SECTOR_SLOPE)) // If the floor is sloped
		{
			// Get a point, 512 (64 for Blood) units ahead of player's position
			const auto rotpt = actor->spr.pos.XY() + actor->spr.Angles.Yaw.ToVector() * (!isBlood() ? 32 : 4);
			auto tempsect = actorsect;
			updatesector(rotpt, &tempsect);

			if (tempsect != nullptr) // If the new point is inside a valid sector...
			{
				// Get the floorz as if the new (x,y) point was still in
				// your sector, unless it's Blood.
				const double j = getflorzofslopeptr(actorsect, actor->spr.pos.XY());
				const double k = getflorzofslopeptr(!isBlood() ? actorsect : tempsect, rotpt);

				// If extended point is in same sector as you or the slopes
				// of the sector of the extended point and your sector match
				// closely (to avoid accidently looking straight out when
				// you're at the edge of a sector line) then adjust horizon
				// accordingly
				if (actorsect == tempsect || (!isBlood() && abs(getflorzofslopeptr(tempsect, rotpt) - k) <= 4))
				{
					ViewAngles.Pitch -= maphoriz((j - k) * (!isBlood() ? 0.625 : 5.5));
				}
			}
		}
	}

	if (cl_slopetilting && climbing)
	{
		// tilt when climbing but you can't even really tell it.
		if (ViewAngles.Pitch > PITCH_HORIZOFFCLIMB)
		{
			ViewAngles.Pitch += getScaledAngle(deltaangle(ViewAngles.Pitch, PITCH_HORIZOFFCLIMB), PITCH_HORIZOFFSPEED, PITCH_HORIZOFFPUSH);
		}
	}
	else
	{
		// Make horizoff grow towards 0 since horizoff is not modified when you're not on a slope.
		scaleAngleToZero(ViewAngles.Pitch, PITCH_HORIZOFFSPEED, PITCH_HORIZOFFPUSH);
	}
}


//---------------------------------------------------------------------------
//
// Player's look left/right key angle handler.
//
//---------------------------------------------------------------------------

void DCorePlayer::doViewYaw()
{
	// Process angle return to zeros.
	scaleAngleToZero(ViewAngles.Yaw, YAW_LOOKRETURN);
	scaleAngleToZero(ViewAngles.Roll, YAW_LOOKRETURN);

	// Process keyboard input.
	if (const auto looking = !!(cmd.ucmd.actions & SB_LOOK_RIGHT) - !!(cmd.ucmd.actions & SB_LOOK_LEFT))
	{
		ViewAngles.Yaw += getTicrateAngle(YAW_LOOKINGSPEED * looking);
		ViewAngles.Roll += getTicrateAngle(YAW_ROTATESPEED * looking);
	}
}


//---------------------------------------------------------------------------
//
// View tilting effects, mostly for Exhumed to enhance its gameplay feel.
//
//---------------------------------------------------------------------------

void DCorePlayer::doRollInput(const bool bUnderwater)
{
	// Allow viewtilting if we're not in a VR mode.
	if (!vr_mode)
	{
		// Scale/attenuate tilting based on player actions.
		const auto nMaxVel = GetMaxInputVel();
		const auto rollAmp = cl_viewtiltscale / (1 + bUnderwater);
		const auto runScale = 1. / (1 + !(cmd.ucmd.actions & SB_RUN));
		const auto strafeScale = 1 + !!cmd.ucmd.vel.Y;

		if (cl_viewtilting == 1)
		{
			// Console-like yaw rolling. Adjustment == ~(90/32) for keyboard turning. Clamp is 1.5x this value.
			const auto rollAdj = cmd.ucmd.ang.Yaw * ROLL_TILTAVELSCALE * rollAmp;
			const auto rollMax = ROLL_TILTAVELMAX * cl_viewtiltscale;
			scaleAngleToZero(actor->spr.Angles.Roll, ROLL_TILTRETURN);
			actor->spr.Angles.Roll = clamp(actor->spr.Angles.Roll + rollAdj, -rollMax, rollMax);
		}
		else if (cl_viewtilting == 2)
		{
			// Quake-like strafe rolling. Adjustment == (90/48) for running keyboard strafe.
			const auto rollAdj = RollVel * strafeScale * rollAmp;
			const auto rollMax = nMaxVel * runScale * cl_viewtiltscale;
			actor->spr.Angles.Roll = DAngle::fromDeg(clamp(rollAdj, -rollMax, rollMax) * (1.875 / nMaxVel));
		}
		else if (cl_viewtilting == 3)
		{
			// Movement rolling from player's velocity. Adjustment == (90/48) for running keyboard strafe.
			const auto rollAdj = GetInputVelocity().Rotated(-actor->spr.Angles.Yaw).Y * strafeScale * rollAmp;
			const auto rollMax = nMaxVel * runScale * cl_viewtiltscale;
			actor->spr.Angles.Roll = DAngle::fromDeg(clamp(rollAdj, -rollMax, rollMax) * (1.875 / nMaxVel));
		}
		else
		{
			// Always reset roll if we're not tilting at all.
			actor->spr.Angles.Roll = nullAngle;
		}
	}
	else
	{
		// Add player's device input.
		actor->spr.Angles.Roll += cmd.ucmd.ang.Roll * gameInput.SyncInput();
	}
}


//---------------------------------------------------------------------------
//
// Scales a referenced angle's value towards zero by the given scale.
//
//---------------------------------------------------------------------------

bool scaleAngleToZero(DAngle& angle, const double scale, const double push)
{
	const auto sgn = angle.Sgn();
	if (!sgn || sgn != (angle -= getScaledAngle(angle, scale, getTicrateAngle(push == DBL_MAX ? SCALETOZEROPUSH : push) * sgn)).Sgn())
	{
		angle = nullAngle;
		return true;
	}
	return false;
}


//---------------------------------------------------------------------------
//
// Stat for console player's position/angles.
//
//---------------------------------------------------------------------------

ADD_STAT(coord)
{
	FString out;
	const auto p = PlayerArray[myconnectindex];
	if (const auto pActor = p->GetActor())
	{
		out.AppendFormat("X: %.4f  ", pActor->spr.pos.X);
		out.AppendFormat("Y: %.4f  ", pActor->spr.pos.Y);
		out.AppendFormat("Z: %.4f\n", pActor->spr.pos.Z);
		out.AppendFormat("Yaw: %.4f  ", pActor->spr.Angles.Yaw.Degrees());
		out.AppendFormat("Pitch: %.4f  ", pActor->spr.Angles.Pitch.Degrees());
		out.AppendFormat("Roll: %.4f\n", pActor->spr.Angles.Roll.Degrees());
		out.AppendFormat("View Yaw: %.4f  ", p->ViewAngles.Yaw.Degrees());
		out.AppendFormat("View Pitch: %.4f  ", p->ViewAngles.Pitch.Degrees());
		out.AppendFormat("View Roll: %.4f\n", p->ViewAngles.Roll.Degrees());
	}
	return out;
}


//---------------------------------------------------------------------------
//
// CCMD to warp console player to the given coordinates.
//
//---------------------------------------------------------------------------

CCMD(warptocoords)
{
	if (netgame)
	{
		Printf("warptocoords cannot be used in multiplayer.\n");
		return;
	}
	if (argv.argc() < 4)
	{
		Printf("warptocoords [x] [y] [z] [yaw] (optional) [pitch] (optional): warps the player to the specified coordinates\n");
		return;
	}
	if (gamestate != GS_LEVEL)
	{
		Printf("warptocoords: must be in a level\n");
		return;
	}

	if (const auto pActor = PlayerArray[myconnectindex]->GetActor())
	{
		pActor->spr.pos = DVector3(atof(argv[1]), atof(argv[2]), atof(argv[3]));
		if (argv.argc() > 4) pActor->spr.Angles.Yaw = DAngle::fromDeg(atof(argv[4]));
		if (argv.argc() > 5) pActor->spr.Angles.Pitch = DAngle::fromDeg(atof(argv[5]));
		pActor->backuploc();
	}
}


//---------------------------------------------------------------------------
//
// Records where the console player is standing, and how the ray tracer is
// configured, to <progdir>rtx/state.json a few times a second. The annotation
// tool reads it when a frame is captured, so a marked-up screenshot carries
// the exact spot it was taken from and warptocoords can put the player back
// there afterwards.
//
//---------------------------------------------------------------------------

// Whether it rains on this floor: the level has rain, and the sector's ceiling
// is the sky. A level has rain when drips fall from its sky (E4L1 is full of
// them); a drip under a roof is a leak, and a level with only those is dry.
bool RTXSectorRainedOn(int sectnum)
{
	if (!validSectorIndex(sectnum) || !(sector[sectnum].ceilingstat & CSTAT_SECTOR_SKY)) return false;
	// Looked at again every second, not once per level: the first floors are
	// captured before the level's actors have spawned.
	static uint64_t checked = 0;
	static bool rains = false;
	const uint64_t now = I_msTime();
	if (now - checked > 1000)
	{
		checked = now;
		static const FName drip("DukeWaterDrip");
		int n = 0;
		for (auto& sect : sector)
		{
			if (!(sect.ceilingstat & CSTAT_SECTOR_SKY)) continue;
			TSectIterator<DCoreActor> it(&sect);
			while (auto act = it.Next())
				if (act->GetClass()->TypeName == drip) n++;
		}
		rains = n >= 4;
	}
	return rains;
}

// The ray tracer keys per-surface edits by map, since Build indices only
// mean anything within one.
const char* RTXCurrentMapLabel()
{
	if (!currentLevel) return "";
	// A user map's label is the same "User Map" for every one of them, so
	// per-level settings and surface edits of one landed on all the others.
	// Its own name (the map file, without folders or extension) tells them apart.
	if (currentLevel->flags & MI_USERMAP)
	{
		static FString name;
		FString f = currentLevel->fileName;
		f.Substitute("\\", "/");
		const ptrdiff_t slash = f.LastIndexOf('/');
		if (slash >= 0) f = f.Mid(slash + 1);
		const ptrdiff_t dot = f.LastIndexOf('.');
		if (dot > 0) f.Truncate(dot);
		name = f.MakeUpper();
		return name.GetChars();
	}
	return currentLevel->LabelName();
}

CVAR(Bool, rtx_statefile, true, CVAR_ARCHIVE)

// Console commands dropped into <progdir>rtx/command.txt by the tools are run
// on the next tic and the file is removed. Reproducing a reported problem
// means driving the running session - taking a snapshot, changing a setting -
// and every other route to that steals the window focus from whoever is
// playing.
CVAR(Bool, rtx_cmdfile, true, CVAR_ARCHIVE)

static void RunRTXCommandFile()
{
	if (!rtx_cmdfile) return;

	FString path = progdir + "rtx/command.txt";
	FILE* f = fopen(path.GetChars(), "rb");
	if (!f) return;

	FString text;
	char buf[512];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf) - 1, f)) > 0)
	{
		buf[n] = 0;
		text += buf;
	}
	fclose(f);
	// Removed before running: a command that changes level must not be able to
	// find its own request still sitting there and repeat forever.
	remove(path.GetChars());

	TArray<FString> lines;
	text.Split(lines, "\n");
	for (auto& line : lines)
	{
		line.StripLeftRight();
		if (line.IsEmpty() || line[0] == '#') continue;
		Printf("rtx cmd: %s\n", line.GetChars());
		AddCommandString(line.GetChars());
	}
}

static const char* const RTStateCVars[] = {
	"d3d12_rt_mode", "d3d12_rt_bounces", "d3d12_rt_light_samples", "d3d12_rt_sky_samples",
	"d3d12_rt_clamp", "d3d12_rt_exposure", "d3d12_rt_ambient", "d3d12_rt_emissive",
	"d3d12_rt_sprite_emissive", "d3d12_rt_muzzle_radius", "d3d12_rt_auto_emissive",
	"d3d12_rt_hdri_scale", "d3d12_rt_sky", "d3d12_rt_skyseal", "d3d12_rt_accum",
	"d3d12_rt_dlss", "d3d12_rt_editor",
};

void RTXWriteStateFile()
{
	static uint64_t lastwrite = 0;
	const uint64_t now = I_msTime();
	if (now - lastwrite < 250) return;
	lastwrite = now;

	RunRTXCommandFile();

	if (!rtx_statefile || gamestate != GS_LEVEL) return;

	const auto p = PlayerArray[myconnectindex];
	if (!p) return;
	const auto pActor = p->GetActor();
	if (!pActor) return;

	const DVector3 pos = pActor->spr.pos;
	const double yaw = pActor->spr.Angles.Yaw.Degrees();
	const double pitch = pActor->spr.Angles.Pitch.Degrees();

	FString out;
	out += "{\n";
	out.AppendFormat("  \"map\": \"%s\",\n", currentLevel ? currentLevel->LabelName() : "");
	out.AppendFormat("  \"title\": \"%s\",\n", currentLevel ? currentLevel->DisplayName() : "");
	out.AppendFormat("  \"pos\": [%.4f, %.4f, %.4f],\n", pos.X, pos.Y, pos.Z);
	out.AppendFormat("  \"yaw\": %.4f,\n", yaw);
	out.AppendFormat("  \"pitch\": %.4f,\n", pitch);
	out.AppendFormat("  \"view_yaw\": %.4f,\n", p->ViewAngles.Yaw.Degrees());
	out.AppendFormat("  \"view_pitch\": %.4f,\n", p->ViewAngles.Pitch.Degrees());
	out.AppendFormat("  \"sector\": %d,\n", pActor->sectno());
	// Whether the playsim is advancing, and how far it has got. A frozen
	// frame and a running one look alike under path tracing noise, so the
	// editor is told outright rather than left to infer it.
	{
		extern bool RTXPlaysimIsFrozen();
		extern int gametic;
		extern int RTXPlaysimTicCount();
		out.AppendFormat("  \"gametic\": %d,\n", gametic);
		out.AppendFormat("  \"simtic\": %d,\n", RTXPlaysimTicCount());
		out.AppendFormat("  \"frozen\": %s,\n", RTXPlaysimIsFrozen() ? "true" : "false");
	}
	out.AppendFormat("  \"warp\": \"rtx_warpto %.4f %.4f %.4f %.4f %.4f %d\",\n",
		pos.X, pos.Y, pos.Z, yaw, pitch, pActor->sectno());
	// What the in-game editor has selected, and what the renderer is doing with
	// it. Published so a surface being looked at can be named exactly rather
	// than described - "the wall on the left" is not a name, and hundreds of
	// polygons share any given texture.
	{
		extern FString RTXSelectionJson();
		extern FString RTXSceneJson();
		FString sel = RTXSelectionJson();
		if (sel.IsNotEmpty()) out.AppendFormat("  \"selection\": %s,\n", sel.GetChars());
		FString scene = RTXSceneJson();
		if (scene.IsNotEmpty()) out.AppendFormat("  \"scene\": %s,\n", scene.GetChars());
	}
	out += "  \"cvars\": {\n";
	for (size_t i = 0; i < countof(RTStateCVars); i++)
	{
		FBaseCVar* cv = FindCVar(RTStateCVars[i], nullptr);
		out.AppendFormat("    \"%s\": \"%s\"%s\n", RTStateCVars[i],
			cv ? cv->GetHumanString() : "", i + 1 < countof(RTStateCVars) ? "," : "");
	}
	out += "  }\n}\n";

	// Written whole to a temporary first: the reader must never catch a
	// half-written file.
	FString dir = progdir + "rtx";
	CreatePath(dir.GetChars());
	FString tmp = progdir + "rtx/state.tmp";
	FString path = progdir + "rtx/state.json";
	FILE* f = fopen(tmp.GetChars(), "wb");
	if (!f) return;
	fwrite(out.GetChars(), 1, out.Len(), f);
	fclose(f);
	remove(path.GetChars());
	rename(tmp.GetChars(), path.GetChars());
}


//---------------------------------------------------------------------------
//
// Puts the player back on a position recorded in rtx/state.json.
//
// warptocoords assigns spr.pos directly and leaves the actor linked to the
// sector it started in, so the player arrives at the right coordinates in the
// wrong sector - the view is drawn from somewhere else entirely and the actor
// is left hanging in the air until something re-links it. SetActor moves it
// and updates the sector, which is what reproducing a position needs.
//
//---------------------------------------------------------------------------

CCMD(rtx_warpto)
{
	if (argv.argc() < 4)
	{
		Printf("rtx_warpto <x> <y> <z> [yaw] [pitch] [sector]: return to a position from rtx/state.json\n");
		return;
	}
	if (gamestate != GS_LEVEL)
	{
		Printf("rtx_warpto: must be in a level\n");
		return;
	}
	const auto p = PlayerArray[myconnectindex];
	const auto pActor = p ? p->GetActor() : nullptr;
	if (!pActor)
	{
		Printf("rtx_warpto: no player actor\n");
		return;
	}

	const DVector3 dest(atof(argv[1]), atof(argv[2]), atof(argv[3]));

	// Build stacks sectors at the same x/y, so the destination is ambiguous
	// until the sector is known. SetActor resolves it with a 2D search from
	// wherever the player currently stands: arriving from a start point 600
	// units higher, that picks a sector on the wrong level and the player is
	// clamped to its floor - left standing in mid-air. Link the recorded
	// sector first, then move within it, and let updatesectorz confirm.
	// Already there: moving anyway re-resolves the sector and can land the
	// player in a different one than the recording, which is the whole thing
	// this is meant to reproduce.
	if ((pActor->spr.pos - dest).Length() > 4.0)
	{
		if (argv.argc() > 6)
		{
			const int sectnum = atoi(argv[6]);
			if (sectnum >= 0 && sectnum < (int)sector.Size())
				ChangeActorSect(pActor, &sector[sectnum]);
		}
		SetActorZ(pActor, dest);
		// Same reason rtx_place has to do this: the game keeps its own idea of
		// which sector the player is in, and moving the actor does not update
		// it. Left stale, the next tic clips against the old sector and drags
		// the player into it - here that meant arriving 616 units above the
		// street, standing on the floor of a sector stacked over it. This is
		// the second placement path; only the other one had been fixed.
		p->SyncSectorAfterTeleport(pActor->sector());
	}
	if (argv.argc() > 4) pActor->spr.Angles.Yaw = DAngle::fromDeg(atof(argv[4]));
	if (argv.argc() > 5) pActor->spr.Angles.Pitch = DAngle::fromDeg(atof(argv[5]));
	// The view angles are an offset from the actor's, so stale ones aim the
	// camera somewhere other than the recorded direction.
	p->ViewAngles.Yaw = nullAngle;
	p->ViewAngles.Pitch = nullAngle;
	p->ViewAngles.Roll = nullAngle;
	pActor->backuploc();
	Printf("rtx_warpto: %.2f %.2f %.2f yaw %.2f pitch %.2f sector %d\n",
		pActor->spr.pos.X, pActor->spr.pos.Y, pActor->spr.pos.Z,
		pActor->spr.Angles.Yaw.Degrees(), pActor->spr.Angles.Pitch.Degrees(),
		pActor->sectno());
}

// Reports where the player actually ended up, for verifying a reproduction.
CCMD(rtx_where)
{
	const auto p = PlayerArray[myconnectindex];
	const auto pActor = p ? p->GetActor() : nullptr;
	if (!pActor || gamestate != GS_LEVEL)
	{
		Printf("rtx_where: not in a level\n");
		return;
	}
	Printf("rtx_where: %.4f %.4f %.4f yaw %.4f pitch %.4f sector %d\n",
		pActor->spr.pos.X, pActor->spr.pos.Y, pActor->spr.pos.Z,
		pActor->spr.Angles.Yaw.Degrees(), pActor->spr.Angles.Pitch.Degrees(),
		pActor->sectno());
}
