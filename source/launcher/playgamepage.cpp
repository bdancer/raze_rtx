#include "playgamepage.h"
#include "launcherwindow.h"
#include "launcherlist.h"
#include "i_interface.h"
#include "gstrings.h"
#include "c_cvars.h"
#include "gamecontrol.h"
#include "cmdlib.h"
#include <zwidget/core/timer.h>
#include <zwidget/core/palette.h>
#include <zwidget/widgets/textlabel/textlabel.h>
#include <zwidget/widgets/lineedit/lineedit.h>
#include <zwidget/widgets/checkboxlabel/checkboxlabel.h>
#include <zwidget/widgets/pushbutton/pushbutton.h>
#include <algorithm>
#include <iterator>

EXTERN_CVAR(Bool, launcher_hrp)
EXTERN_CVAR(Bool, hw_hudmodels)		// the engine's own setting, also in the display menu
EXTERN_CVAR(String, launcher_mod)		// the entry picked last
CVAR(String, launcher_favorites, "", CVAR_ARCHIVE | CVAR_GLOBALCONFIG)	// ';'-separated entry keys
CVAR(String, launcher_base, "", CVAR_ARCHIVE | CVAR_GLOBALCONFIG)		// the Duke 3D mods and maps play on

static const char* const kSections[] = { "Favourites", "Games", "Add-ons", "Mods", "Maps" };
static const char* const kTags[] = { "GAME", "ADD-ON", "MOD", "MAP" };
static const char* const kChips[] = { "All", "Favourites", "Games", "Add-ons", "Mods", "Maps", "Duplicates" };
enum { ChipAll, ChipFavourites, ChipFirstKind, ChipDuplicates = ChipFirstKind + 4 };

// The letters of q in order inside s; runs and word starts score more. Below 0: no match.
static double Fuzzy(const std::string& q, const std::string& s, std::vector<int>* hits)
{
	std::string want;
	for (char c : q) if (!isspace((unsigned char)c)) want += (char)tolower((unsigned char)c);
	if (want.empty()) return 0.0;
	size_t qi = 0;
	double score = 0.0;
	int run = 0, last = -2;
	for (size_t i = 0; i < s.size() && qi < want.size(); i++)
	{
		if ((char)tolower((unsigned char)s[i]) != want[qi]) continue;
		const bool start = i == 0 || strchr(" -:.(_[", s[i - 1]);
		run = (int)i == last + 1 ? run + 1 : 0;
		score += 1.0 + run * 2.0 + (start ? 3.0 : 0.0);
		if (hits) hits->push_back((int)i);
		last = (int)i;
		qi++;
	}
	if (qi < want.size()) return -1.0;
	// letters close together beat letters spread over a long name: "rdrm" is REDRUM, not Redneck Rampage
	const double spread = hits && !hits->empty() ? hits->back() - hits->front() + 1.0 - want.size() : 0.0;
	return score - spread * 0.5 - s.size() * 0.01;
}

static FString FolderName(const FString& file)
{
	if (file.IsEmpty()) return file;		// a game without a file of its own (Cryptic Passage)
	FString dir = ExtractFilePath(file.GetChars());
	while (dir.Len() && (dir.Back() == '/' || dir.Back() == '\\')) dir.Truncate(dir.Len() - 1);
	const ptrdiff_t slash = dir.LastIndexOfAny("/\\");
	return slash >= 0 ? dir.Mid(slash + 1) : dir;
}

