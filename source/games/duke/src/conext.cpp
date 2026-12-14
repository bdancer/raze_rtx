//-------------------------------------------------------------------------
/*
Copyright (C) 2026 - Raze RTX

This file is part of Raze. It is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.
*/
//-------------------------------------------------------------------------

// EDuke32 additions to the CON language. See conext.h. The behaviour follows
// EDuke32's own (source/duke3d/src/gameexec.cpp there), down to the
// parameter order of each command.

#include "ns.h"
#include "global.h"
#include "gamevar.h"
#include "conext.h"
#include "mapinfo.h"
#include "quotemgr.h"
#include "serializer.h"
#include "gameconfigfile.h"
#include "v_draw.h"
#include "v_font.h"
#include "v_2ddrawer.h"
#include "texinfo.h"
#include "gamefuncs.h"
#include "c_dispatch.h"
#include "gamestate.h"

BEGIN_DUKE_NS

GameVarValue ConGetStruct(int kind, int label, int index, DDukeActor* actor, int player);
void ConSetStruct(int kind, int label, int index, GameVarValue value, DDukeActor* actor, int player);

int conNextLevel = -1, conEndingVolume = -1, conStartVolume = -1, conLevelOverride = -1;
MapRecord* conNewGameMap = nullptr;

//---------------------------------------------------------------------------
//
// operands that are not plain variables
//
//---------------------------------------------------------------------------

struct ConPseudo
{
	int kind, a, b;
};
static TArray<ConPseudo> pseudos;

int ConPseudoVar(int kind, int a, int b)
{
	for (unsigned i = 0; i < pseudos.Size(); i++)
		if (pseudos[i].kind == kind && pseudos[i].a == a && pseudos[i].b == b) return CON_PSEUDO_BASE + i;
	pseudos.Push({ kind, a, b });
	return CON_PSEUDO_BASE + pseudos.Size() - 1;
}

static ConPseudo* FindPseudo(int id)
{
	const unsigned i = unsigned(id - CON_PSEUDO_BASE);
	return i < pseudos.Size() ? &pseudos[i] : nullptr;
}

struct ConArray
{
	FString name;
	TArray<int> data;
};
static TArray<ConArray> arrays;

GameVarValue ConGetPseudo(int id, DDukeActor* actor, int player)
{
	auto p = FindPseudo(id);
	if (!p) return GameVarValue(intptr_t(0));
	switch (p->kind)
	{
	case CONP_CONST:
		return GameVarValue(p->a);
	case CONP_ARRAY:
	{
		auto& arr = arrays[p->a].data;
		const int i = GetGameVarID(p->b, actor, player).safeValue();
		if (i < 0 || unsigned(i) >= arr.Size())
		{
			Printf(TEXTCOLOR_RED "CON: %s[%d] is out of bounds (size %d)\n", arrays[p->a].name.GetChars(), i, arr.Size());
			return GameVarValue(intptr_t(0));
		}
		return GameVarValue(arr[i]);
	}
	default:
		return ConGetStruct(p->kind, p->a, p->b, actor, player);
	}
}

void ConSetPseudo(int id, GameVarValue value, DDukeActor* actor, int player)
{
	auto p = FindPseudo(id);
	if (!p) return;
	switch (p->kind)
	{
	case CONP_CONST:
		break;
	case CONP_ARRAY:
	{
		auto& arr = arrays[p->a].data;
		const int i = GetGameVarID(p->b, actor, player).safeValue();
		if (i < 0 || unsigned(i) >= arr.Size())
		{
			Printf(TEXTCOLOR_RED "CON: %s[%d] is out of bounds (size %d)\n", arrays[p->a].name.GetChars(), i, arr.Size());
			return;
		}
		arr[i] = value.safeValue();
		break;
	}
	default:
		ConSetStruct(p->kind, p->a, p->b, value, actor, player);
		break;
	}
}

unsigned ConVarFlags(int id)
{
	if (!ConIsPseudo(id)) return id >= 0 && id < iGameVarCount ? aGameVars[id].dwFlags : 0;
	auto p = FindPseudo(id);
	return p && p->kind == CONP_CONST ? GAMEVAR_FLAG_READONLY : 0;
}

//---------------------------------------------------------------------------
//
// arrays
//
//---------------------------------------------------------------------------

int ConFindArray(const char* name)
{
	for (unsigned i = 0; i < arrays.Size(); i++)
		if (!arrays[i].name.Compare(name)) return i;
	return -1;
}

int ConAddArray(const char* name, int size)
{
	int i = ConFindArray(name);
	if (i < 0)
	{
		i = arrays.Reserve(1);
		arrays[i].name = name;
	}
	ConResizeArray(i, size);
	return i;
}

int ConArraySize(int arr)
{
	return unsigned(arr) < arrays.Size() ? (int)arrays[arr].data.Size() : 0;
}

void ConResizeArray(int arr, int size)
{
	if (unsigned(arr) >= arrays.Size()) return;
	auto& d = arrays[arr].data;
	const unsigned old = d.Size();
	d.Resize(max(size, 0));
	for (unsigned i = old; i < d.Size(); i++) d[i] = 0;
}

