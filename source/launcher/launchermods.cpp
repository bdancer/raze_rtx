#include "launchermods.h"
#include "c_cvars.h"
#include "cmdlib.h"
#include "utf8.h"
#include "gamecontrol.h"
#include "resourcefile.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <regex>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <urlmon.h>
#pragma comment(lib, "urlmon.lib")
#include <wininet.h>
#pragma comment(lib, "wininet.lib")
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#endif

namespace fs = std::filesystem;

// Folders the launcher looks in for mods and maps, ';'-separated.
CVAR(String, launcher_modpaths, "", CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
// The High Resolution Pack zip, when it is somewhere the launcher would not look.
CVAR(String, launcher_hrp_path, "", CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(Bool, launcher_hrp, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)
CVAR(String, launcher_mod, "", CVAR_ARCHIVE | CVAR_GLOBALCONFIG)	// name of the last mod picked

LauncherChoice launcherChoice;
TArray<FString> launcherKnownGames;
TArray<int> launcherGameFlags;
static TArray<FString> addonGames;					// FileNames LauncherAddCustomGames added
static TArray<TArray<FString>> addonCopies;			// and the folders of each one's copies
static TArray<FString> addonSkipped;				// the copies themselves: not mods either

static const char* kHRPUrl = "https://duke4.org/files/nightfright/hrp/duke3d_hrp-r750.zip";
// The version raze_rtx_dlss.dll is built against. The hash is checked because
// the game loads this file as code.
static const char* kDLSSUrl = "https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.1/lib/Windows_x86_64/rel/nvngx_dlssd.dll";
static const char* kDLSSHash = "4bc7ea5fcb2f32cf86bc2cb072e8d2860914a0be511cbdcb2fc206c1d9d83b80";

static std::string Lower(std::string s)
{
	for (auto& c : s) c = (char)tolower((unsigned char)c);
	return s;
}

static FString ToF(const fs::path& p)
{
	FString s = p.u8string().c_str();
	FixPathSeperator(s);
	return s;
}

// The same bytes: one game, map or mod copied into several folders.
static bool SameFile(const fs::path& a, const fs::path& b)
{
	std::error_code ec;
	if (fs::file_size(a, ec) != fs::file_size(b, ec) || ec) return false;
	std::ifstream x(a, std::ios::binary), y(b, std::ios::binary);
	return std::equal(std::istreambuf_iterator<char>(x), std::istreambuf_iterator<char>(), std::istreambuf_iterator<char>(y));
}

FString LauncherMod::Key() const
{
	FString k = map.Len() ? files.Last() + "/" + map : files.Size() ? files[0] : name;
	return k.MakeLower();
}

TArray<FString> LauncherModPaths()
{
	TArray<FString> out;
	std::string all = *launcher_modpaths;
	size_t start = 0;
	while (start <= all.size())
	{
		size_t end = all.find_first_of(";\n", start);
		if (end == std::string::npos) end = all.size();
		std::string p = all.substr(start, end - start);
		while (!p.empty() && isspace((unsigned char)p.back())) p.pop_back();
		while (!p.empty() && isspace((unsigned char)p.front())) p.erase(0, 1);
		if (!p.empty()) out.Push(p.c_str());
		start = end + 1;
	}
	return out;
}

void LauncherSetModPaths(const TArray<FString>& paths)
{
	FString all;
	for (auto& p : paths) { if (all.Len()) all += ";"; all += p; }
	launcher_modpaths = all.GetChars();
}

// The games themselves are not mods: loading duke3d.grp on top of duke3d.grp is
// pointless, and the game list already offers whatever it recognised.
static bool IsBaseGame(const fs::path& file)
{
	static const char* names[] = { "duke3d", "nam", "napalm", "ww2gi", "redneck", "rides", "sw", "wt", nullptr };
	const std::string stem = Lower(file.stem().u8string());
	for (int i = 0; names[i]; i++) if (stem == names[i]) return true;
	FString f = ToF(file);
	for (auto& known : launcherKnownGames) if (!known.CompareNoCase(f)) return true;
	for (auto& copy : addonSkipped) if (!copy.CompareNoCase(f)) return true;
	return false;
}

// "loadgrp foo.dat" in a mod's .def: EDuke32 mounts those archives itself, Raze
// only reads the .def, so the launcher adds them as files.
static void AddLoadGrps(const fs::path& dir, TArray<FString>& files)
{
	static const std::regex re("^\\s*loadgrp\\s+\"?([^\"\\s]+)\"?", std::regex::icase);
	std::error_code ec;
	for (auto& e : fs::directory_iterator(dir, ec))
	{
		if (!e.is_regular_file(ec) || Lower(e.path().extension().u8string()) != ".def") continue;
		std::ifstream in(e.path());
		std::string line;
		std::smatch m;
		while (std::getline(in, line))
			if (std::regex_search(line, m, re) && fs::exists(dir / m[1].str(), ec))
				files.Push(ToF(dir / m[1].str()));
	}
}

// EDuke32 runs a mod's eduke.con on its own when there is one, beside it or
// inside its data (Duke Hard keeps its episode, menus and randomizer there);
// Raze runs game.con unless told, so the launcher tells it.
static void PickEDukeCon(const fs::path& dir, LauncherMod& m)
{
	std::error_code ec;
	if (fs::exists(dir / "eduke.con", ec))
	{
		m.con = "eduke.con";
		return;
	}
	for (auto& f : m.files)
	{
		if (fs::is_directory(fs::u8path(f.GetChars()), ec)) continue;
		std::unique_ptr<FileSys::FResourceFile> rf(FileSys::FResourceFile::OpenResourceFile(f.GetChars(), true));
		if (rf && rf->FindEntry("eduke.con") >= 0)
		{
			m.con = "eduke.con";
			return;
		}
	}
}

// --- names -------------------------------------------------------------------
//
// Folder and file names from 1996 are 8.3 codes (TRC, ACID_AXE). The readme
// beside a map nearly always has the real one, in the template everyone used:
//   Title                   : The research center
//   Author                  : Klaus Breuer
// FILE_ID.DIZ (the BBS description) is the fallback, then the file name.

static std::string Trim(std::string s)
{
	while (!s.empty() && (isspace((unsigned char)s.back()) || s.back() == '.')) s.pop_back();
	size_t i = 0;
	while (i < s.size() && isspace((unsigned char)s[i])) i++;
	return s.substr(i);
}

// DOS text is not UTF-8; read it as Latin-1 so an umlaut is a character, not garbage.
static std::string Latin1ToUtf8(const std::string& in)
{
	std::string out;
	for (unsigned char c : in)
	{
		if (c < 0x80) out += (char)c;
		else { out += (char)(0xC0 | (c >> 6)); out += (char)(0x80 | (c & 0x3F)); }
	}
	return out;
}

static std::string ReadHead(const fs::path& p)
{
	std::ifstream in(p, std::ios::binary);
	std::string text(8192, '\0');
	in.read(&text[0], text.size());
	text.resize((size_t)in.gcount());
	return text;
}

// 'DUKE3D "2009 - A Space Oddity" Level (IBM/VGA)' -> 2009 - A Space Oddity
static std::string CleanTitle(std::string t)
{
	const size_t q1 = t.find('"');
	const size_t q2 = q1 == std::string::npos ? q1 : t.find('"', q1 + 1);
	if (q2 != std::string::npos && q2 > q1 + 1) t = t.substr(q1 + 1, q2 - q1 - 1);
	t = Trim(t);
	if (t.size() > 60)
	{
		t.resize(57);
		const size_t sp = t.rfind(' ');
		if (sp != std::string::npos && sp > 30) t.resize(sp);
		t += "...";
	}
	return t;
}

// "Title    : value" for any of the keys; false if the line is not that field.
static bool FieldValue(const std::string& line, const char* const* keys, std::string& value)
{
	const std::string low = Lower(line);
	const size_t first = low.find_first_not_of(" \t");
	if (first == std::string::npos) return false;
	for (int i = 0; keys[i]; i++)
	{
		if (low.compare(first, strlen(keys[i]), keys[i])) continue;
		size_t at = first + strlen(keys[i]);
		while (at < low.size() && (low[at] == ' ' || low[at] == '\t')) at++;
		if (at >= low.size() || low[at] != ':') continue;
		value = Trim(line.substr(at + 1));
		return !value.empty();
	}
	return false;
}

static bool TitleFromText(const std::string& text, std::string& title, std::string& author)
{
	static const char* titles[] = { "title", "titel", "level name", "map name", "name of level", "mod name", "episode name", nullptr };
	static const char* authors[] = { "author", "authors", "author(s)", "created by", "made by", nullptr };
	size_t start = 0;
	while (start < text.size())
	{
		size_t end = text.find('\n', start);
		if (end == std::string::npos) end = text.size();
		const std::string line = text.substr(start, end - start);
		std::string v;
		if (title.empty() && FieldValue(line, titles, v)) title = CleanTitle(v);
		else if (author.empty() && FieldValue(line, authors, v))
		{
			// "John Doe (jdoe@aol.com)", "John Doe <...>", "John Doe, aka ...": the name only.
			v = Trim(v.substr(0, v.find_first_of("(<[,/")));
			if (v.find('@') == std::string::npos) author = CleanTitle(v);
		}
		start = end + 1;
	}
	return !title.empty();
}

// `maps` = how many maps share the folder: a readme that is not the map's own
// then names the pack, not this map, so the map's file name goes first.
static FString NiceName(const fs::path& dir, const std::string& stem, const FString& fallback, FString& authorOut, size_t maps = 1)
{
	std::error_code ec;
	std::vector<fs::path> txts;
	fs::path diz;
	for (auto& e : fs::directory_iterator(dir, ec))
	{
		const std::string ext = Lower(e.path().extension().u8string());
		if (ext == ".txt" || ext == ".nfo") txts.push_back(e.path());
		else if (Lower(e.path().filename().u8string()) == "file_id.diz") diz = e.path();
	}
	// The map's own readme first (TRC.TXT for TRC.MAP), then any other.
	if (!stem.empty())
		std::stable_partition(txts.begin(), txts.end(), [&](const fs::path& a) { return Lower(a.stem().u8string()) == Lower(stem); });
	std::string title, author;
	bool own = false;
	for (auto& t : txts)
	{
		std::string a;
		if (TitleFromText(ReadHead(t), title, a))
		{
			author = a;
			own = !stem.empty() && Lower(t.stem().u8string()) == Lower(stem);
			break;
		}
	}
	// "Title : 2STORY.MAP" names nothing new.
	const std::string lt = Lower(title);
	if (lt == Lower(fallback.GetChars()) || (lt.size() > 4 && lt.compare(lt.size() - 4, 4, ".map") == 0)) title.clear();
	// The readme template left as it came: "Title : Name of your level", "Author : Your name".
	if (lt.find("your level") != std::string::npos || lt.find("name of your") != std::string::npos) { title.clear(); author.clear(); }
	if (Lower(author).find("your name") != std::string::npos) author.clear();

	std::string name;
	if (!title.empty())
	{
		name = title;
		if (maps > 1 && !own) name = std::string(fallback.GetChars()) + " - " + name;
	}
	else if (!diz.empty())
	{
		// A BBS description is a sentence, not a title: keep the file's own name
		// and add the description's opening words after it.
		// Lines are wrapped at ~45 columns, so join them and take the first sentence.
		std::string d;
		for (char c : ReadHead(diz).substr(0, 400)) d += (c == '\r' || c == '\n' || c == '\t') ? ' ' : c;
		const size_t stop = d.find(". ");
		if (stop != std::string::npos) d.resize(stop);
		d = Trim(d);
		auto dropPrefix = [&](const std::string& p)
		{
			if (Lower(d).rfind(Lower(p), 0) != 0) return;
			d = d.substr(p.size());
			while (!d.empty() && strchr(" :-.,", d[0])) d.erase(0, 1);
		};
		dropPrefix(fallback.GetChars());		// "2STORY.MAP by Cho Yan Wong"
		dropPrefix("map");
		dropPrefix("duke nukem 3d");
		dropPrefix("duke3d");
		if (Lower(d).rfind("by ", 0) == 0)		// only an author
		{
			const std::string who = Trim(d.substr(3, d.find_first_of("(,", 3) - 3));
			if (!who.empty() && who.size() <= 30) author = who;
		}
		else if (!d.empty() && d.size() <= 50 && Lower(d).find("no information") == std::string::npos)
			name = std::string(fallback.GetChars()) + " - " + CleanTitle(d);
		// longer: a whole description, not a name - the file name alone reads better
	}
	if (name.empty()) name = fallback.GetChars();
	authorOut = Latin1ToUtf8(author).c_str();
	return Latin1ToUtf8(name).c_str();
}

static FString TitleFromBats(const fs::path& dir, const fs::path& grp);

// CON commands only EDuke32 has: Raze stops at the first one with "Symbol ... is not
// recognized", so a mod that uses them is marked instead of failing at start.
// ponytail: a list, not Raze's parser; a command missing here still fails at start.
static FString EDuke32Only(const std::vector<fs::path>& cons)
{
	static const char* const words[] = { "defineprojectile", "setprojectile", "getprojectile", "spritenoshade", "spritenopal",
		"spriteshadow", "spritenvg", "spriteflags", "precache", "damageeventtile", "damageeventtilerange", "showview",
		"rotatesprite16", "digitalnumberz", "operateactivators", "getangle", "setsprite", "cansee", "qsprintf", "redefinequote",
		"ife", "ifn", "quake", nullptr };
	for (auto& c : cons)
	{
		std::ifstream in(c);
		std::string line;
		bool comment = false;
		while (std::getline(in, line))
		{
			// the first word of a statement, outside /* */ and after any //
			size_t at = 0;
			if (comment) { at = line.find("*/"); if (at == std::string::npos) continue; comment = false; at += 2; }
			const size_t open = line.find("/*", at);
			if (open != std::string::npos && line.find("*/", open) == std::string::npos) comment = true;
			at = line.find_first_not_of(" \t", at);
			if (at == std::string::npos) continue;
			size_t end = at;
			while (end < line.size() && (isalnum((unsigned char)line[end]) || line[end] == '_')) end++;
			const std::string w = Lower(line.substr(at, end - at));
			for (int i = 0; words[i]; i++)
				if (w == words[i]) { FString r; r.Format("uses %s, an EDuke32-only command", words[i]); return r; }
		}
	}
	return "";
}

static void ScanDir(const fs::path& dir, int depth, TArray<LauncherMod>& mods, TArray<LauncherMod>& maps)
{
	std::error_code ec;
	std::vector<fs::path> grps, cons, defs, arts, mapfiles, subdirs;
	bool gamecon = false;
	for (auto& e : fs::directory_iterator(dir, ec))
	{
		if (e.is_directory(ec)) { subdirs.push_back(e.path()); continue; }
		if (!e.is_regular_file(ec)) continue;
		const std::string ext = Lower(e.path().extension().u8string());
		const std::string name = Lower(e.path().filename().u8string());
		if (ext == ".grp" && !IsBaseGame(e.path())) grps.push_back(e.path());
		else if (ext == ".con") { cons.push_back(e.path()); if (name == "game.con") gamecon = true; }
		else if (ext == ".def") defs.push_back(e.path());
		else if (ext == ".art") arts.push_back(e.path());
		else if (ext == ".map") mapfiles.push_back(e.path());
	}
	const FString where = ToF(dir.filename());

	// A GRP with its CON beside it (Game-DC.grp + Game-DC.con), as the add-ons ship.
	for (auto& g : grps)
	{
		LauncherMod m;
		m.name = TitleFromBats(dir, g);
		m.files.Push(ToF(g));
		// The CON loose beside it is added as a file of its own: only what is loaded can be found.
		std::vector<fs::path> own;
		for (auto& c : cons) if (!Lower(c.stem().u8string()).compare(Lower(g.stem().u8string()))) { m.files.Push(ToF(c)); m.con = ToF(c.filename()); own.push_back(c); }
		m.bad = EDuke32Only(own);
		mods.Push(m);
	}

	// A folder with its own GAME.CON is a mod of loose files.
	if (grps.empty() && gamecon)
	{
		LauncherMod m;
		m.name = NiceName(dir, "", where, m.author);
		AddLoadGrps(dir, m.files);
		m.files.Push(ToF(dir));
		m.bad = EDuke32Only(cons);
		PickEDukeCon(dir, m);
		mods.Push(m);
		return;		// its subfolders are its own data, not more mods
	}

	// Maps: the folder is loaded with them, so art and .def beside a map apply too.
	for (auto& f : mapfiles)
	{
		LauncherMod m;
		m.name = NiceName(dir, f.stem().u8string(), ToF(f.stem()), m.author, mapfiles.size());
		AddLoadGrps(dir, m.files);
		m.files.Push(ToF(dir));
		m.map = ToF(f.filename());
		maps.Push(m);
	}
	if (!mapfiles.empty()) return;

	// No CON and no maps, but art or a .def: replacement content (e.g. Duke Hard).
	if (grps.empty() && (!defs.empty() || !arts.empty()))
	{
		LauncherMod m;
		m.name = NiceName(dir, "", where, m.author);
		AddLoadGrps(dir, m.files);
		m.files.Push(ToF(dir));
		PickEDukeCon(dir, m);
		mods.Push(m);
		return;
	}

	if (depth > 0) for (auto& s : subdirs) ScanDir(s, depth - 1, mods, maps);
}

// "This episode is NOT compatible with the High-Resolution Pack" (Duke Hard):
// a sentence of the mod's readme that says no before it names the pack. The
// readme may sit a folder above the data (dukehard/dukehard.txt beside
// dukehard/dukehard/), so the folders up to the scanned root are read too -
// there only a readme named after the folder below, as EDuke32's own sample
// maps in dukehard/samples/ are not Duke Hard's.
static bool ReadmeRejectsHRP(const LauncherMod& m, const fs::path& root)
{
	if (m.files.Size() == 0) return false;
	std::error_code ec;
	fs::path dir = fs::u8path(m.files.Last().GetChars());
	if (!fs::is_directory(dir, ec)) dir = dir.parent_path();
	static const char* const pack[] = { "hrp", "high-resolution pack", "high resolution pack", "highres pack", "hi-res pack" };
	static const char* const no[] = { "not compatible", "incompatible", "not intended", "never intended", "not designed",
		"not made for", "not meant", "doesn't work", "does not work", "don't use", "do not use", "without the", "disable the", "turn off the" };
	std::string below;		// the folder climbed out of, lower case; empty in the mod's own
	for (;;)
	{
		for (auto& e : fs::directory_iterator(dir, ec))
		{
			const std::string ext = Lower(e.path().extension().u8string());
			if (ext != ".txt" && ext != ".nfo") continue;
			if (!below.empty() && Lower(e.path().stem().u8string()) != below) continue;
			std::ifstream in(e.path(), std::ios::binary);
			std::string text(1 << 18, ' ');
			in.read(&text[0], text.size());
			text.resize((size_t)in.gcount());
			text = Lower(text);
			for (size_t a = 0; a < text.size();)
			{
				size_t b = text.find_first_of(".!?;", a);
				if (b == std::string::npos) b = text.size();
				const std::string s = text.substr(a, b - a);
				for (auto p : pack)
				{
					const size_t at = s.find(p);
					if (at == std::string::npos) continue;
					// "hrp" inside a word ("sharpen") is not the pack
					if (at > 0 && isalpha((unsigned char)s[at - 1])) continue;
					for (auto n : no) { const size_t k = s.find(n); if (k != std::string::npos && k < at) return true; }
				}
				a = b + 1;
			}
		}
		if (dir == root || !dir.has_parent_path() || dir.parent_path() == dir) break;
		const fs::path up = dir.parent_path();
		if (up.u8string().size() < root.u8string().size()) break;
		below = Lower(dir.filename().u8string());
		dir = up;
	}
	return false;
}

TArray<LauncherMod> LauncherScanMods()
{
	TArray<LauncherMod> mods, maps;
	for (auto& root : LauncherModPaths())
	{
		std::error_code ec;
		fs::path p = fs::u8path(root.GetChars()).lexically_normal();
		if (p.filename().empty()) p = p.parent_path();		// "D:\games\mod\"
		if (!fs::is_directory(p, ec)) continue;
		const unsigned m0 = mods.Size(), p0 = maps.Size();
		ScanDir(p, 3, mods, maps);
		for (unsigned i = m0; i < mods.Size(); i++) mods[i].noHRP = ReadmeRejectsHRP(mods[i], p);
		for (unsigned i = p0; i < maps.Size(); i++) maps[i].noHRP = ReadmeRejectsHRP(maps[i], p);
	}
	auto byName = [](const LauncherMod& a, const LauncherMod& b) { return a.name.CompareNoCase(b.name) < 0; };
	for (auto& m : maps) mods.Push(m);

	// The same files in several folders (a map in three packs) are one row, with its folders.
	auto mainFile = [](const LauncherMod& m) -> fs::path
	{
		if (m.map.Len()) return fs::u8path((m.files.Last() + "/" + m.map).GetChars());
		if (m.con.Len()) return fs::u8path(m.files[0].GetChars());		// the GRP
		return {};		// a folder of loose files
	};
	TArray<LauncherMod> kept;
	std::vector<fs::path> keptFile;
	for (auto& m : mods)
	{
		const fs::path f = mainFile(m);
		bool merged = false;
		for (size_t k = 0; k < keptFile.size() && !f.empty(); k++)
		{
			const fs::path& o = keptFile[k];
			if (o.empty() || Lower(o.filename().u8string()) != Lower(f.filename().u8string()) || !SameFile(o, f)) continue;
			if (kept[k].copies.Size() == 0) kept[k].copies.Push(ToF(o.parent_path()));
			kept[k].copies.Push(ToF(f.parent_path()));
			merged = true;
			break;
		}
		if (merged) continue;
		kept.Push(m);
		keptFile.push_back(f);
	}
	mods = std::move(kept);

	// The same name, different files: say which folder each is.
	for (auto& m : mods)
	{
		int same = 0;
		for (auto& o : mods) if (!o.name.CompareNoCase(m.name)) same++;
		if (same > 1) m.dupe = true;
	}
	for (auto& m : mods) if (m.dupe) m.name.AppendFormat(" [%s]", ExtractFileBase(m.files.Last().GetChars(), true).GetChars());
	std::stable_sort(mods.begin(), mods.end(), [&](const LauncherMod& a, const LauncherMod& b)
	{
		const bool am = a.map.IsEmpty(), bm = b.map.IsEmpty();
		return am != bm ? am : byName(a, b);		// mods first, then maps
	});
	return mods;
}

// --- High Resolution Pack --------------------------------------------------

LauncherFile LauncherHRPFile()
{
	return { kHRPUrl, nullptr, progdir + "hrp/duke3d_hrp-r750.zip" };
}

LauncherFile LauncherDLSSFile()
{
	return { kDLSSUrl, kDLSSHash, progdir + "nvngx_dlssd.dll" };
}

bool LauncherNeedsDLSS()
{
	return FileExists(progdir + "raze_rtx_dlss.dll") && !FileExists(LauncherDLSSFile().target);
}

FString LauncherFindHRP()
{
	std::error_code ec;
	if (**launcher_hrp_path && fs::is_regular_file(fs::u8path(*launcher_hrp_path), ec)) return *launcher_hrp_path;
	// Beside the game, and where this project keeps it (build/Release -> gamedata/hrp).
	const FString dirs[] = { progdir + "hrp", progdir + "../../gamedata/hrp" };
	for (auto& d : dirs)
	{
		for (auto& e : fs::directory_iterator(fs::u8path(d.GetChars()), ec))
		{
			const std::string name = Lower(e.path().filename().u8string());
			if (name.rfind("duke3d_hrp", 0) == 0 && e.path().extension() == ".zip")
				return ToF(fs::weakly_canonical(e.path(), ec));
		}
	}
	return "";
}

LauncherDownload::~LauncherDownload()
{
	cancel = true;
	if (thread.joinable()) thread.join();
}

void LauncherDownload::Start(const LauncherFile& what)
{
	if (running) return;
	if (thread.joinable()) thread.join();
	file = what;
	error.clear();
	finished = false;
	done = 0;
	total = 0;
	cancel = false;
	running = true;
	thread = std::thread([this] { Run(); });
}

#ifdef _WIN32
namespace
{
	class Progress : public IBindStatusCallback
	{
	public:
		LauncherDownload* dl; std::atomic<bool>* cancel;
		Progress(LauncherDownload* d, std::atomic<bool>* c) : dl(d), cancel(c) {}
		HRESULT STDMETHODCALLTYPE OnProgress(ULONG now, ULONG max, ULONG, LPCWSTR) override
		{
			dl->done = now; dl->total = max;
			return *cancel ? E_ABORT : S_OK;
		}
		HRESULT STDMETHODCALLTYPE OnStartBinding(DWORD, IBinding*) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE GetPriority(LONG*) override { return E_NOTIMPL; }
		HRESULT STDMETHODCALLTYPE OnLowResource(DWORD) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE OnStopBinding(HRESULT, LPCWSTR) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE GetBindInfo(DWORD*, BINDINFO*) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE OnDataAvailable(DWORD, DWORD, FORMATETC*, STGMEDIUM*) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE OnObjectAvailable(REFIID, IUnknown*) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
		{
			if (riid == IID_IUnknown || riid == IID_IBindStatusCallback) { *ppv = this; return S_OK; }
			*ppv = nullptr; return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
		ULONG STDMETHODCALLTYPE Release() override { return 1; }
	};

	// Lower case hex; reads the whole file into memory.
	std::string Sha256(const fs::path& path)
	{
		std::ifstream in(path, std::ios::binary);
		std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		unsigned char hash[32];
		BCRYPT_ALG_HANDLE alg = nullptr;		// the one-call BCryptHash needs Windows 10 headers
		BCRYPT_HASH_HANDLE h = nullptr;
		const bool ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0
			&& BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0
			&& BCryptHashData(h, (PUCHAR)data.data(), (ULONG)data.size(), 0) == 0
			&& BCryptFinishHash(h, hash, sizeof(hash), 0) == 0;
		if (h) BCryptDestroyHash(h);
		if (alg) BCryptCloseAlgorithmProvider(alg, 0);
		if (!ok) return "";
		std::string hex;
		for (unsigned char c : hash) { char two[3]; snprintf(two, sizeof(two), "%02x", c); hex += two; }
		return hex;
	}
}
#endif

void LauncherDownload::Run()
{
	const FString& target = file.target;
	const FString part = target + ".part";
	std::error_code ec;
	fs::create_directories(fs::u8path(target.GetChars()).parent_path(), ec);
#ifdef _WIN32
	Progress cb(this, &cancel);
	HRESULT hr = URLDownloadToFileW(nullptr, WideString(file.url).c_str(), WideString(part.GetChars()).c_str(), 0, &cb);
	if (SUCCEEDED(hr) && !cancel && file.sha256 && Sha256(fs::u8path(part.GetChars())) != file.sha256)
	{
		fs::remove(fs::u8path(part.GetChars()), ec);
		DeleteUrlCacheEntryW(WideString(file.url).c_str());		// or the next try gets the same bytes
		error = "the download is not the expected file";
	}
	else if (SUCCEEDED(hr) && !cancel)
	{
		fs::rename(fs::u8path(part.GetChars()), fs::u8path(target.GetChars()), ec);
		if (ec) error = ec.message();
	}
	else
	{
		fs::remove(fs::u8path(part.GetChars()), ec);
		if (!cancel) { char buf[64]; snprintf(buf, sizeof(buf), "download failed (0x%08lx)", (unsigned long)hr); error = buf; }
	}
#else
	error = "download is only built for Windows";
#endif
	finished = true;
	running = false;
}


bool LauncherIsDuke(int gameflags)
{
	return (gameflags & GAMEFLAG_DUKE) && !(gameflags & (GAMEFLAG_NAM | GAMEFLAG_NAPALM | GAMEFLAG_WW2GI));
}

// A title for a custom GRP from the .bat files that start it, as the old
// EDuke32 bundles ship them: "Duke Nukem 3D - BDP - The Gate [New].bat" -> "BDP - The Gate".
static FString TitleFromBats(const fs::path& dir, const fs::path& grp)
{
	const std::string want = Lower(grp.filename().u8string());
	std::error_code ec;
	std::vector<fs::path> bats;
	for (auto& e : fs::directory_iterator(dir, ec))
		if (Lower(e.path().extension().u8string()) == ".bat") bats.push_back(e.path());
	// REDRUM.BAT before "Duke Nukem 3D [raze].bat", which also starts it.
	const std::string gstem = Lower(grp.stem().u8string());
	std::stable_partition(bats.begin(), bats.end(), [&](const fs::path& b) { return Lower(b.stem().u8string()).find(gstem) != std::string::npos; });
	for (auto& bat : bats)
	{
		std::ifstream in(bat);
		// Only lines that run something: "rem raze -file REDRUM.grp" in another
		// game's .bat named REDRUM "Duke Nukem 3D [raze]".
		bool runs = false;
		std::string line;
		while (!runs && std::getline(in, line))
		{
			const std::string l = Trim(Lower(line));
			if (l.rfind("rem", 0) == 0 || l.rfind("::", 0) == 0) continue;
			runs = l.find(want) != std::string::npos;
		}
		if (!runs) continue;
		std::string t = bat.stem().u8string();
		for (const char* cut : { " [New]", " [Original]" })
		{
			const size_t at = t.find(cut);
			if (at != std::string::npos) t.erase(at);
		}
		if (t.rfind("Duke Nukem 3D - ", 0) == 0) t.erase(0, 16);
		if (!t.empty()) return t.c_str();
	}
	std::string t = grp.stem().u8string();
	if (Lower(t).rfind("game-", 0) == 0) t.erase(0, 5);
	return t.c_str();
}

bool LauncherIsAddonGame(const FString& file)
{
	for (auto& g : addonGames) if (!g.CompareNoCase(file)) return true;
	return false;
}

TArray<FString> LauncherGameCopies(const FString& file)
{
	for (unsigned i = 0; i < addonGames.Size(); i++) if (!addonGames[i].CompareNoCase(file)) return addonCopies[i];
	return {};
}

void LauncherAddCustomGames(TArray<GrpEntry>& groups)
{
	// A game the list recognised by its GRP, but whose scripts ship loose beside
	// it under the GRP's name: the full edition's Game-NAM.grp is NAM.GRP, and its
	// CON is Game-NAM.con, not the GAME.CON the game looks for. Only in the
	// launcher's folders, the way their .bat files start them (/x Game-NAM.con).
	TArray<FString> roots;
	for (auto& r : LauncherModPaths()) { FString n = r; FixPathSeperator(n); roots.Push(n.MakeLower()); }
	for (auto& g : groups)
	{
		if (g.FileInfo.scriptname.IsNotEmpty() || g.FileName.IsEmpty()) continue;
		FString lower = g.FileName.MakeLower();
		FixPathSeperator(lower);
		bool inRoots = false;
		for (auto& r : roots) if (lower.IndexOf(r) == 0) inRoots = true;
		if (!inRoots) continue;
		std::error_code ec;
		const fs::path grp = fs::u8path(g.FileName.GetChars());
		for (auto& e : fs::directory_iterator(grp.parent_path(), ec))
		{
			if (Lower(e.path().extension().u8string()) != ".con" || Lower(e.path().stem().u8string()) != Lower(grp.stem().u8string())) continue;
			g.FileInfo.scriptname = ToF(e.path().filename());
			g.FileInfo.loadfiles.Push(g.FileInfo.scriptname);
		}
	}

	// They play on top of Atomic Edition, as their .bat files run them.
	uint32_t base = 0;
	for (auto& g : groups) if (g.FileInfo.CRC == 0xFD3DCFF1) base = g.FileInfo.CRC;	// DUKE15_CRC
	if (!base) for (auto& g : groups) if (g.FileInfo.CRC == 0xBBC9CE44) base = g.FileInfo.CRC;	// DUKE13_CRC
	if (!base) return;

	auto known = [&](const fs::path& p)
	{
		FString f = ToF(p);
		for (auto& g : groups) { FString n = g.FileName; FixPathSeperator(n); if (!n.CompareNoCase(f)) return true; }
		return false;
	};
	// The same GRP in two folders (the full edition's REDRUM and D:\games\redrum) is one game; the launcher lists where.
	addonGames.Clear();
	addonCopies.Clear();
	addonSkipped.Clear();
	std::vector<fs::path> added;
	auto copyOfAdded = [&](const fs::path& p)
	{
		for (size_t i = 0; i < added.size(); i++)
		{
			if (Lower(added[i].filename().u8string()) != Lower(p.filename().u8string()) || !SameFile(added[i], p)) continue;
			for (unsigned g = 0; g < addonGames.Size(); g++)
			{
				if (addonGames[g].CompareNoCase(ToF(added[i]))) continue;
				if (addonCopies[g].Size() == 0) addonCopies[g].Push(ToF(added[i].parent_path()));
				addonCopies[g].Push(ToF(p.parent_path()));
			}
			addonSkipped.Push(ToF(p));
			return true;
		}
		return false;
	};
	auto scan = [&](const fs::path& dir)
	{
		std::error_code ec;
		std::vector<fs::path> grps, cons;
		for (auto& e : fs::directory_iterator(dir, ec))
		{
			const std::string ext = Lower(e.path().extension().u8string());
			if (ext == ".grp" && !IsBaseGame(e.path())) grps.push_back(e.path());
			else if (ext == ".con") cons.push_back(e.path());
		}
		for (auto& g : grps)
		{
			if (known(g) || copyOfAdded(g)) continue;
			added.push_back(g);
			for (auto& c : cons)
			{
				if (Lower(c.stem().u8string()) != Lower(g.stem().u8string())) continue;
				GrpEntry e;
				e.FileName = ToF(g);
				e.FileInfo.name = TitleFromBats(dir, g);
				e.FileInfo.scriptname = ToF(c.filename());
				e.FileInfo.loadfiles.Push(ToF(c.filename()));	// loose beside the GRP; loaded from its folder
				e.FileInfo.flags = GAMEFLAG_DUKE | GAMEFLAG_ADDON;
				e.FileInfo.dependencyCRC = base;
				groups.Push(e);
				addonGames.Push(e.FileName);
				addonCopies.Push({});
			}
		}
	};
	for (auto& root : LauncherModPaths())
	{
		std::error_code ec;
		fs::path p = fs::u8path(root.GetChars()).lexically_normal();
		if (p.filename().empty()) p = p.parent_path();
		if (!fs::is_directory(p, ec)) continue;
		scan(p);
		for (auto& e : fs::directory_iterator(p, ec)) if (e.is_directory(ec)) scan(e.path());
	}
}