PlayGamePage::PlayGamePage(LauncherWindow* launcher, WadStuff* wads, int numwads, int defaultiwad) : Widget(nullptr), Launcher(launcher), Wads(wads), NumWads(numwads)
{
	Search = new LineEdit(this);
	ClearSearch = new LauncherClear(this);		// after the box, so it is drawn and clicked on top
	ClearSearch->OnClick = [=]() { Search->SetText(""); Search->SetFocus(); Fill(); };
	for (int i = 0; i < (int)std::size(kChips); i++)
	{
		auto chip = new LauncherChip(this, kChips[i]);
		chip->OnClick = [=]() { Chip = i; for (int c = 0; c < (int)Chips.size(); c++) Chips[c]->SetOn(c == i); Fill(); };
		Chips.push_back(chip);
	}
	List = new LauncherList(this);
	Notes = new LauncherNotes(this);
	BaseLabel = new TextLabel(this);
	BaseButton = new PushButton(this);
	HRPCheckbox = new CheckboxLabel(this);
	HRPStatus = new TextLabel(this);
	HRPButton = new PushButton(this);
	HRPTimer = new Timer(this);
	HudModelsCheckbox = new CheckboxLabel(this);
	DLSSLabel = new TextLabel(this);
	DLSSStatus = new TextLabel(this);
	DLSSButton = new PushButton(this);
	DLSSTimer = new Timer(this);
	Chips[0]->SetOn(true);
	HRPStatus->SetTextColor(Palette::Muted());
	DLSSStatus->SetTextColor(Palette::Muted());
	const bool needsDLSS = LauncherNeedsDLSS();
	DLSSLabel->SetVisible(needsDLSS);
	DLSSStatus->SetVisible(needsDLSS);
	DLSSButton->SetVisible(needsDLSS);
	BaseLabel->SetTextColor(Palette::Muted());

	// Favourites and the base game from last time.
	FString favs = *launcher_favorites;
	for (auto& f : favs.Split(";", FString::TOK_SKIPEMPTY)) Favourites.Push(f);
	for (int i = 0; i < NumWads && i < (int)launcherGameFlags.Size(); i++)
	{
		const int flags = launcherGameFlags[i];
		if (LauncherIsDuke(flags) && !(flags & GAMEFLAG_ADDON) && !LauncherIsAddonGame(launcherKnownGames[i])) Bases.push_back(i);
	}
	for (size_t b = 0; b < Bases.size(); b++) if (!launcherKnownGames[Bases[b]].CompareNoCase(*launcher_base)) Base = (int)b;

	Mods = LauncherScanMods();
	BuildEntries();
	for (size_t i = 0; i < Entries.size(); i++) if (!Entries[i].key.Compare(*launcher_mod)) Pick = (int)i;
	if (Pick < 0) for (size_t i = 0; i < Entries.size(); i++) if (Entries[i].game == defaultiwad) Pick = (int)i;
	if (Pick < 0 && !Entries.empty()) Pick = 0;

	// Arrows and Enter in the search box work the list; typing in the list searches.
	Search->SetSelectAllOnFocusGain(false);
	Search->SetNoncontentSizes(10.0, 3.0, 32.0, 3.0);	// the right end is the clear button's	// the line edit centres its text
	Search->FuncAfterEditChanged = [=]() { Fill(); };
	Search->FuncEnterPressed = [=]() { Launcher->Start(); };
	Search->FuncIgnoreKeyDown = [=](int key)
	{
		const int page = 12;
		switch (key)
		{
		case IK_Down: List->Move(1); return true;
		case IK_Up: List->Move(-1); return true;
		case IK_PageDown: List->Move(page); return true;
		case IK_PageUp: List->Move(-page); return true;
		case IK_D: if (GetKeyState(IK_Ctrl)) { ToggleStar(Pick); return true; } return false;
		default: return false;
		}
	};
	List->OnSelect = [=](int id) { Selected(id); };
	List->OnActivate = [=](int id) { Selected(id); Launcher->Start(); };
	List->OnStar = [=](int id) { ToggleStar(id); };
	List->OnTyped = [=](const std::string& chars)
	{
		Search->SetFocus();
		Search->SetText(Search->GetText() + chars);
		Search->SetCursorPos((int)Search->GetText().size());
		Fill();
	};
	BaseButton->OnClick = [=]()
	{
		if (Bases.empty()) return;
		Base = (Base + 1) % (int)Bases.size();
		launcher_base = launcherKnownGames[Bases[Base]].GetChars();
		UpdateFooter();
	};

	HRPCheckbox->SetChecked(launcher_hrp);
	HRPCheckbox->FuncChanged = [=](bool) { UpdateHRP(); };
	HudModelsCheckbox->SetChecked(hw_hudmodels);
	HRPButton->OnClick = [=]() { Download.Start(LauncherHRPFile()); HRPTimer->Start(250); UpdateHRP(); };
	HRPTimer->FuncExpired = [=]() { UpdateHRP(); if (!Download.Running()) HRPTimer->Stop(); };
	DLSSButton->OnClick = [=]() { DLSSDownload.Start(LauncherDLSSFile()); DLSSTimer->Start(250); UpdateDLSS(); };
	DLSSTimer->FuncExpired = [=]() { UpdateDLSS(); if (!DLSSDownload.Running()) DLSSTimer->Stop(); };

	Fill();
	UpdateHRP();
	UpdateDLSS();
}

