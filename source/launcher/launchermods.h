#pragma once

#include <atomic>
#include <string>
#include <thread>
#include <vector>
#include "tarray.h"
#include "zstring.h"

// Mods and maps the launcher offers, found under the folders listed in
// launcher_modpaths, plus the Duke 3D High Resolution Pack.

struct LauncherMod
{
	FString name;			// title, from the readme or the .bat that starts it
	FString author;			// may be empty
	TArray<FString> files;	// -file, in load order
	FString con;			// -con, or empty
	FString map;			// -map (a user map), or empty
	TArray<FString> copies;	// folders holding the same files, the one played first; empty if there is one
	FString bad;			// why Raze cannot run it, or empty
	bool dupe = false;
	bool noHRP = false;		// its readme says it is not made for the High Resolution Pack

	FString Key() const;	// stays the same between runs: favourites and the last pick
};

// What the launcher picked; applied by SetupGame only when the launcher was shown.
struct LauncherChoice
{
	bool shown = false;
	bool hrp = false;
	LauncherMod mod;
};
extern LauncherChoice launcherChoice;
extern TArray<FString> launcherKnownGames;	// files the game list already offers, never listed as mods
extern TArray<int> launcherGameFlags;		// GAMEFLAG_* of each game in the list, same order

// Mods, maps and the High Resolution Pack are Duke 3D's (and its add-ons'), not
// Nam's, WW2GI's, Blood's or Redneck Rampage's.
bool LauncherIsDuke(int gameflags);

// A GRP with its CON beside it that the game list does not know (BDP The Gate,
// Duke Trek, REDRUM...) becomes a game of its own, on top of Duke 3D.
struct GrpEntry;
void LauncherAddCustomGames(TArray<GrpEntry>& groups);
bool LauncherIsAddonGame(const FString& file);				// one LauncherAddCustomGames added
TArray<FString> LauncherGameCopies(const FString& file);	// folders with the same GRP, its own first; empty if one

TArray<FString> LauncherModPaths();
void LauncherSetModPaths(const TArray<FString>& paths);
TArray<LauncherMod> LauncherScanMods();

FString LauncherFindHRP();		// empty if not installed

// What a download button fetches. With a sha256 only that exact file is kept.
struct LauncherFile { const char* url; const char* sha256; FString target; };
LauncherFile LauncherHRPFile();
// NVIDIA's Ray Reconstruction library, from NVIDIA's own repository.
LauncherFile LauncherDLSSFile();
bool LauncherNeedsDLSS();		// raze_rtx_dlss.dll is there and NVIDIA's library is not

class LauncherDownload
{
public:
	~LauncherDownload();
	void Start(const LauncherFile& what);
	bool Running() const { return running; }
	std::atomic<long long> done{ 0 }, total{ 0 };
	std::string error;			// set when it failed
	std::atomic<bool> finished{ false };

private:
	std::thread thread;
	LauncherFile file{};
	std::atomic<bool> running{ false }, cancel{ false };
	void Run();
};
