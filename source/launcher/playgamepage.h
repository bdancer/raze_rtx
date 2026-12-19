#pragma once

#include <zwidget/core/widget.h>
#include <memory>
#include <vector>
#include "launchermods.h"

class LauncherWindow;
class LauncherList;
class LauncherChip;
class LauncherNotes;
class LauncherClear;
class TextLabel;
class LineEdit;
class CheckboxLabel;
class PushButton;
class Timer;
struct WadStuff;

// One list: the games, the add-ons found beside them, mods and maps. A search box
// over it, favourites pinned at the top.
class PlayGamePage : public Widget
{
public:
	PlayGamePage(LauncherWindow* launcher, WadStuff* wads, int numwads, int defaultiwad);
	void UpdateLanguage();

	std::string GetExtraArgs() { return {}; }
	int GetSelectedGame();		// the game to start: the one picked, or the Duke 3D a mod or map plays on
	void SaveChoice();			// into launcherChoice and the launcher_* cvars
	void RefreshMods();			// rescan the mod folders

private:
	enum Kind { Game, Addon, Mod, Map, Kinds };
	struct Entry
	{
		Kind kind;
		int game = -1;			// index in the game list, for Game and Addon
		int mod = -1;			// index in Mods, for Mod and Map
		FString key, name, author, where;
		TArray<FString> copies;
		FString bad;
	};

	void OnGeometryChanged() override;
	void OnSetFocus() override;
	void BuildEntries();
	void Fill(bool keepScroll = false);
	void Selected(int id);
	void ToggleStar(int id);
	void UpdateFooter();
	void UpdateHRP();
	void UpdateDLSS();
	int PlayedGame();			// the game index that would start, or -1
	bool IsFavourite(const Entry& e) const;

	LauncherWindow* Launcher = nullptr;
	WadStuff* Wads = nullptr;
	int NumWads = 0;

	LineEdit* Search = nullptr;
	LauncherClear* ClearSearch = nullptr;
	std::vector<LauncherChip*> Chips;
	LauncherList* List = nullptr;
	LauncherNotes* Notes = nullptr;
	TextLabel* BaseLabel = nullptr;
	PushButton* BaseButton = nullptr;
	CheckboxLabel* HRPCheckbox = nullptr;
	TextLabel* HRPStatus = nullptr;
	bool HRPBlocked = false;	// the picked mod is not made for the pack
	PushButton* HRPButton = nullptr;
	Timer* HRPTimer = nullptr;
	CheckboxLabel* HudModelsCheckbox = nullptr;
	TextLabel* DLSSLabel = nullptr;		// this row is there when NVIDIA's library was missing at the start
	TextLabel* DLSSStatus = nullptr;
	PushButton* DLSSButton = nullptr;
	Timer* DLSSTimer = nullptr;

	TArray<LauncherMod> Mods;
	std::vector<Entry> Entries;
	std::vector<int> Bases;		// games a mod or map can play on: Duke 3D itself, not its add-ons
	int Base = 0;
	int Chip = 0;				// 0 all, 1 favourites, 2.. a kind, last: duplicates
	int Pick = -1;				// the selected entry
	std::string LastQuery;
	TArray<FString> Favourites;
	LauncherDownload Download, DLSSDownload;
};