void PlayGamePage::BuildEntries()
{
	FString picked = Pick >= 0 && Pick < (int)Entries.size() ? Entries[Pick].key : FString();
	Entries.clear();
	for (int i = 0; i < NumWads; i++)
	{
		const FString file = i < (int)launcherKnownGames.Size() ? launcherKnownGames[i] : FString(Wads[i].Path);
		Entry e;
		e.kind = LauncherIsAddonGame(file) ? Addon : Game;
		e.game = i;
		e.key = "game:" + file.MakeLower();
		e.name = Wads[i].Name;
		e.where = FolderName(file);
		e.copies = LauncherGameCopies(file);
		Entries.push_back(e);
	}
	// Mods and maps need a Duke 3D to play on.
	for (unsigned i = 0; i < Mods.Size() && !Bases.empty(); i++)
	{
		const LauncherMod& m = Mods[i];
		Entry e;
		e.kind = m.map.Len() ? Map : Mod;
		e.mod = (int)i;
		e.key = "mod:" + m.Key();
		e.name = m.name;
		e.author = m.author;
		e.copies = m.copies;
		e.bad = m.bad;
		Entries.push_back(e);
	}
	Pick = -1;
	for (size_t i = 0; i < Entries.size() && picked.Len(); i++) if (!Entries[i].key.Compare(picked)) Pick = (int)i;
	if (Pick < 0 && !Entries.empty()) Pick = 0;
}

bool PlayGamePage::IsFavourite(const Entry& e) const
{
	for (auto& f : Favourites) if (!f.Compare(e.key)) return true;
	return false;
}

