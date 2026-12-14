/*
** d3d12_editor.cpp
**
** Mouse/keyboard driver + Dear ImGui panel for the in-game RTX editor.
** Input is polled directly (async key state + cursor position) so it works
** independently of the engine's input routing; the game is paused and the
** OS cursor freed while editing.
**
**   Tab        toggle edit mode (Shift-Tab still reaches the automap)
**   mouse      highlights the material under the cursor
**   LMB        select it (property panel)
**   Q          clear selection
**   F6         toggle the DLSS denoiser (also outside edit mode)
*/

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <map>
#include <string>

#include "d3d12_editor.h"
#include "d3d12_renderdevice.h"
#include "d3d12_raytrace.h"

#include "c_cvars.h"
#include "c_dispatch.h"
#include "printf.h"
#include "i_mainwindow.h"
#include "d_eventbase.h"
#include "keydef.h"
#include "texturemanager.h"
#include "texinfo.h"
#include "image.h"
#include "filesystem.h"

#include <algorithm>

#include "imgui.h"
#include "imgui_impl_dx12.h"

EXTERN_CVAR(Bool, d3d12_rt)
EXTERN_CVAR(Bool, d3d12_rt_editor)
EXTERN_CVAR(Int, d3d12_rt_dlss)
EXTERN_CVAR(Float, d3d12_rt_sky)
EXTERN_CVAR(Float, d3d12_rt_hdri_scale)
EXTERN_CVAR(Float, d3d12_rt_ambient)
EXTERN_CVAR(Float, d3d12_rt_emissive)
EXTERN_CVAR(Float, d3d12_rt_exposure)
EXTERN_CVAR(Int, d3d12_rt_bounces)
EXTERN_CVAR(Int, d3d12_rt_mode)
EXTERN_CVAR(Float, d3d12_rt_gi_view)
EXTERN_CVAR(Float, d3d12_rt_gi_boost)
EXTERN_CVAR(Float, d3d12_rt_sprite_emissive)
EXTERN_CVAR(Int, d3d12_rt_auto_emissive)
EXTERN_CVAR(Bool, d3d12_rt_displace)
EXTERN_CVAR(Int, d3d12_rt_dlss_view)
EXTERN_CVAR(Int, gl_texture_filter)
EXTERN_CVAR(Float, d3d12_rt_rain_speed)
EXTERN_CVAR(Bool, d3d12_rt_sky_light_on)
EXTERN_CVAR(Bool, d3d12_rt_sky_hdri)
EXTERN_CVAR(Float, d3d12_rt_sky_light_r)
EXTERN_CVAR(Float, d3d12_rt_sky_light_g)
EXTERN_CVAR(Float, d3d12_rt_sky_light_b)
EXTERN_CVAR(Float, d3d12_rt_sky_light)
EXTERN_CVAR(Bool, d3d12_rt_flashlight)
EXTERN_CVAR(Float, d3d12_rt_flashlight_power)
EXTERN_CVAR(Float, d3d12_rt_flashlight_cone)
EXTERN_CVAR(Bool, d3d12_rt_player_model)
EXTERN_CVAR(Float, d3d12_rt_displace_detail)
// Hundreds of polygons share one texture, so editing by texture moves all
// of them together. This chooses what a click selects.
CVAR(Bool, d3d12_rt_edit_surface, true, CVAR_ARCHIVE)
CVAR(Int, d3d12_rt_edit_scope, 0, CVAR_ARCHIVE)	// 0: an edit goes to the selected polygon, 1: to its texture
EXTERN_CVAR(Int, d3d12_rt_light_samples)
EXTERN_CVAR(Int, d3d12_rt_sky_samples)
EXTERN_CVAR(Float, d3d12_rt_clamp)

static bool sEditorMouse = false;
static bool sImGuiInit = false;
static bool sImGuiFrameOpen = false;
static bool sUiWantsKeyboard = false;
static float sUiScale = 1.0f;

// The game releases the mouse to the OS while this is true, so it must track
// edit mode exactly. It used to report a cached flag updated in the per-frame
// tick, which returns early whenever the window is not in the foreground -
// so alt-tabbing out of edit mode left the flag set and the mouse released
// after returning, with no way to tell from inside the game. Reading the
// authoritative cvar cannot go stale.
bool RTXEditorWantsNativeMouse()
{
	return d3d12_rt_editor;
}

static void PrintInputInfo()
{
	auto device = D3D12RenderDevice::Instance();
	Printf("edit mode: %s\n", d3d12_rt_editor ? "ON (mouse released to the OS)" : "off");
	Printf("mouse released to OS: %s\n", RTXEditorWantsNativeMouse() ? "yes" : "no");
	Printf("d3d12 backend: %s, ray tracing: %s\n", device ? "yes" : "no",
		(device && device->RTActive()) ? "on" : "off");
	auto show = [](const char* name)
	{
		auto cv = FindCVar(name, nullptr);
		if (cv) Printf("%s = %s\n", name, cv->GetHumanString());
	};
	show("in_mouse");
	show("use_mouse");
	show("m_use_mouse");
	show("m_sensitivity_x");
	show("m_yaw");
	show("m_pitch");
	show("in_mousemode");

	// A held Strafe turns mouse X into sideways movement instead of turning,
	// so a latched one looks exactly like "the mouse cannot aim" while the
	// keyboard turn keys still work. Any button stuck down is worth seeing.
	FString held;
	for (int i = 0; i < buttonMap.NumButtons(); i++)
	{
		if (!buttonMap.ButtonDown(i)) continue;
		if (held.IsNotEmpty()) held += ", ";
		held += buttonMap.GetButtonName(i);
	}
	Printf("buttons held: %s\n", held.IsNotEmpty() ? held.GetChars() : "(none)");
}


//---------------------------------------------------------------------------
//
// Console entry points for the external editor.
//
// The editor writes these into rtx/command.txt and the game runs them on its
// next tic, so a value can be changed and seen in the ray traced frame
// without any window taking focus. The game stays the sole owner of the
// override store - the editor never writes materials.txt itself, so the two
// cannot disagree about what is set.
//
// The name is either a texture ("#00784") or one surface of the map
// ("@E1L1:w1234.2").
//
//---------------------------------------------------------------------------

static D3D12Raytracer* EditorRaytracer()
{
	auto dev = D3D12RenderDevice::Instance();
	return dev ? dev->GetRaytracer() : nullptr;
}

CCMD(rtx_setmat)
{
	if (argv.argc() < 3)
	{
		Printf("rtx_setmat <name> <emissive> [r g b] [full]: set a texture's or surface's emission\n");
		return;
	}
	auto rt = EditorRaytracer();
	if (!rt) { Printf("rtx_setmat: no ray tracer\n"); return; }

	auto ov = rt->GetOverride(argv[1], true);
	if (!ov) { Printf("rtx_setmat: bad name\n"); return; }
	ov->emissiveScale = (float)atof(argv[2]);
	ov->hasEmissive = true;
	if (argv.argc() >= 6)
	{
		ov->tint[0] = (float)atof(argv[3]);
		ov->tint[1] = (float)atof(argv[4]);
		ov->tint[2] = (float)atof(argv[5]);
	}
	if (argv.argc() >= 7) ov->fullEmissive = atoi(argv[6]) != 0;
	Printf("rtx_setmat: %s emissive %.3f\n", argv[1], ov->emissiveScale);
}

CCMD(rtx_setsurface)
{
	if (argv.argc() < 4)
	{
		Printf("rtx_setsurface <name> <metallic> <roughness> [reflection 0..1] [ior]\n");
		return;
	}
	auto rt = EditorRaytracer();
	if (!rt) { Printf("rtx_setsurface: no ray tracer\n"); return; }

	auto ov = rt->GetOverride(argv[1], true);
	if (!ov) { Printf("rtx_setsurface: bad name\n"); return; }
	ov->metallic = (float)atof(argv[2]);
	ov->roughness = (float)atof(argv[3]);
	if (argv.argc() > 4) ov->reflection = (std::max)(0.0f, (std::min)(1.0f, (float)atof(argv[4])));
	if (argv.argc() > 5) ov->ior = (std::max)(1.0f, (float)atof(argv[5]));
	ov->hasPBR = true;
	Printf("rtx_setsurface: %s metallic %.2f roughness %.2f reflection %.2f ior %.2f\n", argv[1],
		ov->metallic, ov->roughness, ov->reflection, ov->ior);
}

// Standard Surface inputs by their MaterialX names, the same key=value form
// materials.txt uses: rtx_setss "#00784" coat=1 coat_color=0.8,0.9,1
CCMD(rtx_setss)
{
	if (argv.argc() < 3)
	{
		Printf("rtx_setss <name> key=value ...: set Standard Surface inputs (colours as r,g,b)\n");
		return;
	}
	auto rt = EditorRaytracer();
	if (!rt) { Printf("rtx_setss: no ray tracer\n"); return; }
	auto ov = rt->GetOverride(argv[1], true);
	if (!ov) { Printf("rtx_setss: bad name\n"); return; }
	FString pairs;
	for (int i = 2; i < argv.argc(); i++) { pairs += argv[i]; pairs += " "; }
	const int n = RTXParseStandardSurface(*ov, pairs.GetChars());
	ov->hasPBR = true;
	Printf("rtx_setss: %s: %d set -> %s\n", argv[1], n, RTXFormatStandardSurface(*ov).GetChars());
}

static void ApplyPresetValues(RTXMaterialOverride* ov, const char* values);
static bool FindPreset(const char* name, FString& values);

// The editor's presets by name, for scripts and the web editor: one undo step.
CCMD(rtx_preset)
{
	auto rt = EditorRaytracer();
	FString values;
	if (!rt || argv.argc() < 3) { Printf("rtx_preset <preset name> <material or surface> ...\n"); return; }
	if (!FindPreset(argv[1], values)) { Printf("rtx_preset: no preset \"%s\"\n", argv[1]); return; }
	rt->EndEditGesture();
	rt->SetGestureLabel(argv[1]);
	for (int i = 2; i < argv.argc(); i++)
		if (auto ov = rt->GetOverride(argv[i], true)) ApplyPresetValues(ov, values.GetChars());
	rt->EndEditGesture();
}

CCMD(rtx_clearmat)
{
	auto rt = EditorRaytracer();
	if (!rt || argv.argc() < 2) return;
	rt->RemoveOverride(argv[1]);
	Printf("rtx_clearmat: %s back to its default\n", argv[1]);
}

CCMD(rtx_savemats)
{
	auto rt = EditorRaytracer();
	if (rt) rt->SaveOverrides();
}

// Reports every override as the editor's own set commands, so it can read the
// current state without parsing the file the game writes.
CCMD(rtx_dumpmats)
{
	auto rt = EditorRaytracer();
	if (!rt) return;
	FString dir = progdir + "rtx";
	CreatePath(dir.GetChars());
	FString path = progdir + "rtx/overrides.txt";
	FILE* f = fopen(path.GetChars(), "wb");
	if (!f) { Printf("rtx_dumpmats: cannot write %s\n", path.GetChars()); return; }
	unsigned n = rt->DumpOverrides(f);
	fclose(f);
	Printf("rtx_dumpmats: wrote %u overrides to rtx/overrides.txt\n", n);
}

// Patterns are authoring rules: they are stored, edited and expanded here,
// never matched at render time.
// Every material a pattern matches, so what a rule is about to touch can be
// looked at before it is applied rather than guessed at afterwards.
static TArray<FString> RTXMatchesFor(const char* glob)
{
	struct Ctx { const char* glob; TArray<FString>* out; };
	TArray<FString> out;
	Ctx ctx{ glob, &out };
	extern void RTXForEachTileName(void* ctx, void (*fn)(void*, int, const char*));
	// Class names, from actors that have actually been drawn. An effect's
	// frames are separate unnamed tiles held together only by the class, so
	// this is what makes a whole explosion taggable rather than its first
	// frame. Reading it from real actors avoids walking the class table, which
	// crashed the game.
	{
		struct CCtx { const char* glob; TArray<FString>* out; };
		CCtx cc{ glob, &out };
		extern void RTXForEachClassMaterial(void*, void (*)(void*, const char*, const char*));
		RTXForEachClassMaterial(&cc, [](void* c, const char* cls, const char* material)
		{
			auto* x = (CCtx*)c;
			if (!CheckWildcards(x->glob, cls)) return;
			x->out->Push(FString(material));
		});
	}
	RTXForEachTileName(&ctx, [](void* c, int tile, const char* name)
	{
		auto* x = (Ctx*)c;
		if (!CheckWildcards(x->glob, name)) return;
		FString key;
		key.Format("#%05d", tile);
		x->out->Push(key);

		// Cover the animation as well as its first frame. Only the base tile
		// carries a name, so matching by name alone would light the first
		// frame of an explosion and leave the rest of it dark. The frame count
		// comes from the art's own animation data - the name table does not
		// declare one for any Duke entry.
		FTextureID id = TexMan.CheckForTexture(key.GetChars(), ETextureType::Any);
		if (!id.isValid()) return;
		const auto& ext = GetExtInfo(id);
		const int type = ext.picanm.type();
		if (ext.picanm.num == 0) return;
		if (type != PICANM_ANIMTYPE_FWD && type != PICANM_ANIMTYPE_OSC) return;
		for (int f = 1; f <= ext.picanm.num; f++)
		{
			FString frame;
			frame.Format("#%05d", tile + f);
			x->out->Push(frame);
		}
	});
	// The same tile can arrive from both routes.
	for (unsigned i = 0; i < out.Size(); i++)
		for (unsigned j = out.Size(); j-- > i + 1; )
			if (out[i].Compare(out[j]) == 0) out.Delete(j);
	return out;
}

CCMD(rtx_selectpattern)
{
	auto rt = EditorRaytracer();
	if (!rt || argv.argc() < 2) { Printf("rtx_selectpattern <glob>\n"); return; }
	auto hits = RTXMatchesFor(argv[1]);
	rt->SetSelectedName("");
	for (unsigned i = 0; i < hits.Size(); i++) rt->Select(hits[i].GetChars(), true);
	Printf("rtx_selectpattern: selected %u material(s) matching %s\n", hits.Size(), argv[1]);
}

// A tab to bring forward on the next frame (a selection made from outside).
static const char* sTabWanted = nullptr;

// Selects one material or surface by its name, as clicking it would.
CCMD(rtx_select)
{
	auto rt = EditorRaytracer();
	if (!rt || argv.argc() < 2) { Printf("rtx_select <name> [add]\n"); return; }
	rt->Select(argv[1], argv.argc() > 2 && atoi(argv[2]) != 0);
	sTabWanted = "Material";
}

