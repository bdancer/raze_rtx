#pragma once

// EDuke32 additions to the CON language that Raze's EDuke 1.x-level compiler
// lacked: arrays, array elements and struct members as operands, loops, quote
// formatting, 2D drawing in display and menu events, values kept between
// sessions. Enough for the mods of that era that need only these (Duke Hard);
// the rest of EDuke32's scripting is not here.

#include "zstring.h"

class FSerializer;
struct MapRecord;

BEGIN_DUKE_NS

class DDukeActor;
class GameVarValue;

// An operand that is not a plain game variable gets an id from here up: a
// constant, an array element or a struct member. GetGameVarID/SetGameVarID
// resolve them, so every command that takes a variable takes these too.
enum { CON_PSEUDO_BASE = 0x10000000 };

enum EConPseudo
{
	CONP_CONST,		// a: the value
	CONP_ARRAY,		// a: array, b: index variable
	CONP_USERDEF,	// a: userdef label id
	CONP_PLAYER,	// a: player label id, b: index variable (THISACTOR: this player)
	CONP_ACTOR,		// a: actor label id, b: index variable (THISACTOR: this actor)
};

inline bool ConIsPseudo(int id) { return id >= CON_PSEUDO_BASE; }
int ConPseudoVar(int kind, int a, int b = 0);
GameVarValue ConGetPseudo(int id, DDukeActor* actor, int player);
void ConSetPseudo(int id, GameVarValue value, DDukeActor* actor, int player);
unsigned ConVarFlags(int id);		// the flags a real variable has; constants are read-only

// Global arrays (gamearray).
int ConFindArray(const char* name);
int ConAddArray(const char* name, int size);
int ConArraySize(int arr);
void ConResizeArray(int arr, int size);

// Text kept by the compiler for redefinequote.
int ConAddXString(const char* text);
const char* ConXString(int index);

void ConClearExtensions();				// before compiling
void ConSerializeExtensions(FSerializer& arc);

void ConQSPrintf(int dest, int src, const int* args, int count);
int ConReadUserVar(const char* name);	// readgamevar / savegamevar
void ConSaveUserVar(const char* name, int value);

// 2D drawing for the display and menu events, in EDuke32's 320x200 space.
void ConRotateSprite(int x, int y, int z, int ang, int tile, int shade, int pal, int orientation);
void ConScreenText(int tile, int x, int y, int z, int quote, int shade, int pal, int orientation, int xspace, int yline, int xbetween, int flags);
void ConGameText(int tile, int x, int y, int quote, int shade, int pal, int orientation);

// What a script asked of the game flow through userdef: the level after this
// one, the episode whose ending plays, the episode a new game starts in. -1: none.
extern int conNextLevel, conEndingVolume, conStartVolume;
extern MapRecord* conNewGameMap;	// while EVENT_NEWGAME or EVENT_ENTERLEVEL runs: the map the game starts on or enters

// Events with a value in RETURN, as EDuke32 runs them: RETURN is set to `value`
// first and its final value is returned.
int OnEventWithReturn(int id, int player, DDukeActor* actor, int value);

// EVENT_GAME for every actor, as EDuke32 runs it once a tic after the world moved.
void RunEventGame();
extern int conLevelOverride;	// what LEVEL reads while a level is ending: the next one

END_DUKE_NS