void PlayGamePage::Fill(bool keepScroll)
{
	const std::string q = Search->GetText();
	ClearSearch->SetVisible(!q.empty());
	std::vector<LauncherList::Row> rows;
	int first = -1, best = -1;
	double bestScore = -1.0;
	bool pickShown = false;
	for (int sec = 0; sec < (int)std::size(kSections); sec++)		// 0 favourites, then each kind
	{
		if (Chip == ChipFavourites && sec != 0) continue;
		if (Chip >= ChipFirstKind && Chip < ChipDuplicates && sec != Chip - ChipFirstKind + 1) continue;
		if (Chip == ChipDuplicates && sec == 0) continue;
		struct Found { int id; double score; std::vector<int> hits; };
		std::vector<Found> found;
		for (size_t i = 0; i < Entries.size(); i++)
		{
			const Entry& e = Entries[i];
			const bool fav = IsFavourite(e);
			if (sec == 0 ? !fav : (e.kind != sec - 1 || (fav && Chip == ChipAll))) continue;
			if (Chip == ChipDuplicates && e.copies.Size() < 2) continue;
			Found f{ (int)i, 0.0 };
			double score = Fuzzy(q, e.name.GetChars(), &f.hits);
			const FString& by = e.author.Len() ? e.author : e.where;
			if (score < 0.0 && by.Len())
			{
				f.hits.clear();
				score = Fuzzy(q, std::string(e.name.GetChars()) + " " + by.GetChars(), &f.hits);
				f.hits.erase(std::remove_if(f.hits.begin(), f.hits.end(), [&](int h) { return h >= (int)e.name.Len(); }), f.hits.end());
			}
			if (score < 0.0) continue;
			f.score = score;
			found.push_back(std::move(f));
		}
		if (found.empty()) continue;
		if (!q.empty()) std::stable_sort(found.begin(), found.end(), [](const Found& a, const Found& b) { return a.score > b.score; });
		LauncherList::Row header;
		header.section = true;
		header.text = kSections[sec];
		header.count = (int)found.size();
		rows.push_back(header);
		for (auto& f : found)
		{
			const Entry& e = Entries[f.id];
			LauncherList::Row r;
			r.id = f.id;
			r.text = e.name.GetChars();
			r.author = (e.author.Len() ? e.author : e.where).GetChars();
			r.tag = kTags[e.kind];
			r.hits = f.hits;
			r.count = (int)e.copies.Size();
			r.star = sec == 0 || IsFavourite(e);
			r.bad = e.bad.Len() > 0;
			rows.push_back(std::move(r));
			if (first < 0) first = f.id;
			if (f.score > bestScore) { bestScore = f.score; best = f.id; }
			if (f.id == Pick) pickShown = true;
		}
	}
	List->SetRows(std::move(rows), keepScroll);
	// While searching, the best match is picked: Enter plays it.
	if (q != LastQuery && !q.empty() && best >= 0) Pick = best;
	else if (!pickShown && first >= 0) Pick = first;
	LastQuery = q;
	List->Select(Pick);
	UpdateFooter();
}

void PlayGamePage::Selected(int id)
{
	Pick = id;
	UpdateFooter();
}

void PlayGamePage::ToggleStar(int id)
{
	if (id < 0 || id >= (int)Entries.size()) return;
	const FString& key = Entries[id].key;
	bool removed = false;
	for (unsigned i = 0; i < Favourites.Size(); i++) if (!Favourites[i].Compare(key)) { Favourites.Delete(i); removed = true; break; }
	if (!removed) Favourites.Push(key);
	FString all;
	for (auto& f : Favourites) { if (all.Len()) all += ";"; all += f; }
	launcher_favorites = all.GetChars();
	Fill(true);
}

int PlayGamePage::PlayedGame()
{
	if (Pick < 0 || Pick >= (int)Entries.size()) return -1;
	const Entry& e = Entries[Pick];
	if (e.kind == Game || e.kind == Addon) return e.game;
	return Bases.empty() ? -1 : Bases[Base];
}

void PlayGamePage::UpdateFooter()
{
	Notes->Clear();
	const bool have = Pick >= 0 && Pick < (int)Entries.size();
	const Entry* e = have ? &Entries[Pick] : nullptr;
	if (e && e->copies.Size() > 1)
	{
		FString head;
		head.Format("Same files in %d folders. Playing the first, the others are skipped:", (int)e->copies.Size());
		Notes->Add(head.GetChars(), 1);
		for (unsigned i = 0; i < e->copies.Size(); i++) Notes->Add(((i ? "    " : "\xE2\x86\x92 ") + e->copies[i]).GetChars(), i ? 2 : 0);
	}
	if (e && e->bad.Len()) Notes->Add(("Raze can't run this: it " + e->bad + ".").GetChars(), 3);
	if (e && (e->kind == Game || e->kind == Addon) && e->copies.Size() < 2 && e->game < (int)launcherKnownGames.Size() && launcherKnownGames[e->game].Len())
		Notes->Add(launcherKnownGames[e->game].GetChars(), 2);

	const bool onBase = e && (e->kind == Mod || e->kind == Map);
	BaseLabel->SetVisible(onBase);
	BaseButton->SetVisible(onBase && Bases.size() > 1);
	if (onBase && !Bases.empty())
	{
		FString text;
		text.Format("Plays on %s \xC2\xB7 %s", Wads[Bases[Base]].Name.GetChars(), FolderName(launcherKnownGames[Bases[Base]]).GetChars());
		BaseLabel->SetText(text.GetChars());
	}

	const int game = PlayedGame();
	const bool duke = game >= 0 && game < (int)launcherGameFlags.Size() && LauncherIsDuke(launcherGameFlags[game]);
	HRPCheckbox->SetVisible(duke);
	HudModelsCheckbox->SetVisible(duke);
	HRPStatus->SetVisible(duke);
	HRPButton->SetVisible(duke && LauncherFindHRP().IsEmpty());
	// Dimmed, not unticked: the choice comes back with the next game or mod.
	const bool blocked = duke && onBase && Mods[e->mod].noHRP;
	HRPCheckbox->SetEnabled(!blocked);
	if (blocked != HRPBlocked) { HRPBlocked = blocked; UpdateHRP(); }
	OnGeometryChanged();
}