CCMD(rtx_pattern)
{
	auto rt = EditorRaytracer();
	if (!rt) return;
	if (argv.argc() < 2)
	{
		Printf("rtx_pattern <glob> [emissive <v> [r g b] [full]] [surface <metallic> <roughness>]\n");
		Printf("rtx_pattern list | clear <glob>\n");
		return;
	}
	auto& pats = rt->Patterns();
	if (!stricmp(argv[1], "list"))
	{
		for (const auto& p : pats)
			Printf("  %-24s emissive %s%.3f  surface %s%.2f/%.2f\n", p.glob.GetChars(),
				p.setsEmissive ? "" : "(unset) ", p.values.emissiveScale,
				p.setsSurface ? "" : "(unset) ", p.values.metallic, p.values.roughness);
		Printf("%u pattern(s)\n", (unsigned)pats.size());
		return;
	}
	if (!stricmp(argv[1], "clear") && argv.argc() > 2)
	{
		for (size_t i = 0; i < pats.size(); i++)
			if (!stricmp(pats[i].glob.GetChars(), argv[2])) { pats.erase(pats.begin() + i); break; }
		Printf("rtx_pattern: removed %s (entries it made remain until cleared)\n", argv[2]);
		return;
	}

	RTXMaterialPattern* pat = nullptr;
	for (auto& p : pats) if (!stricmp(p.glob.GetChars(), argv[1])) { pat = &p; break; }
	if (!pat) { pats.push_back(RTXMaterialPattern{}); pat = &pats.back(); pat->glob = argv[1]; }

	for (int i = 2; i < argv.argc(); )
	{
		if (!stricmp(argv[i], "emissive") && i + 1 < argv.argc())
		{
			pat->values.emissiveScale = (float)atof(argv[i + 1]);
			pat->setsEmissive = true;
			i += 2;
			if (i + 2 < argv.argc() && argv[i][0] >= 48 && argv[i][0] <= 57)
			{
				pat->values.tint[0] = (float)atof(argv[i]);
				pat->values.tint[1] = (float)atof(argv[i + 1]);
				pat->values.tint[2] = (float)atof(argv[i + 2]);
				i += 3;
			}
		}
		else if (!stricmp(argv[i], "full")) { pat->values.fullEmissive = true; i++; }
		else if (!stricmp(argv[i], "surface") && i + 2 < argv.argc())
		{
			pat->values.metallic = (float)atof(argv[i + 1]);
			pat->values.roughness = (float)atof(argv[i + 2]);
			pat->setsSurface = true;
			i += 3;
		}
		else i++;
	}
	rt->ExpandPatterns();
	Printf("rtx_pattern: %s applied\n", pat->glob.GetChars());
}

CCMD(rtx_dumpnames)
{
	FString path = progdir + "rtx/names.txt";
	CreatePath((progdir + "rtx").GetChars());
	FILE* f = fopen(path.GetChars(), "wb");
	if (!f) { Printf("rtx_dumpnames: cannot write %s\n", path.GetChars()); return; }
	extern unsigned RTXDumpTileNames(FILE*);
	unsigned n = RTXDumpTileNames(f);
	fclose(f);
	Printf("rtx_dumpnames: %u names to rtx/names.txt\n", n);
}

CCMD(rtx_dumpcapture)
{
	FString dir = progdir + "rtx";
	CreatePath(dir.GetChars());
	FString path = progdir + "rtx/capture.txt";
	FILE* f = fopen(path.GetChars(), "wb");
	if (!f) { Printf("rtx_dumpcapture: cannot write %s\n", path.GetChars()); return; }
	extern unsigned RTXDumpCapture(FILE*);
	unsigned n = RTXDumpCapture(f);
	fclose(f);
	Printf("rtx_dumpcapture: %u materials to rtx/capture.txt\n", n);
}

CCMD(rtx_inputinfo)
{
	PrintInputInfo();
}

// Written to the log a couple of seconds into every level. Reproducing an
// input fault by hand needs the console, which needs input to reach the game
// in the first place - so the state is recorded without being asked for.
void RTXReportInputOnce()
{
	static int frames = 0;
	if (frames < 0) return;
	if (++frames < 120) return;
	frames = -1;
	Printf("--- input state at level start ---\n");
	PrintInputInfo();
}

CCMD(rtx_unstick)
{
	buttonMap.ResetButtonStates();
	Printf("cleared all held buttons\n");
}

// Called from D_ProcessEvents. Plain Tab belongs to the editor (RT active);
// Shift-Tab falls through to the game so the automap keeps working. While
// edit mode is on, all game input is eaten except console and Escape.
bool RTXEditorEatEvent(const event_t* ev)
{
	if (ev->type != EV_KeyDown && ev->type != EV_KeyUp)
		return false;

	auto device = D3D12RenderDevice::Instance();
	// Tab belongs to the editor whenever the D3D12 backend is up - including
	// while ray tracing is toggled off, so the panel can be reopened to
	// switch back.
	bool rtOn = device != nullptr;

	if (ev->data1 == KEY_TAB && rtOn)
	{
		bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
		if (GetAsyncKeyState(VK_MENU) & 0x8000) return false;	// Alt-Tab is the OS's
		if (!shift) return true;			// plain Tab = editor toggle
		if (!d3d12_rt_editor) return false;	// Shift-Tab -> automap
	}

	if (d3d12_rt_editor)
	{
		// while a UI text field is active, Escape belongs to the UI too
		if ((ev->data1 == KEY_ESCAPE && !sUiWantsKeyboard) || ev->data1 == KEY_GRAVE)
			return false;
		return true;
	}
	return false;
}

// Freezes the texture-animation clock while editing, so animated surfaces
// (fans, blinking signs) hold still and can be hovered/selected.
int RTXEditorFreezeTime(int frametime)
{
	static int frozen = 0;
	static bool wasActive = false;
	bool active = d3d12_rt_editor;
	if (active && !wasActive) frozen = frametime;
	wasActive = active;
	return active ? frozen : frametime;
}

// Maps an animation frame's texture to the animation base so an edit covers
// the entire animation (all frames share one override key).
FString RTXCanonicalMaterialName(const char* name)
{
	if (!name || !name[0]) return FString();
	FTextureID id = TexMan.CheckForTexture(name, ETextureType::Any);
	if (!id.isValid()) return name;

	int index = id.GetIndex();
	for (int back = 1; back <= 64; back++)
	{
		FTextureID probe = FSetTextureID(index - back);
		if (!probe.isValid()) break;
		const auto& ext = GetExtInfo(probe);
		int type = ext.picanm.type();
		int num = ext.picanm.num;
		if (num > 0 && back <= num && (type == PICANM_ANIMTYPE_FWD || type == PICANM_ANIMTYPE_OSC))
		{
			auto base = TexMan.GameTexture(probe);
			if (base) return base->GetName();
		}
	}
	return name;
}

// Human-readable material info: dimensions + source file.
// What a material is called. Duke's tiles carry no name of their own - the
// names are registered as aliases, which only resolve the other way - so the
// reverse map is what can answer this. Animation frames report the base name,
// so a frame of an explosion still says EXPLOSION2 rather than a bare number.
FString RTXMaterialDisplayName(const char* name)
{
	FString out;
	if (!name || !name[0]) return out;
	FTextureID id = TexMan.CheckForTexture(name, ETextureType::Any);
	if (!id.isValid()) return out;
	extern const char* RTXTileName(int texid);
	const char* alias = RTXTileName(id.GetIndex());
	if (alias && alias[0] && strcmp(alias, name) != 0) out = alias;
	return out;
}

FString RTXDescribeMaterial(const char* name)
{
	FString out;
	if (!name || !name[0]) return out;
	FTextureID id = TexMan.CheckForTexture(name, ETextureType::Any);
	if (!id.isValid()) return out;
	auto gtex = TexMan.GameTexture(id);
	if (!gtex) return out;

	out.Format("%dx%d", (int)gtex->GetTexelWidth(), (int)gtex->GetTexelHeight());
	auto ftex = gtex->GetTexture();
	if (ftex && ftex->GetImage())
	{
		int lump = ftex->GetImage()->LumpNum();
		if (lump >= 0)
		{
			const char* full = fileSystem.GetFileFullName(lump, false);
			if (full) out.AppendFormat("   %s", full);
		}
	}
	return out;
}

// edge-triggered key test
// GetAsyncKeyState is global, so without this a Tab pressed in another
// application would toggle the editor. Held keys read as up while unfocused,
// which also means refocusing never fires a press for a key already down.
static bool sInputFocused = true;

static bool KeyPressed(int vk)
{
	// The key's real state is remembered while unfocused too: a button already
	// held when the window gains the focus - the click that activated it - is
	// not a press.
	static bool down[256];
	const bool phys = (GetAsyncKeyState(vk) & 0x8000) != 0;
	bool pressed = sInputFocused && phys && !down[vk & 0xff];
	down[vk & 0xff] = phys;
	return pressed;
}

//==========================================================================
//
// ImGui integration: manual input feed + rendering through the backend's
// command list and shader-visible descriptor heap.
//
//==========================================================================

// A calm dark theme with a single accent, rounded widgets and more air than
// ImGui's stock look, plus a real font: the default ProggyClean bitmap font
// only gets blurrier and blockier when scaled up for a 4K screen. Sizes are
// given at 1080p and scaled once, so everything follows sUiScale.
static void ApplyEditorStyle(float scale)
{
	// Segoe UI ships with every Windows; rasterized at the final pixel size
	// instead of being stretched by FontGlobalScale. Missing -> the default.
	ImGuiIO& io = ImGui::GetIO();
	char path[MAX_PATH];
	UINT n = GetWindowsDirectoryA(path, MAX_PATH);
	bool haveFont = false;
	if (n > 0 && n < MAX_PATH - 24)
	{
		strcat(path, "\\Fonts\\segoeui.ttf");
		if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)
		{
			ImFontConfig cfg;
			cfg.OversampleH = 3;
			haveFont = io.Fonts->AddFontFromFileTTF(path, 17.0f * scale, &cfg) != nullptr;
		}
	}
	if (!haveFont)
	{
		ImFontConfig cfg;
		cfg.SizePixels = 13.0f * scale;
		io.Fonts->AddFontDefault(&cfg);
	}

	ImGuiStyle& s = ImGui::GetStyle();
	s = ImGuiStyle();
	s.WindowPadding = ImVec2(14, 12);
	s.FramePadding = ImVec2(9, 5);
	s.ItemSpacing = ImVec2(9, 7);
	s.ItemInnerSpacing = ImVec2(7, 5);
	s.CellPadding = ImVec2(6, 4);
	s.IndentSpacing = 18;
	s.ScrollbarSize = 13;
	s.GrabMinSize = 12;
	s.WindowBorderSize = 1;
	s.ChildBorderSize = 1;
	s.PopupBorderSize = 1;
	s.FrameBorderSize = 1;
	s.TabBorderSize = 0;
	s.TabBarBorderSize = 2;
	s.WindowRounding = 0;       // the panel is pinned to the screen edge
	s.ChildRounding = 6;
	s.PopupRounding = 6;
	s.FrameRounding = 5;
	s.GrabRounding = 4;
	s.ScrollbarRounding = 7;
	s.TabRounding = 6;
	s.SeparatorTextBorderSize = 2;
	s.SeparatorTextPadding = ImVec2(12, 6);
	s.ScaleAllSizes(scale);

	auto rgb = [](int hex, float a = 1.0f) {
		return ImVec4(((hex >> 16) & 255) / 255.0f, ((hex >> 8) & 255) / 255.0f, (hex & 255) / 255.0f, a);
	};
	const ImVec4 accent = rgb(0x4a90e2), accentHi = rgb(0x6aa6ee), accentLo = rgb(0x3a78c4);
	ImVec4* c = s.Colors;
	c[ImGuiCol_Text]                 = rgb(0xe6e8ec);
	c[ImGuiCol_TextDisabled]         = rgb(0x8a919c);
	c[ImGuiCol_WindowBg]             = rgb(0x17191d, 0.96f);
	c[ImGuiCol_ChildBg]              = rgb(0x1d2025, 0.80f);
	c[ImGuiCol_PopupBg]              = rgb(0x1d2025, 0.98f);
	c[ImGuiCol_Border]               = rgb(0x30343b);
	c[ImGuiCol_BorderShadow]         = rgb(0x000000, 0.0f);
	c[ImGuiCol_FrameBg]              = rgb(0x24272d);
	c[ImGuiCol_FrameBgHovered]       = rgb(0x2d3138);
	c[ImGuiCol_FrameBgActive]        = rgb(0x343943);
	c[ImGuiCol_TitleBg]              = rgb(0x17191d);
	c[ImGuiCol_TitleBgActive]        = rgb(0x1d2025);
	c[ImGuiCol_TitleBgCollapsed]     = rgb(0x17191d);
	c[ImGuiCol_MenuBarBg]            = rgb(0x1d2025);
	c[ImGuiCol_ScrollbarBg]          = rgb(0x17191d, 0.0f);
	c[ImGuiCol_ScrollbarGrab]        = rgb(0x3a3f47);
	c[ImGuiCol_ScrollbarGrabHovered] = rgb(0x4a505a);
	c[ImGuiCol_ScrollbarGrabActive]  = rgb(0x5a616c);
	c[ImGuiCol_CheckMark]            = accentHi;
	c[ImGuiCol_SliderGrab]           = accent;
	c[ImGuiCol_SliderGrabActive]     = accentHi;
	c[ImGuiCol_Button]               = rgb(0x2c3037);
	c[ImGuiCol_ButtonHovered]        = rgb(0x383d46);
	c[ImGuiCol_ButtonActive]         = accentLo;
	c[ImGuiCol_Header]               = rgb(0x4a90e2, 0.22f);
	c[ImGuiCol_HeaderHovered]        = rgb(0x4a90e2, 0.32f);
	c[ImGuiCol_HeaderActive]         = rgb(0x4a90e2, 0.45f);
	c[ImGuiCol_Separator]            = rgb(0x30343b);
	c[ImGuiCol_SeparatorHovered]     = accentLo;
	c[ImGuiCol_SeparatorActive]      = accent;
	c[ImGuiCol_ResizeGrip]           = rgb(0x4a90e2, 0.0f);
	c[ImGuiCol_ResizeGripHovered]    = rgb(0x4a90e2, 0.5f);
	c[ImGuiCol_ResizeGripActive]     = accent;
	// Tabs: unselected sit back as quiet grey, the selected one is the accent
	// and runs into the bar line under the row, so it reads as "this page".
	// The panel is rarely ImGui-focused (NoBringToFrontOnFocus), so the
	// dimmed variants must look the same as the focused ones.
	c[ImGuiCol_Tab]                  = rgb(0x24272d);
	c[ImGuiCol_TabHovered]           = rgb(0x353a43);
	c[ImGuiCol_TabSelected]          = accentLo;
	c[ImGuiCol_TabSelectedOverline]  = accentHi;
	c[ImGuiCol_TabDimmed]            = c[ImGuiCol_Tab];
	c[ImGuiCol_TabDimmedSelected]    = c[ImGuiCol_TabSelected];
	c[ImGuiCol_TabDimmedSelectedOverline] = c[ImGuiCol_TabSelectedOverline];
	c[ImGuiCol_PlotLines]            = rgb(0x9aa3ae);
	c[ImGuiCol_PlotLinesHovered]     = accentHi;
	c[ImGuiCol_PlotHistogram]        = accent;
	c[ImGuiCol_PlotHistogramHovered] = accentHi;
	c[ImGuiCol_TableHeaderBg]        = rgb(0x24272d);
	c[ImGuiCol_TableBorderStrong]    = rgb(0x30343b);
	c[ImGuiCol_TableBorderLight]     = rgb(0x262a30);
	c[ImGuiCol_TableRowBg]           = rgb(0x000000, 0.0f);
	c[ImGuiCol_TableRowBgAlt]        = rgb(0xffffff, 0.03f);
	c[ImGuiCol_TextSelectedBg]       = rgb(0x4a90e2, 0.35f);
	c[ImGuiCol_DragDropTarget]       = accentHi;
	c[ImGuiCol_NavHighlight]         = accent;
	c[ImGuiCol_NavWindowingHighlight] = rgb(0xffffff, 0.7f);
	c[ImGuiCol_NavWindowingDimBg]    = rgb(0x000000, 0.4f);
	c[ImGuiCol_ModalWindowDimBg]     = rgb(0x000000, 0.5f);
}