//---------------------------------------------------------------------------
//
// quotes
//
//---------------------------------------------------------------------------

static TArray<FString> xstrings;

int ConAddXString(const char* text)
{
	return xstrings.Push(text);
}

const char* ConXString(int index)
{
	return unsigned(index) < xstrings.Size() ? xstrings[index].GetChars() : "";
}

// EDuke32's qsprintf: %d and %ld take a value, %s the text of the quote whose
// number the value is, %% a percent sign.
void ConQSPrintf(int dest, int src, const int* args, int count)
{
	if (unsigned(dest) >= MAXQUOTES || unsigned(src) >= MAXQUOTES) return;
	const FString in = quoteMgr.GetQuote(src);
	FString out;
	int arg = 0;
	for (unsigned i = 0; i < in.Len(); i++)
	{
		const char c = in[i];
		if (c != '%' || i + 1 >= in.Len())
		{
			out += c;
			continue;
		}
		char f = in[++i];
		if (f == 'l' && i + 1 < in.Len() && in[i + 1] == 'd') f = in[++i];
		switch (f)
		{
		case 'd':
			if (arg < count) out.AppendFormat("%d", args[arg++]);
			break;
		case 's':
			if (arg < count && unsigned(args[arg]) < MAXQUOTES) out += quoteMgr.GetQuote(args[arg]);
			arg++;
			break;
		case '%':
			out += '%';
			break;
		default:
			out += '%';
			out += f;
			break;
		}
	}
	quoteMgr.InitializeQuote(dest, out.GetChars());
}

//---------------------------------------------------------------------------
//
// values kept between sessions (readgamevar / savegamevar)
//
//---------------------------------------------------------------------------

// Per mod: keyed by its first episode's name, which is the mod's own.
static FString UserVarSection()
{
	auto vol = FindVolume(0);
	FString s = "ConGamevars.";	// + the name, without the "$" of a localizable one
	FString name = vol ? vol->name : FString("default");
	name.StripChars("$");
	s += name;
	return s;
}

int ConReadUserVar(const char* name)
{
	if (!GameConfig || !GameConfig->SetSection(UserVarSection().GetChars())) return 0;
	const char* v = GameConfig->GetValueForKey(name);
	return v ? (int)strtol(v, nullptr, 10) : 0;
}

void ConSaveUserVar(const char* name, int value)
{
	if (!GameConfig) return;
	GameConfig->SetSection(UserVarSection().GetChars(), true);
	FString v;
	v.Format("%d", value);
	GameConfig->SetValueForKey(name, v);
}

//---------------------------------------------------------------------------
//
// drawing, in EDuke32's 320x200 screen space
//
//---------------------------------------------------------------------------

enum
{
	TEXT_XRIGHT = 1, TEXT_XCENTER = 2, TEXT_YBOTTOM = 4, TEXT_YCENTER = 8,
	TEXT_UPPERCASE = 0x2000, TEXT_BIGALPHANUM = 0x100000,
	RS_FULL16 = 2048,
};

// The font for a text's base tile: the small (STARTALPHANUM), big
// (BIGALPHANUM) or mini (MINIFONT) font of Duke.
static FFont* FontForTile(int tile, int flags)
{
	if (flags & TEXT_BIGALPHANUM) return BigFont;
	if (tile == 2940) return BigFont;
	if (tile == 3072) return SmallFont2;
	return SmallFont;
}

// "^10" switches the palette for the text after it, as in EDuke32's quotes.
struct TextRun { FString text; int pal; };
static TArray<TextRun> SplitPaletteCodes(const char* text, int pal, bool upper)
{
	TArray<TextRun> runs;
	runs.Push({ "", pal });
	for (const char* c = text; *c; c++)
	{
		if (*c == '^' && isdigit((uint8_t)c[1]))
		{
			int p = 0;
			while (isdigit((uint8_t)c[1])) p = p * 10 + (*++c - '0');
			runs.Push({ "", p });
			continue;
		}
		runs.Last().text += upper ? (char)toupper((uint8_t)*c) : *c;
	}
	return runs;
}

static void DrawTextRuns(FFont* font, double x, double y, double scale, const char* text, int shade, int pal, int flags)
{
	auto runs = SplitPaletteCodes(text, pal, !!(flags & TEXT_UPPERCASE));
	double width = 0;
	for (auto& r : runs) width += font->StringWidth(r.text.GetChars()) * scale;
	const double height = font->GetHeight() * scale;
	if (flags & TEXT_XRIGHT) x -= width;
	else if (flags & TEXT_XCENTER) x -= width * 0.5;
	if (flags & TEXT_YBOTTOM) y -= height;
	else if (flags & TEXT_YCENTER) y -= height * 0.5;
	for (auto& r : runs)
	{
		if (r.text.IsEmpty()) continue;
		DrawText(twod, font, CR_NATIVEPAL, x, y, r.text.GetChars(), DTA_FullscreenScale, FSMode_Fit320x200,
			DTA_ScaleX, scale, DTA_ScaleY, scale, DTA_TranslationIndex, TRANSLATION(Translation_Remap, r.pal),
			DTA_Color, shadeToLight(shade), TAG_DONE);
		x += font->StringWidth(r.text.GetChars()) * scale;
	}
}