void PlayGamePage::RefreshMods()
{
	Mods = LauncherScanMods();
	BuildEntries();
	Fill();
}

void PlayGamePage::UpdateHRP()
{
	const FString path = LauncherFindHRP();
	FString status;
	if (Download.Running())
	{
		status.Format("downloading %lld / %lld MB", (long long)(Download.done / 1048576), (long long)(Download.total / 1048576));
		HRPButton->SetText("Downloading");
		HRPButton->SetEnabled(false);
	}
	else
	{
		if (path.Len()) status = "installed";
		else if (!Download.error.empty()) status = Download.error.c_str();
		else status = "not installed (about 1 GB)";
		if (HRPBlocked) status = "this mod isn't made for it";
		HRPButton->SetText("Download");
		HRPButton->SetEnabled(true);
	}
	if (Download.finished && path.Len()) HRPCheckbox->SetChecked(true);
	HRPStatus->SetText(status.GetChars());
	HudModelsCheckbox->SetEnabled(path.Len() && HRPCheckbox->GetChecked() && !HRPBlocked);	// the models are the pack's
	UpdateFooter();
}

void PlayGamePage::UpdateDLSS()
{
	const bool running = DLSSDownload.Running(), missing = LauncherNeedsDLSS();
	FString status;
	if (running && !DLSSDownload.total) status = "connecting";
	else if (running) status.Format("downloading %lld / %lld MB", (long long)(DLSSDownload.done / 1048576), (long long)(DLSSDownload.total / 1048576));
	else if (!missing) status = "installed";
	else if (!DLSSDownload.error.empty()) status = DLSSDownload.error.c_str();
	else status = "not installed (46 MB), needed for a clean picture";
	DLSSStatus->SetText(status.GetChars());
	DLSSButton->SetText(running ? "Downloading" : "Download");
	DLSSButton->SetEnabled(!running && missing);
}

int PlayGamePage::GetSelectedGame()
{
	return PlayedGame();
}

void PlayGamePage::SaveChoice()
{
	launcher_hrp = HRPCheckbox->GetChecked();
	hw_hudmodels = HudModelsCheckbox->GetChecked();
	launcher_mod = Pick >= 0 && Pick < (int)Entries.size() ? Entries[Pick].key.GetChars() : "";
	launcherChoice = LauncherChoice();
	launcherChoice.shown = true;
	const int game = PlayedGame();
	if (game < 0 || game >= (int)launcherGameFlags.Size() || !LauncherIsDuke(launcherGameFlags[game])) return;
	launcherChoice.hrp = HRPCheckbox->GetChecked() && !HRPBlocked && LauncherFindHRP().Len();
	const Entry& e = Entries[Pick];
	if (e.kind == Mod || e.kind == Map) launcherChoice.mod = Mods[e.mod];
}