static void EnsureImGui(D3D12RenderDevice* device)
{
	if (sImGuiInit) return;
	sImGuiInit = true;

	ImGui::CreateContext();
	ImGuiIO& io = ImGui::GetIO();
	io.IniFilename = nullptr;

	// HiDPI: scale the UI with the output resolution (1.0 at 1080p)
	sUiScale = (std::max)(1.0f, device->GetSwapHeight() / 1080.0f);
	ApplyEditorStyle(sUiScale);

	int fontSlot = device->AllocSrvSlot();
	ImGui_ImplDX12_Init(device->GetDevice(), 2, DXGI_FORMAT_R8G8B8A8_UNORM,
		device->GetGpuSrvHeap(), device->GpuHeapCpuHandle(fontSlot), device->GpuHeapGpuHandle(fontSlot));
}

// Sections are laid out as tabs rather than stacked headers, so each one gets
// the full height of the panel and nothing has to be scrolled past to reach
// what is below it. Consecutive sections naming the same tab share it.
static const char* sTabOpen = nullptr;
static bool sTabVisible = false;

// Which panel sections are open, and which tab was showing, kept across
// selections and sessions (rtx/editor_ui.txt). ImGui keeps a header's state
// only in memory, and the Standard Surface layers were re-opened or closed
// on every new selection.
static std::map<std::string, bool> sUiOpen;
static std::string sUiTab;
static bool sUiLoaded = false;

static void SaveUiState()
{
	FString path = progdir + "rtx/editor_ui.txt";
	if (FILE* f = fopen(path.GetChars(), "w"))
	{
		if (!sUiTab.empty()) fprintf(f, "tab %s\n", sUiTab.c_str());
		for (const auto& kv : sUiOpen) fprintf(f, "open %d %s\n", kv.second ? 1 : 0, kv.first.c_str());
		fclose(f);
	}
}

static void LoadUiState()
{
	if (sUiLoaded) return;
	sUiLoaded = true;
	FString path = progdir + "rtx/editor_ui.txt";
	FILE* f = fopen(path.GetChars(), "r");
	if (!f) return;
	char line[512];
	while (fgets(line, sizeof line, f))
	{
		line[strcspn(line, "\r\n")] = 0;
		int v;
		char name[480];
		if (sscanf(line, "open %d %479[^\n]", &v, name) == 2) sUiOpen[name] = v != 0;
		else if (!strncmp(line, "tab ", 4)) sUiTab = line + 4;
	}
	fclose(f);
}

//---------------------------------------------------------------------------
//
// Material presets. Each is a whole surface written as Standard Surface
// key=value pairs (the materials.txt form) plus three of this renderer's own:
// puddles, emission and emission_full. Applying one puts every surface value
// back to its default first. Only the Lights set emission; the rest leave it
// alone, so a lamp given a finish keeps its light.
//
// tools/material_editor.py reads this table from here, so the web editor
// offers exactly the same presets. Keep every entry on one line.
//
//---------------------------------------------------------------------------

struct RTXPreset { const char* group; const char* name; const char* note; const char* values; };
static const RTXPreset kRTXPresets[] =
{
	{ "Reflective", "Mirror", "a perfect mirror, no colour of its own", "specular=1 specular_roughness=0 fresnel=0" },
	{ "Reflective", "Chrome", "metal, sharp", "metalness=1 specular=1 specular_roughness=0.05 base_color=0.55,0.56,0.55 specular_color=0.55,0.56,0.55" },
	{ "Reflective", "Polished metal", "metal, soft highlights", "metalness=1 specular=1 specular_roughness=0.25" },
	{ "Reflective", "Gloss paint", "the texture under a clear coat", "specular=1 specular_roughness=0.2 coat=0.5 coat_roughness=0.05" },
	{ "Reflective", "Satin", "soft sheen", "specular=1 specular_roughness=0.45" },
	{ "Reflective", "Glossy", "plastic-like, sharp highlights", "specular=1 specular_roughness=0.1" },
	{ "Reflective", "Wet", "darker, under a thin water film", "specular=1 specular_roughness=0.05 specular_IOR=1.33 coat=0.6 coat_roughness=0.02 coat_affect_color=0.4" },
	{ "Reflective", "Matte", "no reflection", "" },
	{ "Glass & liquid", "Window pane", "see-through: needs a room behind it, or it shows the sky", "specular=1 specular_roughness=0 transmission=1 thin_walled=1" },
	{ "Glass & liquid", "Dark glass", "for solid walls: black, reflective, nothing seen through it", "specular=1 specular_roughness=0 base_color=0.04,0.05,0.06" },
	{ "Glass & liquid", "Frosted glass", "blurred, lets light through", "specular=1 specular_roughness=0.35 transmission=1 transmission_extra_roughness=0.3 thin_walled=1" },
	{ "Glass & liquid", "Screen glass", "glossy over the picture", "specular=1 specular_roughness=0.02 specular_IOR=1.52" },
	{ "Glass & liquid", "Water / puddle", "flat floor water", "specular=1 specular_roughness=0.02 specular_IOR=1.33 coat=0.6 coat_roughness=0.01 coat_IOR=1.33 puddles=1" },
	{ "Glass & liquid", "Ice", "smooth", "specular=1 specular_roughness=0.05 specular_IOR=1.31" },
	{ "Glass & liquid", "Soap film", "rainbow film", "specular=1 specular_roughness=0.05 thin_film_thickness=450 thin_film_IOR=1.33" },
	{ "Metals", "Steel", "", "metalness=1 specular=1 specular_roughness=0.35 base_color=0.56,0.57,0.58 specular_color=0.56,0.57,0.58" },
	{ "Metals", "Brushed steel", "stretched highlights", "metalness=1 specular=1 specular_roughness=0.5 specular_anisotropy=0.7 base_color=0.56,0.57,0.58 specular_color=0.56,0.57,0.58" },
	{ "Metals", "Aluminium", "", "metalness=1 specular=1 specular_roughness=0.3 base_color=0.91,0.92,0.92 specular_color=0.91,0.92,0.92" },
	{ "Metals", "Silver", "", "metalness=1 specular=1 specular_roughness=0.15 base_color=0.97,0.96,0.91 specular_color=0.97,0.96,0.91" },
	{ "Metals", "Copper", "", "metalness=1 specular=1 specular_roughness=0.3 base_color=0.95,0.64,0.54 specular_color=0.95,0.64,0.54" },
	{ "Metals", "Brass", "", "metalness=1 specular=1 specular_roughness=0.3 base_color=0.91,0.78,0.42 specular_color=0.91,0.78,0.42" },
	{ "Metals", "Gold", "", "metalness=1 specular=1 specular_roughness=0.2 base_color=1,0.78,0.34 specular_color=1,0.78,0.34" },
	{ "Metals", "Rusty iron", "", "metalness=0.4 specular=1 specular_roughness=0.85 diffuse_roughness=0.7 specular_color=0.53,0.51,0.49" },
	{ "Metals", "Car paint", "metal flake under a clear coat", "metalness=0.6 specular=1 specular_roughness=0.4 coat=1 coat_roughness=0.02" },
	{ "Building", "Concrete", "", "specular=1 specular_roughness=0.85 diffuse_roughness=0.7" },
	{ "Building", "Polished concrete", "", "specular=1 specular_roughness=0.25 diffuse_roughness=0.1" },
	{ "Building", "Brick", "", "specular=1 specular_roughness=0.85 diffuse_roughness=0.8" },
	{ "Building", "Glazed tiles", "", "specular=1 specular_roughness=0.08 specular_IOR=1.55" },
	{ "Building", "Marble", "polished", "specular=1 specular_roughness=0.08 specular_IOR=1.49 subsurface=0.3" },
	{ "Building", "Granite", "polished", "specular=1 specular_roughness=0.12 specular_IOR=1.55" },
	{ "Building", "Plaster / matte paint", "", "specular=1 specular_roughness=0.9 diffuse_roughness=0.5" },
	{ "Building", "Rock / stone", "", "specular=1 specular_roughness=0.8 specular_IOR=1.55 diffuse_roughness=0.8" },
	{ "Wood", "Raw wood", "unfinished, dry", "specular=1 specular_roughness=0.75 specular_IOR=1.53 diffuse_roughness=0.5" },
	{ "Wood", "Sanded pine", "light, soft sheen", "specular=1 specular_roughness=0.6 specular_IOR=1.53 diffuse_roughness=0.4" },
	{ "Wood", "Oiled oak", "satin, oil in the grain", "specular=1 specular_roughness=0.45 specular_IOR=1.53 diffuse_roughness=0.3 coat=0.3 coat_roughness=0.3" },
	{ "Wood", "Varnished oak", "clear coat over the grain", "specular=1 specular_roughness=0.6 specular_IOR=1.53 diffuse_roughness=0.3 coat=0.8 coat_roughness=0.05 coat_affect_color=0.4" },
	{ "Wood", "Lacquered walnut", "piano finish, mirror coat", "specular=1 specular_roughness=0.4 specular_IOR=1.53 coat=1 coat_roughness=0.01 coat_affect_color=0.5" },
	{ "Wood", "Parquet floor", "sealed, worn gloss", "specular=1 specular_roughness=0.5 specular_IOR=1.53 coat=0.6 coat_roughness=0.15 coat_affect_color=0.3" },
	{ "Wood", "Painted wood", "paint over grain, semi-gloss", "specular=1 specular_roughness=0.35 coat=0.3 coat_roughness=0.1" },
	{ "Wood", "Weathered planks", "grey, dry, splintered", "specular=0.5 specular_roughness=0.95 diffuse_roughness=0.9" },
	{ "Wood", "Plywood / chipboard", "flat, dull", "specular=1 specular_roughness=0.85 specular_IOR=1.53 diffuse_roughness=0.6" },
	{ "Wood", "Wet wood", "dark, thin water film", "specular=1 specular_roughness=0.3 specular_IOR=1.53 coat=0.7 coat_roughness=0.03 coat_affect_color=0.6" },
	{ "Wood", "Charred wood", "black, cracked, matte", "specular=0.3 specular_roughness=0.95 diffuse_roughness=1" },
	{ "Ground", "Asphalt", "dry", "specular=1 specular_roughness=0.9 diffuse_roughness=0.6" },
	{ "Ground", "Wet asphalt", "", "specular=1 specular_roughness=0.35 diffuse_roughness=0.3 coat=0.8 coat_roughness=0.02" },
	{ "Ground", "Sand / dirt", "", "specular=1 specular_roughness=0.95 diffuse_roughness=1" },
	{ "Ground", "Mud", "wet", "specular=1 specular_roughness=0.4 specular_IOR=1.4 diffuse_roughness=0.4 coat=0.6 coat_roughness=0.05" },
	{ "Ground", "Grass / leaves", "", "specular=1 specular_roughness=0.7 specular_IOR=1.45 diffuse_roughness=0.3 sheen=0.3 sheen_roughness=0.4 subsurface=0.25" },
	{ "Ground", "Snow", "", "specular=1 specular_roughness=0.6 specular_IOR=1.31 diffuse_roughness=0.4 subsurface=0.6" },
	{ "Fabric & organic", "Carpet", "", "specular=1 specular_roughness=0.95 diffuse_roughness=0.9 sheen=0.8 sheen_roughness=0.5" },
	{ "Fabric & organic", "Velvet", "sheen at the edges", "specular_roughness=0.9 diffuse_roughness=0.9 sheen=1 sheen_roughness=0.3" },
	{ "Fabric & organic", "Leather", "", "specular=1 specular_roughness=0.55 diffuse_roughness=0.4 sheen=0.2 sheen_roughness=0.5" },
	{ "Fabric & organic", "Skin", "light under the surface", "specular=0.5 specular_roughness=0.45 specular_IOR=1.4 subsurface=1 subsurface_color=1,0.75,0.65 subsurface_radius=1.6,0.6,0.4" },
	{ "Fabric & organic", "Rubber", "", "specular=1 specular_roughness=0.8 specular_IOR=1.52" },
	{ "Fabric & organic", "Plastic, matte", "", "specular=1 specular_roughness=0.6 specular_IOR=1.46" },
	{ "Fabric & organic", "Plastic, glossy", "", "specular=1 specular_roughness=0.15 specular_IOR=1.46" },
	{ "Fabric & organic", "Paper / cardboard", "", "specular=1 specular_roughness=0.85 diffuse_roughness=0.6 subsurface=0.2" },
	{ "Lights", "Lamp", "the whole surface glows", "emission=5 emission_full=1" },
	{ "Lights", "Screen", "lights the room with its picture", "emission=1 emission_full=1 specular=1 specular_roughness=0.02 specular_IOR=1.52" },
	{ "Lights", "Neon sign", "only the bright parts glow, strongly", "emission=20 emission_full=0" },
	{ "Lights", "Fire", "the bright parts glow, warm", "emission=8 emission_full=0" },
	{ "Lights", "Light off", "gives no light", "emission=0" },
};

struct RTXPresetEntry { const char* group; FString name, note, values; ImU32 swatch; float rough, shine; };
static std::vector<RTXPresetEntry> sUserPresets;
static bool sUserPresetsLoaded = false;
static std::vector<RTXPresetEntry> sAllPresets;

static void ApplyPresetValues(RTXMaterialOverride* ov, const char* values)
{
	static const RTXMaterialOverride defaults;
	RTXCopySurfaceGroup(*ov, defaults);
	ov->puddles = 0;
	ov->hasPBR = true;
	RTXParseStandardSurface(*ov, values);		// emission= sets the emission too
	if (const char* f = strstr(values, "emission_full=")) ov->fullEmissive = atof(f + 14) > 0.5;
	if (const char* f = strstr(values, "puddles=")) ov->puddles = (float)atof(f + 8);
}