void ConRotateSprite(int x, int y, int z, int ang, int tile, int shade, int pal, int orientation)
{
	const double fx = (orientation & RS_FULL16) ? x / 65536. : x, fy = (orientation & RS_FULL16) ? y / 65536. : y;
	auto tex = TexMan.GetGameTexture(tileGetTextureID(tile), true);
	if (!tex) return;
	const double alpha = (orientation & 1) ? ((orientation & 32) ? 0.33 : 0.66) : 1.;
	DrawTexture(twod, tex, fx, fy,
		DTA_FullscreenScale, FSMode_Fit320x200,
		DTA_ScaleX, z / 65536., DTA_ScaleY, z / 65536.,
		DTA_Color, shadeToLight(shade),
		DTA_TranslationIndex, TRANSLATION(Translation_Remap, pal),
		DTA_TopLeft, !!(orientation & 16),
		DTA_CenterOffsetRel, (orientation & 16) ? 0 : 2,
		DTA_FlipOffsets, !(orientation & 16),
		DTA_Rotate, ang * (-360. / 2048.),
		DTA_Alpha, alpha,
		TAG_DONE);
}

void ConScreenText(int tile, int x, int y, int z, int quote, int shade, int pal, int orientation, int xspace, int yline, int xbetween, int flags)
{
	if (unsigned(quote) >= MAXQUOTES) return;
	const double fx = (orientation & RS_FULL16) ? x / 65536. : x, fy = (orientation & RS_FULL16) ? y / 65536. : y;
	DrawTextRuns(FontForTile(tile, flags), fx, fy, z / 65536., quoteMgr.GetQuote(quote), shade, pal, flags);
}

// EDuke32's gametext: x is doubled for the old 160-wide convention, which its
// callers already account for; orientation 16 is the left edge.
void ConGameText(int tile, int x, int y, int quote, int shade, int pal, int orientation)
{
	if (unsigned(quote) >= MAXQUOTES) return;
	DrawTextRuns(FontForTile(tile, 0), x * 0.5, y, 1., quoteMgr.GetQuote(quote), shade, pal, (orientation & 16) ? 0 : TEXT_XCENTER);
}

//---------------------------------------------------------------------------
//
// menus: Raze's menus under EDuke32's numbers, for EVENT_CHANGEMENU and
// EVENT_DISPLAYMENUREST
//
//---------------------------------------------------------------------------

static int EDukeMenuId(FName menu)
{
	static const struct { const char* name; int id; } ids[] = {
		{ "MainMenu", 0 }, { "IngameMenu", 50 }, { "EpisodeMenu", 100 }, { "UsermapMenu", 101 },
		{ "SkillMenu", 110 }, { "OptionsMenu", 202 }, { "LoadGameMenu", 300 }, { "SaveGameMenu", 350 },
		{ "HelpMenu", 401 }, { "QuitMenu", 500 }, { "CreditsMenu", 990 },
	};
	for (auto& e : ids) if (menu == FName(e.name)) return e.id;
	return -1;
}

bool GameInterface::MenuChanging(FName menu)
{
	const int id = EDukeMenuId(menu);
	if (id < 0 || !IsGameEvent(EVENT_CHANGEMENU)) return true;
	// EDuke32: a negative number back keeps the current menu (Duke Hard toggles
	// its randomizer this way instead of opening the skill menu).
	return OnEventWithReturn(EVENT_CHANGEMENU, screenpeek, getPlayer(screenpeek)->GetActor(), id) >= 0;
}

void GameInterface::MenuDrawn(FName menu, bool active)
{
	const int id = EDukeMenuId(menu);
	if (id >= 0) OnEventWithReturn(active ? EVENT_DISPLAYMENUREST : EVENT_DISPLAYINACTIVEMENUREST, screenpeek, getPlayer(screenpeek)->GetActor(), id);
}

//---------------------------------------------------------------------------
//
//
//
//---------------------------------------------------------------------------

void ConClearExtensions()
{
	pseudos.Clear();
	arrays.Clear();
	xstrings.Clear();
	conNextLevel = conEndingVolume = conStartVolume = -1;
}

void ConSerializeExtensions(FSerializer& arc)
{
	if (arc.BeginObject("conarrays"))
	{
		for (auto& a : arrays)
		{
			if (arc.BeginArray(a.name.GetChars()))
			{
				int size = a.data.Size();
				if (arc.isReading()) size = arc.ArraySize();
				a.data.Resize(size);
				for (auto& v : a.data) arc(nullptr, v);
				arc.EndArray();
			}
		}
		arc("nextlevel", conNextLevel)
			("endingvolume", conEndingVolume);
		arc.EndObject();
	}
}

// exitlevel: ends the level the way the nuke button does, scripts and all
// (for testing what a mod does at the end of a level).
int setnextmap(bool checksecretexit);
CCMD(exitlevel)
{
	if (gamestate == GS_LEVEL) setnextmap(false);
}

END_DUKE_NS