void PlayGamePage::UpdateLanguage()
{
	Search->SetPlaceholder("Search games, mods and maps");
	HRPCheckbox->SetText("High Resolution Pack");
	HudModelsCheckbox->SetText("3D weapon models");
	DLSSLabel->SetText("NVIDIA DLSS denoiser");
	BaseButton->SetText("Change");
}

void PlayGamePage::OnSetFocus()
{
	Search->SetFocus();
}

void PlayGamePage::OnGeometryChanged()
{
	if (!GetCanvas()) return;		// not in the window yet: the edit box measures its text
	const double w = GetWidth();
	double y = 10.0;
	// Only when the size changes: moving the edit box puts its cursor back to the start.
	const Rect searchBox = Rect::xywh(0.0, y, w, 30.0);
	if (Search->GetFrameGeometry().width != searchBox.width || Search->GetFrameGeometry().y != searchBox.y) Search->SetFrameGeometry(searchBox);
	ClearSearch->SetFrameGeometry(Rect::xywh(w - 30.0, y, 30.0, 30.0));
	y += 40.0;

	double x = 0.0;
	for (auto chip : Chips)
	{
		const bool show = chip != Chips.back() || std::any_of(Entries.begin(), Entries.end(), [](const Entry& e) { return e.copies.Size() > 1; });
		chip->SetVisible(show);
		if (!show) continue;
		const double cw = chip->GetPreferredWidth();
		chip->SetFrameGeometry(x, y, cw, 24.0);
		x += cw + 6.0;
	}
	y += 32.0;

	// From the bottom: the pack's row, the game a mod plays on, then notes on the pick.
	double bottom = GetHeight() - 4.0;
	if (DLSSLabel->IsVisible())
	{
		const double row = 28.0, buttonWidth = 110.0, top = bottom - row;
		DLSSLabel->SetFrameGeometry(0.0, top + 4.0, 160.0, DLSSLabel->GetPreferredHeight());
		DLSSStatus->SetFrameGeometry(165.0, top + 4.0, w - 165.0 - buttonWidth - 8.0, DLSSStatus->GetPreferredHeight());
		DLSSButton->SetFrameGeometry(w - buttonWidth, top, buttonWidth, row);
		bottom = top - 6.0;
	}
	if (HudModelsCheckbox->IsVisible())		// under the pack's row, set in: it needs the pack
	{
		const double row = 24.0, top = bottom - row;
		HudModelsCheckbox->SetFrameGeometry(20.0, top + 2.0, 200.0, HudModelsCheckbox->GetPreferredHeight());
		bottom = top;
	}
	if (HRPCheckbox->IsVisible())
	{
		const double row = 28.0, buttonWidth = 110.0, top = bottom - row;
		HRPCheckbox->SetFrameGeometry(0.0, top + 4.0, 160.0, HRPCheckbox->GetPreferredHeight());
		HRPStatus->SetFrameGeometry(165.0, top + 4.0, w - 165.0 - buttonWidth - 8.0, HRPStatus->GetPreferredHeight());
		HRPButton->SetFrameGeometry(w - buttonWidth, top, buttonWidth, row);
		bottom = top - 6.0;
	}
	if (BaseLabel->IsVisible())
	{
		const double row = 26.0, buttonWidth = 90.0, top = bottom - row;
		BaseLabel->SetFrameGeometry(0.0, top + 3.0, w - buttonWidth - 10.0, BaseLabel->GetPreferredHeight());
		BaseButton->SetFrameGeometry(w - buttonWidth, top, buttonWidth, row);
		bottom = top - 6.0;
	}
	const double notes = Notes->GetPreferredHeight();
	Notes->SetFrameGeometry(0.0, bottom - notes, w, notes);
	if (notes > 0.0) bottom -= notes + 8.0;

	List->SetFrameGeometry(0.0, y, w, std::max(bottom - y, 40.0));
}