static FString PresetValuesOf(const RTXMaterialOverride& ov)
{
	FString out = ov.hasPBR ? RTXFormatStandardSurface(ov) : FString();
	auto add = [&](const char* fmt, auto... a) { if (out.Len()) out += " "; out.AppendFormat(fmt, a...); };
	if (ov.puddles > 0) add("puddles=%g", ov.puddles);
	if (ov.hasEmissive)
	{
		add("emission=%g emission_full=%d", ov.emissiveScale, ov.fullEmissive ? 1 : 0);
		if (ov.tint[0] != 1 || ov.tint[1] != 1 || ov.tint[2] != 1) add("emission_color=%g,%g,%g", ov.tint[0], ov.tint[1], ov.tint[2]);
	}
	return out;
}

static RTXPresetEntry MakePresetEntry(const char* group, const char* name, const char* note, const char* values)
{
	RTXPresetEntry e{ group, name, note, values, 0, 1, 0 };
	RTXMaterialOverride o;
	ApplyPresetValues(&o, values);
	float c[3];
	const bool metal = o.metallic > 0.5f;
	// a metal keeping the texture's colour (base_color white) reads as plain steel grey
	const bool white = o.baseColor[0] >= 0.99f && o.baseColor[1] >= 0.99f && o.baseColor[2] >= 0.99f;
	for (int i = 0; i < 3; i++) c[i] = metal ? (white ? 0.62f : o.baseColor[i]) : 0.55f * o.baseColor[i];
	if (o.transmission > 0.5f) { c[0] = 0.45f; c[1] = 0.62f; c[2] = 0.72f; }
	if (o.hasEmissive && o.emissiveScale > 0) { c[0] = 1.0f; c[1] = 0.85f; c[2] = 0.45f; }
	if (!strcmp(group, "Wood")) { c[0] *= 1.25f; c[1] *= 0.85f; c[2] *= 0.5f; }
	e.swatch = IM_COL32((int)(255 * (std::min)(c[0], 1.0f)), (int)(255 * (std::min)(c[1], 1.0f)), (int)(255 * (std::min)(c[2], 1.0f)), 255);
	e.rough = o.roughness;
	e.shine = (std::min)(1.0f, o.reflection * (o.fresnel < 0.5f || metal ? 1.0f : 0.6f) + o.coat * 0.4f) * (1.0f - 0.7f * o.roughness);
	return e;
}

static FString UserPresetsPath() { return progdir + "rtx/presets.txt"; }

static void LoadUserPresets()
{
	if (sUserPresetsLoaded) return;
	sUserPresetsLoaded = true;
	sAllPresets.clear();
	sUserPresets.clear();
	FILE* f = fopen(UserPresetsPath().GetChars(), "r");
	if (!f) return;
	char line[1024], name[128];
	while (fgets(line, sizeof line, f))
	{
		if (sscanf(line, "preset \"%127[^\"]\"", name) != 1) continue;
		const char* q = strchr(line, '"');
		q = q ? strchr(q + 1, '"') : nullptr;
		if (!q) continue;
		FString values = q + 1;
		values.StripLeftRight();
		sUserPresets.push_back(MakePresetEntry("Mine", name, "saved by you", values.GetChars()));
	}
	fclose(f);
}

static void AddUserPreset(const char* name, const FString& values)
{
	LoadUserPresets();
	sUserPresets.erase(std::remove_if(sUserPresets.begin(), sUserPresets.end(),
		[&](const RTXPresetEntry& e) { return e.name.Compare(name) == 0; }), sUserPresets.end());
	sUserPresets.push_back(MakePresetEntry("Mine", name, "saved by you", values.GetChars()));
	CreatePath((progdir + "rtx").GetChars());
	if (FILE* f = fopen(UserPresetsPath().GetChars(), "w"))
	{
		fprintf(f, "// your material presets: preset \"<name>\" <Standard Surface key=value ...> [puddles= emission= emission_full=]\n");
		for (const auto& e : sUserPresets) fprintf(f, "preset \"%s\" %s\n", e.name.GetChars(), e.values.GetChars());
		fclose(f);
	}
	sAllPresets.clear();
	Printf("RTX edit: saved preset \"%s\" to rtx/presets.txt\n", name);
}

static const std::vector<RTXPresetEntry>& AllPresets();

static bool FindPreset(const char* name, FString& values)
{
	LoadUserPresets();
	for (const auto& p : AllPresets())
		if (p.name.CompareNoCase(name) == 0) { values = p.values; return true; }
	return false;
}

static const std::vector<RTXPresetEntry>& AllPresets()
{
	if (sAllPresets.empty())
	{
		for (const auto& p : kRTXPresets) sAllPresets.push_back(MakePresetEntry(p.group, p.name, p.note, p.values));
		for (const auto& p : sUserPresets) sAllPresets.push_back(p);
	}
	return sAllPresets;
}

// The preset under the pointer, shown on the selection without an undo step.
static int sPreviewIdx = -1;
static RTXOverrideSnapshot sPreviewSnap;
static std::vector<std::string> sPreviewKeys;
static bool sPresetSeen = false;		// the preset list was drawn this frame

static void EndPresetPreview(D3D12Raytracer* rt)
{
	if (sPreviewIdx < 0) return;
	if (rt) rt->Restore(sPreviewSnap);
	sPreviewIdx = -1;
	sPreviewKeys.clear();
}
// A collapsing header that stays as the user left it. forceOpen opens it
// (never closes it) - used when a newly selected material uses that layer.
static bool RTXHeader(const char* label, bool defaultOpen, bool forceOpen = false)
{
	LoadUiState();
	auto it = sUiOpen.find(label);
	bool state = it != sUiOpen.end() ? it->second : defaultOpen;
	if (forceOpen) state = true;
	ImGui::SetNextItemOpen(state, ImGuiCond_Always);
	const bool now = ImGui::CollapsingHeader(label);
	if (it == sUiOpen.end() || it->second != now)
	{
		sUiOpen[label] = now;
		SaveUiState();
	}
	return now;
}

static bool RTXBeginSection(const char* tab, const char* title)
{
	LoadUiState();
	// The tab that was showing last time comes back once, at start.
	static bool tabRestored = false;
	if (!tabRestored && !sUiTab.empty() && !sTabWanted)
	{
		static std::string keep;
		keep = sUiTab;
		sTabWanted = keep.c_str();
	}
	tabRestored = true;
	if (!sTabOpen || strcmp(sTabOpen, tab) != 0)
	{
		if (sTabOpen && sTabVisible) ImGui::EndTabItem();
		sTabOpen = tab;
		const bool wanted = sTabWanted && !strcmp(sTabWanted, tab);
		if (wanted) sTabWanted = nullptr;
		sTabVisible = ImGui::BeginTabItem(tab, nullptr, wanted ? ImGuiTabItemFlags_SetSelected : 0);
		if (sTabVisible && sUiTab != tab)
		{
			sUiTab = tab;
			SaveUiState();
		}
	}
	if (!sTabVisible) return false;
	ImGui::SeparatorText(title);
	return true;
}

#define RTX_TAB(tab, title) if (RTXBeginSection(tab, title))

static void BuildEditorUI(D3D12RenderDevice* device, D3D12Raytracer* rt)
{
	// While a measurement point is being chosen the panel gets out of the way
	// entirely: it covers the right of the screen, so any point behind it was
	// simply unreachable. Only a hint is drawn, and the whole view is
	// clickable.
	if (rt && rt->ProbePickArmed())
	{
		const float sw2 = (float)device->GetSwapWidth();
		ImGui::SetNextWindowPos(ImVec2(sw2 * 0.5f, 24.0f * sUiScale),
			ImGuiCond_Always, ImVec2(0.5f, 0.0f));
		ImGui::Begin("##probehint", nullptr,
			ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
			ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize |
			ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
		ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.36f, 1.0f),
			"click a point to measure it     Esc or right-click: cancel");
		ImGui::End();
		return;
	}

	// Pinned to the right edge, full height, not movable and not resizable.
	// A panel that can be dragged gets dragged - usually half off the screen,
	// or over the thing being looked at - and it has to be put back before any
	// work can continue. Always is set rather than FirstUseEver so a resolution
	// change re-docks it instead of leaving it stranded.
	const float w = 600.0f * sUiScale;
	const float sw = (float)device->GetSwapWidth(), sh = (float)device->GetSwapHeight();
	ImGui::SetNextWindowPos(ImVec2(sw - w, 0.0f), ImGuiCond_Always);
	ImGui::SetNextWindowSize(ImVec2(w, sh), ImGuiCond_Always);
	ImGui::Begin("RTX Editor", nullptr,
		ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
		ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar |
		ImGuiWindowFlags_NoBringToFrontOnFocus);
	ImGui::TextDisabled("Tab: exit editor   Shift-Tab: automap   F6: denoiser");
	sTabOpen = nullptr; sTabVisible = false;

	// Live capture counts. Lighting must not depend on where the camera
	// points, so if these move while only the view changes, the scene capture
	// is view-dependent and that is the bug - not the shading.
	if (device->RTActive())
	{
		auto rtStats = device->GetRaytracer();
		ImGui::TextDisabled("captured %u tris   %u emissive   %u light nodes",
			rtStats->CapturedTriangles(), rtStats->EmissiveTriangles(), rtStats->LightNodes());
	}


	// A/B against the stock renderer. Everything below needs the path tracer,
	// so when it is off the rest of the panel is greyed out - but this toggle
	// stays live so the way back is always one click away.
	bool rtOn = device->RTActive();
	{
		bool useRT = d3d12_rt;
		if (ImGui::Checkbox("ray traced renderer", &useRT)) d3d12_rt = useRT;
		ImGui::SameLine();
		ImGui::TextDisabled(useRT ? "(uncheck for original)" : "-- ORIGINAL RENDERER --");
	}
	if (!rtOn)
	{
		ImGui::Separator();
		ImGui::TextWrapped("Original Build renderer active. Re-check the box above to "
			"return to the ray traced renderer.");
		ImGui::End();
		return;
	}
	ImGui::Separator();

	// Below the renderer toggle, so that toggle is not caught between the tab
	// bar and its first tab - ImGui draws anything there on top of the bar.
	// It also keeps the early return above from ending the window with a tab
	// bar still open.
	ImGui::BeginTabBar("rtxtabs", ImGuiTabBarFlags_None);

	RTX_TAB("Scene", "Environment")
	{
		// These five are kept per level (rtx/levels.txt): a dark city at night
		// and a lit station want different amounts of sky and bounce light.
		{
			extern const char* RTXCurrentMapLabel();
			const char* lvl = RTXCurrentMapLabel();
			FString head;
			head.Format("THIS LEVEL ONLY: %s", lvl && lvl[0] ? lvl : "(no level)");
			ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.85f, 1.0f, 1.0f));
			ImGui::SeparatorText(head.GetChars());
			ImGui::PopStyleColor();
			ImGui::TextDisabled("everything down to ALL LEVELS is kept per level (rtx/levels.txt)");
		}
		float v = d3d12_rt_sky;
		if (ImGui::SliderFloat("IBL / dome light  [level]", &v, 0.0f, 8.0f, "%.2f")) d3d12_rt_sky = v;
		v = d3d12_rt_hdri_scale;
		if (ImGui::SliderFloat("HDRI scale  [level]", &v, 0.0f, 100.0f, "%.2f", ImGuiSliderFlags_Logarithmic)) d3d12_rt_hdri_scale = v;
		{
			bool hdri = d3d12_rt_sky_hdri;
			if (ImGui::Checkbox("HDRI background  [level]", &hdri)) d3d12_rt_sky_hdri = hdri;
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("show the HDRI photograph where it matches this level's sky;\noff = the game's own sky picture");
		}
		{
			bool on = d3d12_rt_sky_light_on;
			if (ImGui::Checkbox("override sky light  [level]", &on)) d3d12_rt_sky_light_on = on;
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("light from the sky as one colour x strength instead of the background picture.\n"
					"the background still looks the same; only the light it throws changes.\n"
					"for levels whose sky picture is wrong or black");
			if (on)
			{
				float col[3] = { d3d12_rt_sky_light_r, d3d12_rt_sky_light_g, d3d12_rt_sky_light_b };
				if (ImGui::ColorEdit3("sky light colour  [level]", col))
				{
					d3d12_rt_sky_light_r = col[0];
					d3d12_rt_sky_light_g = col[1];
					d3d12_rt_sky_light_b = col[2];
				}
				float st = d3d12_rt_sky_light;
				if (ImGui::SliderFloat("sky light strength  [level]", &st, 0.0f, 20.0f, "%.3f", ImGuiSliderFlags_Logarithmic)) d3d12_rt_sky_light = st;
			}
		}
		v = d3d12_rt_ambient;
		if (ImGui::SliderFloat("ambient (legacy shade)  [level]", &v, 0.0f, 1.0f, "%.2f")) d3d12_rt_ambient = v;
		{
			float giBoost = d3d12_rt_gi_boost;
			if (ImGui::SliderFloat("GI strength  [level]", &giBoost, 0.0f, 100.0f, "%.2fx",
					ImGuiSliderFlags_Logarithmic))
				d3d12_rt_gi_boost = giBoost;
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("multiplies light that bounced at least once.\n"
					"1.00x is what the path tracer computes - physically right.\n"
					"this is a look control, not ambient: it scales light that was\n"
					"really traced, so a corner nothing reaches stays black.\n"
					"(cvar d3d12_rt_gi_boost)");
		}
		v = d3d12_rt_exposure;
		if (ImGui::SliderFloat("exposure  [level]", &v, 0.1f, 4.0f, "%.2f")) d3d12_rt_exposure = v;
		ImGui::SeparatorText("ALL LEVELS");
		v = d3d12_rt_emissive;
		if (ImGui::SliderFloat("global emissive", &v, 1.0f, 500.0f, "%.0f", ImGuiSliderFlags_Logarithmic)) d3d12_rt_emissive = v;
		v = d3d12_rt_sprite_emissive;
		if (ImGui::SliderFloat("explosion / fire", &v, 0.0f, 4000.0f, "%.0f", ImGuiSliderFlags_Logarithmic)) d3d12_rt_sprite_emissive = v;
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("how brightly explosions, fire and burning debris light the scene\n"
				"(cvar d3d12_rt_sprite_emissive; applies immediately)");
		ImGui::SetNextItemWidth(110 * sUiScale);
		if (ImGui::InputFloat("explosion / fire (exact)##spriteInput", &v, 0.0f, 0.0f, "%.0f"))
			d3d12_rt_sprite_emissive = (std::max)(0.0f, v);
		int bounces = d3d12_rt_bounces;
		if (ImGui::SliderInt("GI bounces", &bounces, 0, 8)) d3d12_rt_bounces = bounces;
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("how many times light bounces after the first hit (0 = direct light only).\neach bounce costs roughly another trace of the frame");
		// Samples per frame: with the denoiser on, every frame is traced from
		// scratch, so this is the main control over how much residual noise
		// it has to invent its way out of.
		int ls = d3d12_rt_light_samples;
		if (ImGui::SliderInt("light samples", &ls, 1, 32)) d3d12_rt_light_samples = ls;
		int ss = d3d12_rt_sky_samples;
		if (ImGui::SliderInt("sky samples", &ss, 1, 32)) d3d12_rt_sky_samples = ss;
		v = d3d12_rt_clamp;
		if (ImGui::SliderFloat("firefly clamp", &v, 0.0f, 100.0f, "%.1f", ImGuiSliderFlags_Logarithmic)) d3d12_rt_clamp = v;
		if (ImGui::IsItemHovered()) ImGui::SetTooltip("caps single-sample spikes (0 = off)");
		// The DLSS mode, i.e. what resolution is traced before Ray Reconstruction
		// rebuilds the full-size image. Same numbering as d3d12_rt_dlss.
		static const char* dlssModes[] = { "off (accumulate)", "Quality (67%)", "Balanced (58%)",
			"Performance (50%)", "Ultra Performance (33%)", "DLAA (100%, no upscale)" };
		int dlssMode = std::clamp((int)d3d12_rt_dlss, 0, 5);
		if (ImGui::Combo("DLSS Ray Reconstruction", &dlssMode, dlssModes, 6)) d3d12_rt_dlss = dlssMode;
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("the share of the screen resolution that is path traced each frame;\n"
				"Ray Reconstruction denoises it and rebuilds the full size. F6 toggles it.");
		static const char* autoModes[] = { "nothing (manual only)", "sprites only", "sprites + world" };
		int autoEm = d3d12_rt_auto_emissive;
		if (autoEm < 0 || autoEm > 2) autoEm = 2;
		if (ImGui::Combo("auto-detect lights", &autoEm, autoModes, 3)) d3d12_rt_auto_emissive = autoEm;
		bool displaceOn = d3d12_rt_displace;
		if (ImGui::Checkbox("displacement", &displaceOn)) d3d12_rt_displace = displaceOn;
		ImGui::SameLine();
		float detailDefault = d3d12_rt_displace_detail;
		ImGui::SetNextItemWidth(160 * sUiScale);
		if (ImGui::SliderFloat("default detail", &detailDefault, 2.0f, 16.0f, "%.1f units")) d3d12_rt_displace_detail = detailDefault;
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("triangle size of displaced surfaces that do not set their own; smaller = finer, more triangles");
		// The game's own texture filter (Options > Display > Texture filter mode),
		// which the path tracer follows: pixel by pixel like the original, or
		// smooth - the High Resolution Pack looks best smooth.
		{
			static const int filterValues[] = { 0, 4 };
			static const char* filterNames[] = { "pixelated (original look)", "smooth (best with the HD pack)" };
			int filter = (gl_texture_filter == 0 || gl_texture_filter == 1 || gl_texture_filter == 5 || gl_texture_filter == 6) ? 0 : 1;
			ImGui::SetNextItemWidth(260 * sUiScale);
			if (ImGui::Combo("texture filtering", &filter, filterNames, 2)) gl_texture_filter = filterValues[filter];
			float rainSpeed = d3d12_rt_rain_speed;
			ImGui::SetNextItemWidth(260 * sUiScale);
			if (ImGui::SliderFloat("rain ripple speed", &rainSpeed, 0.05f, 1.5f, "%.2f")) d3d12_rt_rain_speed = rainSpeed;
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("how fast the raindrop rings spread and new drops land (all rain surfaces)");
			bool flash = d3d12_rt_flashlight;
			if (ImGui::Checkbox("flashlight", &flash)) d3d12_rt_flashlight = flash;
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("a torch just below Duke's eyes; console: rtx_flashlight toggles it\n(bind a key: bind f rtx_flashlight)");
			if (flash)
			{
				float power = d3d12_rt_flashlight_power, cone = d3d12_rt_flashlight_cone;
				ImGui::SetNextItemWidth(260 * sUiScale);
				if (ImGui::SliderFloat("flashlight power", &power, 10000.0f, 5000000.0f, "%.0f", ImGuiSliderFlags_Logarithmic)) d3d12_rt_flashlight_power = power;
				ImGui::SetNextItemWidth(260 * sUiScale);
				if (ImGui::SliderFloat("flashlight cone", &cone, 5.0f, 70.0f, "%.0f deg")) d3d12_rt_flashlight_cone = cone;
			}
			bool body = d3d12_rt_player_model;
			if (ImGui::Checkbox("Duke's body casts the HD model's shadow", &body)) d3d12_rt_player_model = body;
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("the game's texture filter mode (also in Options > Display options)");
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("Duke's rooms are lit by their wall and ceiling textures, so with\n"
				"this off the level is almost black. Detection now needs a bright\n"
				"patch on a darker texture, so lamps and signs qualify and plain\n"
				"bright walls do not. Manual overrides always win.\n"
				"Takes effect on level reload.");
	}

	// One list of everything there is to look at instead of the final image.
	// The first group reads Ray Reconstruction's guide buffers - what the
	// denoiser is told about the surface - and needs DLSS on; the rest are
	// render modes of the path tracer itself.
	RTX_TAB("Debug", "Passes")
	{
		struct Pass { const char* name; int mode; int view; };
		static const Pass passes[] = {
			{ "final image", 0, 0 },
			{ "normals (shading)", 0, 4 },
			{ "depth", 0, 6 },
			{ "diffuse albedo", 0, 2 },
			{ "specular albedo", 0, 3 },
			{ "roughness", 0, 5 },
			{ "motion vectors", 0, 1 },
			{ "triangles (wireframe)", 6, 0 },
			{ "material IDs", 2, 0 },
			{ "albedo only", 1, 0 },
			{ "emissive only", 3, 0 },
			{ "shadow casters", 4, 0 },
			{ "GI only (bounced light)", 5, 0 },
		};
		const int count = (int)(sizeof passes / sizeof passes[0]);
		int current = 0;
		for (int i = 0; i < count; i++)
			if (passes[i].mode == d3d12_rt_mode && passes[i].view == d3d12_rt_dlss_view) current = i;
		for (int i = 0; i < count; i++)
		{
			if (ImGui::RadioButton(passes[i].name, current == i))
			{
				d3d12_rt_mode = passes[i].mode;
				d3d12_rt_dlss_view = passes[i].view;
			}
		}
		if (d3d12_rt_dlss_view != 0 && d3d12_rt_dlss <= 0)
			ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), "this pass needs DLSS on (F6)");
		if (d3d12_rt_dlss_view == 1)
			ImGui::TextDisabled("red/green = sideways/vertical motion, full at 8 pixels");
		if (d3d12_rt_dlss_view == 6)
			ImGui::TextDisabled("log scale: black 1 unit, white 8192 units");
	}

	RTX_TAB("Scene", "Debug view")
	{
		// Emissive-only view: everything except emitters is hidden, so
		// missing/misfacing lights are obvious at a glance. Backfaces of
		// one-sided emitters draw solid red.
		bool emissiveOnly = d3d12_rt_mode == 3;
		if (ImGui::Checkbox("show only emissive surfaces", &emissiveOnly))
			d3d12_rt_mode = emissiveOnly ? 3 : 0;
		if (emissiveOnly)
			ImGui::TextDisabled("red = back side of a one-sided emitter");

		static const char* modeNames[] = { "path traced", "albedo only", "material IDs",
			"emissive only", "shadow casters", "GI only (bounced light)", "triangles (wireframe)" };
		int mode = d3d12_rt_mode;
		// Clamped against the list, not a number that stopped matching it: the
		// bound was still 3 after a fifth entry was added, so picking "shadow
		// casters" snapped the combo straight back to "path traced".
		const int modeCount = (int)(sizeof modeNames / sizeof modeNames[0]);
		if (mode < 0 || mode >= modeCount) mode = 0;
		if (ImGui::Combo("render mode", &mode, modeNames, modeCount)) d3d12_rt_mode = mode;
		if (mode == 5)
		{
			ImGui::TextDisabled("only light that bounced at least once.\n"
				"black here means no GI is reaching this surface.");
			float giView = d3d12_rt_gi_view;
			if (ImGui::SliderFloat("GI view exposure", &giView, 1.0f, 64.0f, "%.0fx"))
				d3d12_rt_gi_view = giView;
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("brightens this view only - lighting is untouched.\n"
					"bounced light is a small part of a dark frame, so at 1x\n"
					"it would be a black screen (cvar d3d12_rt_gi_view)");
			int b = d3d12_rt_bounces;
			if (ImGui::SliderInt("GI bounces", &b, 0, 8)) d3d12_rt_bounces = b;
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("at 0 this view is black by definition.\n"
					"each bounce carries about the surface albedo of the one\n"
					"before, so the second is worth roughly a third of the\n"
					"first (cvar d3d12_rt_bounces)");
		}
	}

	RTX_TAB("Material", "Selected material")
	{
		// Undo / redo: a whole slider drag, a preset or a clear is one step.
		// Clicks always select the polygon; where an edit goes is chosen per
		// edit below (this surface or all with its texture).
		d3d12_rt_edit_surface = true;
		ImGui::BeginDisabled(rt->UndoSteps() == 0);
		if (ImGui::Button("Undo")) rt->Undo();
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::BeginDisabled(rt->RedoSteps() == 0);
		if (ImGui::Button("Redo")) rt->Redo();
		ImGui::EndDisabled();
		ImGui::SameLine();
		if (ImGui::Button("History")) ImGui::OpenPopup("undohistory");
		ImGui::SameLine();
		if (rt->UndoSteps() > 0) ImGui::TextDisabled("Ctrl+Z: %s", rt->StepLabel(rt->UndoSteps() - 1).GetChars());
		else ImGui::TextDisabled("Ctrl+Z undo, Ctrl+Y redo");
		if (ImGui::BeginPopup("undohistory"))
		{
			ImGui::TextDisabled("click a step to return to just after it");
			if (ImGui::Selectable("(as the session started)", rt->UndoSteps() == 0)) rt->GoToStep(0);
			for (int i = 0; i < rt->StepCount(); i++)
			{
				ImGui::PushID(i);
				const bool done = i < rt->UndoSteps();
				if (!done) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
				if (ImGui::Selectable(rt->StepLabel(i).GetChars(), i == rt->UndoSteps() - 1)) rt->GoToStep(i + 1);
				if (!done) ImGui::PopStyleColor();
				ImGui::PopID();
			}
			ImGui::EndPopup();
		}
		ImGui::Separator();

		const auto& sels = rt->Selections();
		if (sels.empty())
		{
			ImGui::TextDisabled("hover a surface and click to select (Shift adds)");
			if (!rt->HoverName().IsEmpty())
			{
				ImGui::Text("hover: %s", rt->HoverName().GetChars());
				FString desc = RTXDescribeMaterial(rt->HoverName().GetChars());
				if (!desc.IsEmpty()) ImGui::TextDisabled("%s", desc.GetChars());
			}
		}
		else
		{
			RTMaterialDebug dbg;
			if (sels.size() == 1)
			{
				// Name first: a tile number says nothing about what a thing is,
				// which made it impossible to say which of several similar
				// surfaces was being edited.
				const bool isSurfaceKey = sels[0][0] == '@';
				FString texOf = isSurfaceKey
					? FString(rt->TextureOfSurface(sels[0].GetChars())) : sels[0];
				FString nice = RTXMaterialDisplayName(texOf.GetChars());
				if (!nice.IsEmpty())
					ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.36f, 1.0f), "%s", nice.GetChars());
				else
					ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.36f, 1.0f), "%s (unnamed tile)",
						texOf.GetChars());
				ImGui::TextDisabled("%s", sels[0].GetChars());
				const char* selClass = rt->ClassOfMaterial(texOf.GetChars());
				if (selClass && selClass[0])
					ImGui::TextDisabled("actor: %s", selClass);
				FString desc = isSurfaceKey
					? D3D12Raytracer::DescribeSurfaceKey(sels[0].GetChars())
					: RTXDescribeMaterial(sels[0].GetChars());
				if (!desc.IsEmpty()) ImGui::TextDisabled("%s", desc.GetChars());

				// What the capture actually did with it this frame. Reported
				// rather than inferred: guessing how a surface reaches the
				// renderer has been wrong repeatedly.
				dbg = rt->DebugForMaterial(sels[0].GetChars());
				// A single polygon is captured under its texture's name, so ask
				// about that: under the polygon's own key it read "0 tris, emits
				// NO" for a lamp that was plainly lit.
				if (isSurfaceKey && dbg.triangles == 0)
					dbg = rt->DebugForMaterial(texOf.GetChars());
				ImGui::TextDisabled("captured: %d tris%s%s%s", dbg.triangles,
					dbg.sprite ? ", SPRITE" : ", world geometry",
					dbg.twoSided ? ", two-sided" : ", one-sided",
					dbg.flipped ? ", flipped" : "");
				if (dbg.brightSlot < 0)
					ImGui::TextDisabled("emits: NO (no emissive mask)");
				else if (dbg.emissiveScale <= 0)
					ImGui::TextDisabled("emits: NO (scale 0)");
				else
					ImGui::TextDisabled("emits: yes, scale %.2f x global", dbg.emissiveScale);
				if (dbg.viewOwned)
					ImGui::TextDisabled("owned by the player - weapon effect, does not light the scene");
				if (dbg.nearestDist >= 0)
					ImGui::TextDisabled("nearest tri %.0f units from camera", dbg.nearestDist);
			}
			else
			{
				ImGui::Text("%d materials selected:", (int)sels.size());
				FString names;
				for (const auto& s : sels)
				{
					if (names.Len() > 0) names += "  ";
					names += s;
				}
				ImGui::TextWrapped("%s", names.GetChars());
			}

			// A group handed back to the texture last frame (see groupSource).
			static FString sResetKey;
			static int sResetGroup = -1;
			if (sResetGroup >= 0)
			{
				rt->SetGestureLabel(sResetGroup == 0 ? "surface back to the texture's" : "emission back to the texture's");
				if (RTXMaterialOverride* ov = rt->GetOverride(sResetKey.GetChars(), false))
				{
					rt->GetOverride(sResetKey.GetChars(), true);		// noted for undo
					(sResetGroup == 0 ? ov->hasPBR : ov->hasEmissive) = false;
					if (!ov->hasPBR && !ov->hasEmissive && ov->displace <= 0 && ov->ripples <= 0 && ov->puddles <= 0
						&& ov->triplanar <= 0 && !ov->randomTile && !ov->lightTransparent)
						rt->RemoveOverride(sResetKey.GetChars());
				}
				sResetGroup = -1;
			}

			// Where an edit goes. A click selects the polygon; this decides
			// whether the edit is that polygon's own or its texture's (every
			// polygon using it). Sprites and models have only their texture.
			const bool anyPolygon = std::any_of(sels.begin(), sels.end(), [](const FString& s) { return s[0] == '@'; });
			const FString scopeTex = sels[0][0] == '@' ? FString(rt->TextureOfKey(sels[0].GetChars())) : sels[0];
			bool scopeAll = d3d12_rt_edit_scope != 0 && anyPolygon;
			static bool sIncludeOwn = false;
			if (anyPolygon)
			{
				const int covered = rt->SurfacesUsingTexture(scopeTex.GetChars());
				const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
				auto seg = [&](const char* label, bool on)
				{
					if (on) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
					const bool hit = ImGui::Button(label, ImVec2(half, 0));
					if (on) ImGui::PopStyleColor();
					return hit;
				};
				if (seg(sels.size() > 1 ? "These surfaces" : "This surface", !scopeAll)) d3d12_rt_edit_scope = 0;
				ImGui::SameLine();
				char allLabel[96];
				if (covered > 0) snprintf(allLabel, sizeof allLabel, "All with this texture (%d)", covered);
				else snprintf(allLabel, sizeof allLabel, "All with this texture");
				if (seg(allLabel, scopeAll)) d3d12_rt_edit_scope = 1;
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("the edit goes to the texture %s: every polygon using it\n"
						"(highlighted in the view) except those with their own value", scopeTex.GetChars());
				scopeAll = d3d12_rt_edit_scope != 0;
			}
			else
				ImGui::TextDisabled("whole texture: sprites and models have no polygons of their own");

			// Polygons with their own settings: the texture's edits do not reach
			// the groups they set. Said, not left to be discovered.
			std::vector<std::string> ownOfTex;
			if (anyPolygon && scopeAll && scopeTex.IsNotEmpty())
			{
				ownOfTex = rt->OwnSurfacesOf(scopeTex.GetChars());
				if (!ownOfTex.empty())
				{
					ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.36f, 1.0f), "%d polygon%s of this texture %s own values;\n"
						"this edit does not change what they set themselves.", (int)ownOfTex.size(),
						ownOfTex.size() == 1 ? "" : "s", ownOfTex.size() == 1 ? "has its" : "have their");
					if (ImGui::Button("Make them follow the texture"))
					{
						rt->SetGestureLabel("made polygons follow the texture");
						for (const auto& k : ownOfTex) rt->RemoveOverride(k.c_str());
						ownOfTex.clear();
					}
					ImGui::SameLine();
					ImGui::Checkbox("include them in this edit", &sIncludeOwn);
				}
			}
			rt->SetScopeTexture(scopeAll ? scopeTex.GetChars() : "");

			// The keys an edit is written to.
			std::vector<FString> targets;
			auto addTarget = [&](const FString& k) {
				for (const auto& t : targets) if (t.Compare(k) == 0) return;
				targets.push_back(k);
			};
			for (const auto& s : sels)
			{
				const char* tex = s[0] == '@' ? rt->TextureOfKey(s.GetChars()) : "";
				addTarget(scopeAll && tex[0] ? FString(tex) : s);
			}
			if (scopeAll && sIncludeOwn)
				for (const auto& k : ownOfTex) addTarget(FString(k.c_str()));

			// What is shown: for a polygon, its texture's values with the
			// polygon's own groups over them; for a texture, its own.
			static const RTXMaterialOverride kDefaults;
			const FString& shownKey = targets[0];
			const bool shownIsPolygon = shownKey[0] == '@';
			const RTXMaterialOverride* own = rt->GetOverride(shownKey.GetChars(), false);
			const RTXMaterialOverride* texOv = shownIsPolygon && scopeTex.IsNotEmpty() ? rt->GetOverride(scopeTex.GetChars(), false) : nullptr;
			RTXMaterialOverride merged = texOv ? *texOv : kDefaults;
			if (own && shownIsPolygon)
			{
				if (own->hasPBR) { RTXCopySurfaceGroup(merged, *own); merged.hasPBR = true; }
				if (own->hasEmissive) { RTXCopyEmissionGroup(merged, *own); merged.hasEmissive = true; }
				if (own->displace > 0) merged.displace = own->displace;
				if (own->displaceDetail > 0) merged.displaceDetail = own->displaceDetail;
				if (own->ripples > 0) merged.ripples = own->ripples;
				if (own->puddles > 0) merged.puddles = own->puddles;
				if (own->triplanar > 0) merged.triplanar = own->triplanar;
				merged.randomTile |= own->randomTile;
				merged.lightTransparent |= own->lightTransparent;
			}
			else if (own) merged = *own;
			const RTXMaterialOverride* first = (own || texOv) ? &merged : nullptr;

			// Where a group's values come from, beside its header, and the way
			// back to the texture's for a polygon.
			enum { kSurface, kEmission };
			auto groupSource = [&](int group)
			{
				const bool polygonOwn = own && shownIsPolygon && (group == kSurface ? own->hasPBR : own->hasEmissive);
				const bool texSets = group == kSurface ? (shownIsPolygon ? texOv && texOv->hasPBR : own && own->hasPBR)
					: (shownIsPolygon ? texOv && texOv->hasEmissive : own && own->hasEmissive);
				if (polygonOwn)
				{
					ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.36f, 1.0f), "this surface's own");
					ImGui::SameLine();
					ImGui::PushID(group);
					// Done next frame: it can delete the entry this panel is reading.
					if (ImGui::SmallButton("back to the texture's")) { sResetKey = shownKey; sResetGroup = group; }
					ImGui::PopID();
				}
				else if (shownIsPolygon && texSets)
					ImGui::TextColored(ImVec4(0.6f, 0.85f, 1.0f, 1.0f), "from the texture %s", scopeTex.GetChars());
				else if (texSets)
					ImGui::TextColored(ImVec4(0.6f, 1.0f, 0.6f, 1.0f), "set (saved to materials.txt)");
				else
					ImGui::TextDisabled("defaults; moving a value sets it");
			};

			float effective = dbg.brightSlot >= 0 ? dbg.emissiveScale : 0.0f;
			// Sprites carry the explosion/fire multiplier in the captured
			// scale; the slider is in override units, so take it back out or
			// a fire reads 5.00 for an authored 1.00.
			if (dbg.sprite && d3d12_rt_sprite_emissive > 0)
				effective *= (float)d3d12_rt_emissive / (float)d3d12_rt_sprite_emissive;
			// Only an emission someone SET is shown as set.
			float scale = first && first->hasEmissive ? first->emissiveScale : effective;
			float tint[3] = { 1, 1, 1 };
			bool full = false;
			if (first)
			{
				tint[0] = first->tint[0]; tint[1] = first->tint[1]; tint[2] = first->tint[2];
				full = first->fullEmissive;
			}
			// Writes an edit to every target. A polygon taking a group over
			// for the first time starts it from its texture's values, so only
			// the value moved differs; the groups it does not set keep
			// following the texture.
			auto forAll = [&](auto&& fn)
			{
				for (const auto& t : targets)
				{
					// GetOverride(create) starts a polygon's groups from its texture
					if (RTXMaterialOverride* ov = rt->GetOverride(t.GetChars(), true)) fn(ov);
				}
			};
			// Autodesk Standard Surface, one header per layer. Every input is
			// here and saved; the ones the path tracer does not use yet are
			// drawn greyed but stay editable, so a material can be authored
			// completely now and render more fully later.
			const RTXMaterialOverride shown = first && first->hasPBR ? *first : RTXMaterialOverride();
			auto ssWidget = [&](const RTXSSParam& par)
			{
				float v[3];
				const float* src = RTXSSValue(shown, par);
				for (int c = 0; c < par.comps; c++) v[c] = src[c];
				const bool storedOnly = par.kind == RTXSSParam::StoredOnly;
				char label[96];
				snprintf(label, sizeof label, storedOnly ? "##%s" : "%s", par.key);
				if (storedOnly)
				{
					ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.45f);
					ImGui::Text("%s  (not rendered yet)", par.key);
				}
				bool changed;
				if (par.isBool)
				{
					bool b = v[0] > 0.5f;
					changed = ImGui::Checkbox(label, &b);
					v[0] = b ? 1.0f : 0.0f;
				}
				else if (par.comps == 3)
					changed = ImGui::ColorEdit3(label, v, ImGuiColorEditFlags_Float | (par.hi > 1 ? ImGuiColorEditFlags_HDR : 0));
				else
					changed = ImGui::SliderFloat(label, v, par.lo, par.hi, par.hi > 100 ? "%.0f" : "%.3f");
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("%s%s%s", par.note, par.note[0] ? "\n" : "",
						par.comps == 1 && !par.isBool ? "Ctrl+click to type a value" : "");
				if (storedOnly) ImGui::PopStyleVar();
				if (changed)
					forAll([&](RTXMaterialOverride* ov)
					{
						float* dst = RTXSSValue(*ov, par);
						for (int c = 0; c < par.comps; c++) dst[c] = v[c];
						ov->hasPBR = true;
					});
			};
			// The Reflection section holds these; Advanced lists the rest.
			auto inReflection = [](const char* key) {
				return !strcmp(key, "specular") || !strcmp(key, "specular_roughness")
					|| !strcmp(key, "specular_IOR") || !strcmp(key, "fresnel");
			};
			auto ssGroup = [&](const char* group)
			{
				for (int i = 0; i < kRTXStandardSurfaceCount; i++)
					if (!strcmp(kRTXStandardSurface[i].group, group) && kRTXStandardSurface[i].kind != RTXSSParam::Emission
						&& !inReflection(kRTXStandardSurface[i].key))
						ssWidget(kRTXStandardSurface[i]);
			};
			static FString sLastSel;
			const bool newSelection = sLastSel.Compare(sels[0]) != 0;
			sLastSel = sels[0];

			// Reflection: the four values that decide it, in the words a
			// renderer user expects. Glossiness is roughness turned round.
			if (RTXHeader("Reflection", true))
			{
				groupSource(kSurface);
				float refl = shown.reflection, gloss = 1.0f - shown.roughness, ior = shown.ior;
				bool fres = shown.fresnel > 0.5f;
				if (ImGui::SliderFloat("Reflection", &refl, 0.0f, 1.0f, "%.2f"))
					forAll([&](RTXMaterialOverride* ov) { ov->reflection = refl; ov->hasPBR = true; });
				if (ImGui::IsItemHovered()) ImGui::SetTooltip("how much it reflects: 0 none, 1 all that Fresnel allows (all of it with Fresnel off)");
				if (ImGui::SliderFloat("Glossiness", &gloss, 0.0f, 1.0f, "%.2f"))
					forAll([&](RTXMaterialOverride* ov) { ov->roughness = 1.0f - gloss; ov->hasPBR = true; });
				if (ImGui::IsItemHovered()) ImGui::SetTooltip("1 = mirror-sharp, lower blurs the reflection (roughness = 1 - glossiness)");
				if (ImGui::Checkbox("Fresnel", &fres))
					forAll([&](RTXMaterialOverride* ov) { ov->fresnel = fres ? 1.0f : 0.0f; ov->hasPBR = true; });
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("on: weak head-on, strong at grazing angles, by the IOR (glass, water, varnish)\n"
						"off: the same at every angle - Reflection 1 + Glossiness 1 is a mirror");
				ImGui::BeginDisabled(!fres);
				if (ImGui::SliderFloat("IOR", &ior, 1.0f, 3.0f, "%.2f"))
					forAll([&](RTXMaterialOverride* ov) { ov->ior = ior; ov->hasPBR = true; });
				ImGui::TextDisabled("water 1.33, plastic 1.46, glass 1.5, diamond 2.42");
				ImGui::EndDisabled();
				// What the four numbers add up to.
				auto fresnelDielectric = [](float cosi, float eta)
				{
					const float s2 = (1.0f - cosi * cosi) / (eta * eta);
					if (s2 >= 1.0f) return 1.0f;
					const float ct = sqrtf(1.0f - s2);
					const float rs = (cosi - eta * ct) / (cosi + eta * ct), rp = (eta * cosi - ct) / (eta * cosi + ct);
					return 0.5f * (rs * rs + rp * rp);
				};
				const float n = ior >= 1.0f ? ior : 1.5f;
				const float head = refl * (fres ? fresnelDielectric(1.0f, n) : 1.0f);
				const float edge = refl * (fres ? fresnelDielectric(0.1f, n) : 1.0f);
				if (refl <= 0) ImGui::TextColored(ImVec4(0.6f, 0.85f, 1.0f, 1.0f), "no reflection");
				else ImGui::TextColored(ImVec4(0.6f, 0.85f, 1.0f, 1.0f), "reflects %.1f%% head-on, %.0f%% at a grazing angle%s",
					head * 100.0f, edge * 100.0f, gloss >= 0.99f ? ", mirror-sharp" : gloss < 0.4f ? ", very blurred" : "");
				if (shown.metallic > 0.01f)
					ImGui::TextDisabled("metalness %.2f (Advanced): the reflection takes the texture's colour", shown.metallic);
			}

			if (RTXHeader("Emission", true))
			{
				// Measured: a surface goes from unlit to fully glowing between about
				// 0.001 and 1. The slider ran to 50, so every useful value was
				// crushed into its first few pixels, and two decimals showed them all
				// as 0.00 - the value being set was neither reachable nor readable.
				if (ImGui::SliderFloat("emission", &scale, 0.0f, 100.0f, "%.4f", ImGuiSliderFlags_Logarithmic))
					forAll([&](RTXMaterialOverride* ov) { ov->emissiveScale = scale; ov->hasEmissive = true; });
				ImGui::SetNextItemWidth(110 * sUiScale);
				if (ImGui::InputFloat("emission (exact)##emissiveInput", &scale, 0.0f, 0.0f, "%.4f"))
					forAll([&](RTXMaterialOverride* ov) { ov->emissiveScale = (std::max)(0.0f, scale); ov->hasEmissive = true; });
				if (ImGui::ColorEdit3("emission_color", tint))
					forAll([&](RTXMaterialOverride* ov) { ov->tint[0] = tint[0]; ov->tint[1] = tint[1]; ov->tint[2] = tint[2]; ov->hasEmissive = true; });
				// How bright it looks, apart from the light it throws: a red sign can
				// light the room hard and still read red. 0 = the same as emissive.
				float glow = first ? first->glow : 0.0f;
				if (ImGui::SliderFloat("glow (what you see)", &glow, 0.0f, 100.0f, glow > 0 ? "%.4f" : "same as emission", ImGuiSliderFlags_Logarithmic))
					forAll([&](RTXMaterialOverride* ov) { ov->glow = glow; ov->hasEmissive = true; });
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("not part of Standard Surface: how bright the surface looks,\n"
						"separately from the light it throws (emission)");
				if (ImGui::Checkbox("full-surface emission", &full))
					forAll([&](RTXMaterialOverride* ov) { ov->fullEmissive = full; ov->hasEmissive = true; });
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("the whole texture emits; off = only the brightmap's lit texels");
			}
			if (RTXHeader("Geometry / opacity", true))
			{
				ssGroup("Geometry");
				ImGui::TextDisabled("normal, tangent, coat_normal: from the geometry\n"
					"(displacement and ripples below bend it); not editable");
				// Windows, grates, railings: visible to the eye, invisible to
				// shadow rays. Without this a pane of glass puts a solid black
				// rectangle on the floor behind it.
				bool lightpass = first && first->lightTransparent;
				if (ImGui::Checkbox("lets light through (window / grate)", &lightpass))
					forAll([&](RTXMaterialOverride* ov) { ov->lightTransparent = lightpass; });
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("shadow rays pass straight through; the surface is still drawn");
				// Real relief, in world units: how far the brightest parts of the
				// texture push the surface out (from the High Resolution Pack's normal
				// map when it has one). 0 = flat.
				float displace = first ? first->displace : 0.0f;
				if (ImGui::SliderFloat("displacement", &displace, 0.0f, 32.0f, "%.1f units"))
					forAll([&](RTXMaterialOverride* ov) { ov->displace = (std::max)(0.0f, displace); });
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("world units the texture's relief pushes the surface out; 0 = flat.\n"
						"walls are about 64-128 units tall, so 4-16 reads as rock");
				float detail = first ? first->displaceDetail : 0.0f;
				if (ImGui::SliderFloat("displacement detail", &detail, 0.0f, 16.0f, detail > 0 ? "%.1f units" : "global default"))
					forAll([&](RTXMaterialOverride* ov) { ov->displaceDetail = (std::max)(0.0f, detail); });
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("triangle size of the displaced surface in world units: smaller = finer and\n"
						"more triangles. 0 = the Scene tab's default");
				float ripples = first ? first->ripples : 0.0f;
				if (ImGui::SliderFloat("rain ripples", &ripples, 0.0f, 1.0f, "%.2f"))
					forAll([&](RTXMaterialOverride* ov) { ov->ripples = (std::max)(0.0f, ripples); });
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("expanding raindrop rings on upward-facing surfaces; best with a low roughness");
				float puddles = first ? first->puddles : 0.0f;
				if (ImGui::SliderFloat("rain puddles", &puddles, 0.0f, 1.0f, "%.2f"))
					forAll([&](RTXMaterialOverride* ov) { ov->puddles = (std::max)(0.0f, puddles); });
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("water standing in the darker (lower) parts of upward-facing surfaces:\n"
						"flat, mirror-smooth, with the ripples on it. 0 = dry, 1 = flooded.\n"
						"the rest of the surface turns darker and wet.");
				bool planar = first && first->triplanar > 0;
				if (ImGui::Checkbox("tri-planar mapping", &planar))
					forAll([&](RTXMaterialOverride* ov) { ov->triplanar = planar ? 1.0f : 0.0f; });
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("lay the texture on from the world position instead of the map's UVs:\n"
						"no stretched walls, and the same scale on every surface");
				if (planar)
				{
					float planarScale = first->triplanar;
					if (ImGui::SliderFloat("tri-planar scale", &planarScale, 0.125f, 8.0f, "%.3f", ImGuiSliderFlags_Logarithmic))
						forAll([&](RTXMaterialOverride* ov) { ov->triplanar = (std::max)(0.01f, planarScale); });
					if (ImGui::IsItemHovered())
						ImGui::SetTooltip("texels per world unit; 1 = Duke's own scale, higher = smaller pattern");
				}
				bool randomTile = first && first->randomTile;
				if (ImGui::Checkbox("random tiling", &randomTile))
					forAll([&](RTXMaterialOverride* ov) { ov->randomTile = randomTile; });
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("no visible repeat: the texture is laid in small hexagons,\n"
						"each from a random place in it, blended softly. the relief follows.");
			}

			// Every other Standard Surface input, closed by default: the
			// Reflection section above is what a surface usually needs.
			if (RTXHeader("Advanced (Standard Surface)", false))
			{
				ImGui::TextDisabled("Autodesk Standard Surface: the layers beyond the reflection");
				ImGui::Indent();
				if (RTXHeader("Base", true)) ssGroup("Base");
				if (RTXHeader("Specular", false)) ssGroup("Specular");
				// The optional layers open by themselves when a newly selected
				// material uses them, so what is set on it is in view.
				auto layer = [&](const char* group)
				{
					bool used = false;
					if (newSelection)
					{
						for (int i = 0; i < kRTXStandardSurfaceCount; i++)
						{
							const auto& par = kRTXStandardSurface[i];
							if (strcmp(par.group, group)) continue;
							const float* v = RTXSSValue(shown, par);
							for (int c = 0; c < par.comps; c++) used |= v[c] != par.def[par.comps == 1 ? 0 : c];
						}
					}
					if (RTXHeader(group, false, used)) ssGroup(group);
				};
				layer("Transmission");
				layer("Subsurface");
				layer("Sheen");
				layer("Coat");
				layer("Thin film");
				ImGui::Unindent();
			}

			// Presets: one library, every entry a whole surface (the layered
			// part back to defaults first, so Glass after Car paint is not glass
			// with a coat). Hovering one shows it in the view; a click keeps it.
			if (RTXHeader("Presets", true))
			{
				LoadUserPresets();
				const char* where = scopeAll ? "the texture" : (targets.size() > 1 ? "the selection" : "this surface");
				ImGui::TextDisabled("hover to preview, click to apply to %s", where);
				static char search[64] = "";
				ImGui::SetNextItemWidth(-1);
				ImGui::InputTextWithHint("##presetsearch", "search: chrome, glass, oak...", search, sizeof search);
				static FString sGroup = "Reflective";
				std::vector<const char*> groups;
				for (const auto& p : AllPresets())
					if (std::find_if(groups.begin(), groups.end(), [&](const char* g) { return !strcmp(g, p.group); }) == groups.end())
						groups.push_back(p.group);
				for (size_t g = 0; g < groups.size(); g++)
				{
					const bool on = sGroup.Compare(groups[g]) == 0 && !search[0];
					if (on) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
					const float bw = ImGui::CalcTextSize(groups[g]).x + ImGui::GetStyle().FramePadding.x * 2;
					if (g > 0 && ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + bw < ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x)
						ImGui::SameLine();
					if (ImGui::SmallButton(groups[g])) { sGroup = groups[g]; search[0] = 0; }
					if (on) ImGui::PopStyleColor();
				}
				ImGui::Spacing();
				// The tiles.
				const int cols = 3;
				const float gap = ImGui::GetStyle().ItemSpacing.x;
				const float tileW = (ImGui::GetContentRegionAvail().x - gap * (cols - 1)) / cols;
				const float tileH = 54.0f * sUiScale;
				int tilesShown = 0, hovered = -1, clicked = -1;
				const auto& all = AllPresets();
				for (int i = 0; i < (int)all.size(); i++)
				{
					const auto& p = all[i];
					if (search[0])
					{
						FString hay; hay.Format("%s %s %s", p.group, p.name.GetChars(), p.note.GetChars());
						hay.ToLower();
						FString needle = search; needle.ToLower();
						if (strstr(hay.GetChars(), needle.GetChars()) == nullptr) continue;
					}
					else if (sGroup.Compare(p.group) != 0) continue;
					if (tilesShown % cols) ImGui::SameLine();
					tilesShown++;
					ImGui::PushID(i);
					const ImVec2 at = ImGui::GetCursorScreenPos();
					if (ImGui::Button("##tile", ImVec2(tileW, tileH))) clicked = i;
					if (ImGui::IsItemHovered())
					{
						hovered = i;
						if (p.note.IsNotEmpty()) ImGui::SetTooltip("%s\n%s", p.note.GetChars(), p.values.GetChars());
						else ImGui::SetTooltip("%s", p.values.GetChars());
					}
					// a ball in the preset's colours, and its name
					ImDrawList* dl = ImGui::GetWindowDrawList();
					const float r = tileH * 0.3f;
					const ImVec2 c(at.x + r + 8 * sUiScale, at.y + tileH * 0.5f);
					dl->AddCircleFilled(c, r, p.swatch, 24);
					const float spot = r * (0.15f + 0.6f * p.rough);
					dl->AddCircleFilled(ImVec2(c.x - r * 0.35f, c.y - r * 0.35f), spot, IM_COL32(255, 255, 255, (int)(60 + 170 * p.shine)), 16);
					dl->PushClipRect(at, ImVec2(at.x + tileW, at.y + tileH), true);
					dl->AddText(ImVec2(c.x + r + 6 * sUiScale, at.y + tileH * 0.5f - ImGui::GetTextLineHeight() * 0.5f),
						ImGui::GetColorU32(ImGuiCol_Text), p.name.GetChars());
					dl->PopClipRect();
					ImGui::PopID();
				}
				if (tilesShown == 0) ImGui::TextDisabled("nothing matches");
				// Hover preview: applied without an undo step, put back when the
				// pointer leaves; a click puts it back and applies it for real.
				sPresetSeen = true;
				std::vector<std::string> keys;
				for (const auto& t : targets) keys.push_back(t.GetChars());
				if (hovered != sPreviewIdx || (sPreviewIdx >= 0 && keys != sPreviewKeys) || clicked >= 0)
				{
					EndPresetPreview(rt);
					if (clicked >= 0)
					{
						rt->SetGestureLabel(all[clicked].name.GetChars());
						forAll([&](RTXMaterialOverride* ov) { ApplyPresetValues(ov, all[clicked].values.GetChars()); });
					}
					else if (hovered >= 0)
					{
						sPreviewKeys = keys;
						sPreviewSnap = rt->Snapshot(keys);
						rt->SetUndoSuspended(true);
						forAll([&](RTXMaterialOverride* ov) { ApplyPresetValues(ov, all[hovered].values.GetChars()); });
						rt->SetUndoSuspended(false);
						sPreviewIdx = hovered;
					}
				}
				// Keep what is on the surface now, under a name of your own.
				if (ImGui::Button("Save current as preset..."))
					ImGui::OpenPopup("savepreset");
				if (ImGui::BeginPopup("savepreset"))
				{
					static char name[64] = "";
					ImGui::Text("Name (it goes under \"Mine\", rtx/presets.txt):");
					ImGui::SetNextItemWidth(260 * sUiScale);
					if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
					const bool enter = ImGui::InputText("##presetname", name, sizeof name, ImGuiInputTextFlags_EnterReturnsTrue);
					if ((ImGui::Button("Save") || enter) && name[0])
					{
						AddUserPreset(name, PresetValuesOf(merged));
						name[0] = 0;
						sGroup = "Mine";
						ImGui::CloseCurrentPopup();
					}
					ImGui::SameLine();
					if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
					ImGui::EndPopup();
				}
			}

			ImGui::Separator();
			if (ImGui::Button(shownIsPolygon ? "Clear this surface's own values" : "Clear override"))
			{
				rt->SetGestureLabel("cleared");
				for (const auto& t : targets) rt->RemoveOverride(t.GetChars());
			}
			ImGui::SameLine();
			if (ImGui::Button("Deselect (Q)")) rt->SetSelectedName("");
		}
	}

	// Patterns: rules by name, so a whole family of things can be given the
	// same material without hunting each one down. They are stored and
	// expanded when edited - the renderer never matches a name.
	// What is actually lighting the point under the crosshair. The path tracer
	// samples one light per bounce and buries the reasoning in noise; this
	// accounts for every emitter at that one point, so "why is this dark" has
	// an answer instead of a guess.
	RTX_TAB("Light probe", "What lights this point")
	{
		// Measure a point you choose, not whatever the view happens to be
		// aimed at. Held in world space, so the answer keeps describing the
		// same place while the camera moves - which is the only way to tell
		// "this surface is lit differently from over there" from "I am simply
		// looking at something else".
		if (rt->ProbePickArmed())
		{
			ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.36f, 1.0f),
				"click a point in the view to measure it");
			if (ImGui::Button("Cancel")) rt->ClearProbeAnchor();
		}
		else if (rt->ProbeAnchored())
		{
			const float* a = rt->ProbeAnchorPos();
			ImGui::TextDisabled("measuring a fixed point  %.0f %.0f %.0f", a[0], a[1], a[2]);
			if (ImGui::Button("Pick another")) rt->ArmProbePick();
			ImGui::SameLine();
			if (ImGui::Button("Back to crosshair")) rt->ClearProbeAnchor();
		}
		else
		{
			if (ImGui::Button("Measure a point...")) rt->ArmProbePick();
			ImGui::SameLine();
			ImGui::TextDisabled("or aim the crosshair");
		}

		const auto& probe = rt->ProbeResults();
		if (probe.empty())
		{
			ImGui::TextDisabled("point the crosshair at a surface");
		}
		else
		{
			// Sorted by what they deliver, so the ones that matter are first and
			// the ones that deliver nothing say why.
			std::vector<const RTProbeResult*> rows;
			for (const auto& r : probe) rows.push_back(&r);
			std::sort(rows.begin(), rows.end(),
				[](const RTProbeResult* a, const RTProbeResult* b)
				{ return a->contribution > b->contribution; });

			float total = 0;
			int reaching = 0, blocked = 0, away = 0;
			for (auto* r : rows)
			{
				total += r->contribution;
				if (r->contribution > 0) reaching++;
				else if (!r->blocker.IsEmpty()) blocked++;
				else if (r->facingAway) away++;
			}
			ImGui::TextDisabled("%d emitter(s): %d reaching, %d blocked, %d facing away",
				(int)rows.size(), reaching, blocked, away);
			ImGui::TextDisabled("total delivered %.4f", total);
			// The other two ways light gets here. Direct alone can sit still
			// while one of these is what moved.
			ImGui::Text("direct %.4f   sky %.4f   indirect %.4f",
				total, rt->ProbeSky(), rt->ProbeIndirect());

			ImGui::BeginChild("probe", ImVec2(0, 190 * sUiScale), true);
			for (auto* r : rows)
			{
				FString nice = RTXMaterialDisplayName(r->light.GetChars());
				const char* label = nice.IsNotEmpty() ? nice.GetChars() : r->light.GetChars();
				if (r->contribution > 0)
				{
					ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.36f, 1.0f), "%-18s %.4f", label, r->contribution);
					ImGui::SameLine();
					ImGui::TextDisabled("at %.0f units", r->distance);
				}
				else if (!r->blocker.IsEmpty())
				{
					FString bn = RTXMaterialDisplayName(r->blocker.GetChars());
					ImGui::TextDisabled("%-18s blocked by %s", label,
						bn.IsNotEmpty() ? bn.GetChars() : r->blocker.GetChars());
				}
				else if (r->facingAway)
					ImGui::TextDisabled("%-18s faces away", label);
				else
					ImGui::TextDisabled("%-18s behind this surface", label);
			}
			ImGui::EndChild();
		}
	}

	RTX_TAB("Patterns", "Patterns")
	{
		static char newGlob[128] = "EXPLOSION*";
		ImGui::SetNextItemWidth(180 * sUiScale);
		ImGui::InputText("##newpat", newGlob, sizeof newGlob);
		ImGui::SameLine();
		if (ImGui::Button("Add pattern") && newGlob[0])
		{
			auto& pats = rt->Patterns();
			bool exists = false;
			for (auto& p : pats) if (!stricmp(p.glob.GetChars(), newGlob)) exists = true;
			if (!exists)
			{
				RTXMaterialPattern p;
				p.glob = newGlob;
				p.setsEmissive = true;
				p.values.emissiveScale = 1.0f;
				p.values.hasEmissive = true;
				pats.push_back(p);
				rt->ExpandPatterns();
			}
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("matches tile names, so EXPLOSION* covers every frame of every explosion");

		auto& pats = rt->Patterns();
		int remove = -1;
		for (int i = 0; i < (int)pats.size(); i++)
		{
			auto& p = pats[i];
			ImGui::PushID(i);
			ImGui::Separator();
			ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.36f, 1.0f), "%s", p.glob.GetChars());
			ImGui::SameLine();
			if (ImGui::SmallButton("remove")) remove = i;

			// What this rule actually covers. "in view" is how many of them the
			// renderer captured this frame - a pattern can legitimately match
			// things that are nowhere near the player.
			auto hits = RTXMatchesFor(p.glob.GetChars());
			int visible = 0;
			for (unsigned h = 0; h < hits.Size(); h++)
				if (rt->DebugForMaterial(hits[h].GetChars()).triangles > 0) visible++;
			ImGui::TextDisabled("%u match(es), %d in view", hits.Size(), visible);
			ImGui::SameLine();
			if (ImGui::SmallButton("select matches"))
			{
				rt->SetSelectedName("");
				for (unsigned h = 0; h < hits.Size(); h++)
					rt->Select(hits[h].GetChars(), true);
			}
			ImGui::SameLine();
			if (ImGui::SmallButton("apply settings"))
			{
				// Editing a value applies it as you drag, but a rule can also be
				// re-applied outright: after loading a file, or once new content
				// has appeared that the rule should now cover.
				p.values.hasEmissive = p.setsEmissive;
				p.values.hasPBR = p.setsSurface;
				rt->ExpandPatterns();
			}
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("writes this rule onto every material it matches");
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("outlines everything this rule covers, so the match can be checked before it is applied");

			bool dirty = false;
			bool em = p.setsEmissive;
			if (ImGui::Checkbox("sets emission", &em)) { p.setsEmissive = em; dirty = true; }
			if (em)
			{
				float v = p.values.emissiveScale;
				if (ImGui::SliderFloat("emissive##pat", &v, 0.0f, 100.0f, "%.4f", ImGuiSliderFlags_Logarithmic))
					{ p.values.emissiveScale = v; p.values.hasEmissive = true; dirty = true; }
				if (ImGui::ColorEdit3("tint##pat", p.values.tint)) dirty = true;
				bool full = p.values.fullEmissive;
				if (ImGui::Checkbox("full-surface##pat", &full)) { p.values.fullEmissive = full; dirty = true; }
			}
			bool su = p.setsSurface;
			if (ImGui::Checkbox("sets surface", &su)) { p.setsSurface = su; dirty = true; }
			if (su)
			{
				if (ImGui::SliderFloat("metallic##pat", &p.values.metallic, 0.0f, 1.0f, "%.2f")) dirty = true;
				if (ImGui::SliderFloat("roughness##pat", &p.values.roughness, 0.0f, 1.0f, "%.2f")) dirty = true;
				if (dirty) p.values.hasPBR = true;
			}
			if (dirty) rt->ExpandPatterns();
			ImGui::PopID();
		}
		if (remove >= 0)
		{
			// The entries it produced stay until cleared: silently unlighting a
			// level because a rule was deleted would be worse than leaving them.
			pats.erase(pats.begin() + remove);
		}
	}

	RTX_TAB("Lights", "Scene lights")
	{
		if (ImGui::Button("Save all overrides")) rt->SaveOverrides();
		ImGui::SameLine();
		ImGui::TextDisabled("(rtx/materials.txt)");
		// fills whatever height is left, so the panel itself never scrolls
		ImGui::BeginChild("lightlist", ImVec2(0, 0), true);
		for (const auto& entry : rt->LightList())
		{
			FString label;
			label.Format("%s   (%d tris, x%.1f)", entry.name.GetChars(), entry.triangles, entry.scale);
			bool selected = rt->IsSelected(entry.name.GetChars());
			if (ImGui::Selectable(label.GetChars(), selected))
				rt->Select(entry.name.GetChars(), (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
		}
		if (rt->LightList().empty())
			ImGui::TextDisabled("no emissive surfaces seen yet");
		ImGui::EndChild();
	}

	if (sTabOpen && sTabVisible) ImGui::EndTabItem();
	ImGui::EndTabBar();
	ImGui::End();
}

void RTXEditor_Tick(D3D12RenderDevice* device)
{
	RTXReportInputOnce();		// must always run

	// Losing the focus stops the editor reading input; it does not stop the
	// editor being drawn. Returning here left the panel gone the moment the
	// window went to the background - so anything being watched while working
	// in another window simply vanished. Input is what has to stop, because it
	// belongs to whatever is in front now.
	const bool focused = GetForegroundWindow() == mainwindow.GetHandle();
	sInputFocused = focused;

	auto rt = device->GetRaytracer();
	bool rtOn = device->RTActive();
	bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;

	// F6: denoiser toggle, available any time the path tracer runs
	if (rtOn && KeyPressed(VK_F6))
	{
		static int prevQuality = 3;
		if (d3d12_rt_dlss > 0) { prevQuality = d3d12_rt_dlss; d3d12_rt_dlss = 0; }
		else d3d12_rt_dlss = prevQuality;
		Printf("DLSS denoiser %s\n", d3d12_rt_dlss > 0 ? "ON" : "off");
	}

	// Tab (without shift) toggles edit mode. Available even with ray tracing
	// switched off, otherwise the panel that switches it back on would be
	// unreachable. Alt must be up: otherwise every Alt-Tab away from the game
	// toggles the editor behind the user's back.
	bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
	if (KeyPressed(VK_TAB) && !shift && !alt)
	{
		d3d12_rt_editor = !d3d12_rt_editor;
		sEditorMouse = d3d12_rt_editor;
		// Not the console "pause": that is a toggle carried by the network
		// path, and pausing stops the tics that would deliver the unpause, so
		// leaving the editor left the game stopped and unable to move.
		if (!d3d12_rt_editor && rt)
			rt->SetSelectedName("");
	}

	// Follow the editor state every frame rather than only on Tab. The cvar is
	// archived and can also be set from the console, so a game could start with
	// the editor open and the playsim running, or be left stopped by a route
	// that never reached the key handler.
	{
		extern void RTXFreezeForEditor(bool);
		RTXFreezeForEditor(d3d12_rt_editor);
	}

	if (!d3d12_rt_editor || !rt)
	{
		sEditorMouse = false;
		// Edits from the console or the web editor are one step each.
		EndPresetPreview(rt);
		if (rt) { rt->EndEditGesture(); rt->SetScopeTexture(""); }
		return;
	}
	sEditorMouse = true;

	EnsureImGui(device);

	int w = device->GetSwapWidth();
	int h = device->GetSwapHeight();

	POINT cursor = { -1, -1 };
	bool lmb = false, rmb = false;
	if (focused)
	{
		GetCursorPos(&cursor);
		ScreenToClient(mainwindow.GetHandle(), &cursor);
		lmb = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
		rmb = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
	}

	// Escape or a right-click abandons a measurement pick, so an armed panel
	// is never a trap.
	if (focused && rt && rt->ProbePickArmed() && (KeyPressed(VK_ESCAPE) || rmb))
		rt->ClearProbeAnchor();

	// ImGui frame + input. Everything goes through the modern event queue -
	// mixing legacy direct writes with queued events desynchronizes
	// Ctrl+Click (events are trickled across frames).
	ImGuiIO& io = ImGui::GetIO();
	io.DisplaySize = ImVec2((float)w, (float)h);
	io.DeltaTime = 1.0f / 60.0f;
	io.AddMousePosEvent((float)cursor.x, (float)cursor.y);
	{
		static bool mouseState[2];
		bool buttons[2] = { lmb, rmb };
		for (int b = 0; b < 2; b++)
		{
			if (buttons[b] != mouseState[b]) { io.AddMouseButtonEvent(b, buttons[b]); mouseState[b] = buttons[b]; }
		}
	}

	// keyboard for the UI: Ctrl+Click on any slider opens numeric entry
	{
		static const struct { int vk; ImGuiKey key; } keymap[] =
		{
			{ VK_BACK, ImGuiKey_Backspace }, { VK_RETURN, ImGuiKey_Enter },
			{ VK_ESCAPE, ImGuiKey_Escape }, { VK_LEFT, ImGuiKey_LeftArrow },
			{ VK_RIGHT, ImGuiKey_RightArrow }, { VK_DELETE, ImGuiKey_Delete },
			{ VK_HOME, ImGuiKey_Home }, { VK_END, ImGuiKey_End },
		};
		static bool keyState[_countof(keymap)];
		for (int i = 0; i < (int)_countof(keymap); i++)
		{
			bool down = (GetAsyncKeyState(keymap[i].vk) & 0x8000) != 0;
			if (down != keyState[i]) { io.AddKeyEvent(keymap[i].key, down); keyState[i] = down; }
		}
		static bool ctrlState = false;
		bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
		if (ctrl != ctrlState) { io.AddKeyEvent(ImGuiMod_Ctrl, ctrl); ctrlState = ctrl; }

		if (io.WantTextInput)
		{
			for (int d = 0; d <= 9; d++)
			{
				if (KeyPressed('0' + d) || KeyPressed(VK_NUMPAD0 + d))
					io.AddInputCharacter('0' + d);
			}
			if (KeyPressed(VK_OEM_PERIOD) || KeyPressed(VK_DECIMAL)) io.AddInputCharacter('.');
			// letters, for the preset search and names
			const bool upper = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
			for (int c = 'A'; c <= 'Z'; c++)
				if (KeyPressed(c)) io.AddInputCharacter(upper ? c : c + ('a' - 'A'));
			if (KeyPressed(VK_SPACE)) io.AddInputCharacter(' ');
			if (KeyPressed(VK_OEM_COMMA)) io.AddInputCharacter(',');
			if (KeyPressed(VK_OEM_MINUS) || KeyPressed(VK_SUBTRACT)) io.AddInputCharacter('-');
		}
	}

	ImGui_ImplDX12_NewFrame();
	ImGui::NewFrame();
	sImGuiFrameOpen = true;
	rt->SetScopeTexture("");		// set again by the Material tab while it shows a texture-wide edit
	sPresetSeen = false;
	BuildEditorUI(device, rt);
	// A preview whose list is no longer drawn (tab changed, panel closed) is
	// put back; an edit is one undo step once nothing is being dragged.
	if (!sPresetSeen) EndPresetPreview(rt);
	if (!ImGui::IsAnyItemActive()) rt->EndEditGesture();

	// scene interaction only when the UI doesn't want the mouse
	bool uiWantsMouse = io.WantCaptureMouse;
	sUiWantsKeyboard = io.WantTextInput;
	if (!uiWantsMouse && cursor.x >= 0 && cursor.y >= 0 && cursor.x < w && cursor.y < h)
		rt->SetPickPixel(cursor.x, cursor.y);
	else
		rt->SetPickPixel(-1, -1);

	// A pick is a click on the picture itself: not one outside the window or
	// on another window over it. Clicking from the game into another window
	// (the web material editor) is seen here before the focus moves, and with
	// the cursor off the picture it selected whatever was hovered last.
	const bool click = KeyPressed(VK_LBUTTON);
	POINT screen;
	const bool onPicture = cursor.x >= 0 && cursor.y >= 0 && cursor.x < w && cursor.y < h
		&& GetCursorPos(&screen) && GetAncestor(WindowFromPoint(screen), GA_ROOT) == mainwindow.GetHandle();
	if (click && !uiWantsMouse && onPicture)
	{
		FString target;
		if (d3d12_rt_edit_surface && rt->PickedSurfaceId() != 0)
			target = D3D12Raytracer::SurfaceKeyName(rt->PickedSurfaceId());
		if (target.IsEmpty()) target = rt->HoverName();
		// Arming the measure button makes the next click choose a point rather
		// than a material.
		if (rt->TakeProbePick()) { /* the click was the measurement point */ }
		else if (!target.IsEmpty())
			rt->Select(target.GetChars(), shift);	// Shift adds/toggles
	}

	// keyboard fallbacks (the panel is the primary interface); suppressed
	// while the UI is receiving text input
	if (sUiWantsKeyboard) return;
	if (GetAsyncKeyState(VK_CONTROL) & 0x8000)
	{
		if (KeyPressed('Z')) { if (shift) rt->Redo(); else rt->Undo(); }
		if (KeyPressed('Y')) rt->Redo();
		return;		// Ctrl+letter is not a material hotkey
	}
	if (KeyPressed('Q'))
		rt->SetSelectedName("");

	const FString& target = rt->PickedMaterialName();
	if (target.IsEmpty()) return;

	float step = shift ? 1.0f : 0.25f;
	if (KeyPressed(VK_OEM_MINUS) || KeyPressed(VK_SUBTRACT))
	{
		auto ov = rt->GetOverride(target.GetChars(), true);
		ov->emissiveScale = ov->emissiveScale - step < 0 ? 0 : ov->emissiveScale - step;
		ov->hasEmissive = true;
	}
	if (KeyPressed(VK_OEM_PLUS) || KeyPressed(VK_ADD))
	{
		auto ov = rt->GetOverride(target.GetChars(), true);
		ov->emissiveScale += step;
		ov->hasEmissive = true;
	}
	if (KeyPressed('F'))
	{
		auto ov = rt->GetOverride(target.GetChars(), true);
		ov->fullEmissive = !ov->fullEmissive;
	}
	if (KeyPressed('G'))
	{
		auto ov = rt->GetOverride(target.GetChars(), true);
		ov->lightTransparent = !ov->lightTransparent;
	}
	if (KeyPressed(VK_F5))
		rt->SaveOverrides();
}

void RTXEditor_RenderUI(D3D12RenderDevice* device)
{
	if (!sImGuiFrameOpen) return;
	sImGuiFrameOpen = false;
	ImGui::Render();
	ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), device->GetCommandList());
	device->RebindDescriptorHeaps();
}
