//-------------------------------------------------------------------------
/*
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
//
// On-screen touch controls for phones: a floating move stick on the left, drag to look on the right, round buttons
// for Fire, Use, Jump and Crouch, Menu and Map, and pills for the weapon and the inventory item. Fingers become the
// input a keyboard, a mouse and a game controller would give: buttons, console commands, mouse moves and the
// controller's move axes. The layout and the gestures are in touchgestures.h.
//
//-------------------------------------------------------------------------

#include "touchcontrols.h"
#include "touchgestures.h"
#include "c_buttons.h"
#include "c_console.h"
#include "c_cvars.h"
#include "c_dispatch.h"
#include "d_eventbase.h"
#include "d_gui.h"
#include "gamecvars.h"
#include "gamestate.h"
#include "gamestruct.h"
#include "keydef.h"
#include "m_joy.h"
#include "menustate.h"
#include "texturemanager.h"
#include "v_2ddrawer.h"
#include "v_draw.h"
#include "v_font.h"
#include "v_video.h"

CVARD(Bool, touch_enable, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "on-screen touch controls on/off")
CUSTOM_CVARD(Float, touch_opacity, 1.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "how visible the touch controls are, 0.2..1")
{
	if (self < 0.2f) self = 0.2f;
	else if (self > 1.f) self = 1.f;
}
CUSTOM_CVARD(Float, touch_size, 1.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "size of the touch controls, 0.75..1.25")
{
	if (self < 0.75f) self = 0.75f;
	else if (self > 1.25f) self = 1.25f;
}
CVARD(Float, touch_lookspeed, 1.f, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "how fast dragging on the screen turns the view")
CVARD(Bool, touch_lefthanded, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG, "touch controls: the stick on the right, buttons on the left")
CVARD(Bool, touch_debug, false, 0, "print where each finger lands and what it works")

EXTERN_CVAR(Float, m_sensitivity_x)
EXTERN_CVAR(Float, m_sensitivity_y)
EXTERN_CVAR(Bool, invertmouse)
EXTERN_CVAR(Bool, invertmousex)

static TouchGestures gestures;
static bool visible = true;
static bool pressed[NUM_TOUCHCONTROLS];
// pressed since the last frame was drawn: a tap shorter than a frame still reaches the game
static bool fresh[NUM_TOUCHCONTROLS];

// a key number no keyboard has, so the buttons the controls hold are told apart from those that keys hold
static constexpr int TOUCH_KEY = NUM_KEYS + 1;

//---------------------------------------------------------------------------
//
// input
//
//---------------------------------------------------------------------------

static void SetUp()
{
	gestures.width = screen->GetWidth();
	gestures.height = screen->GetHeight();
	gestures.size = touch_size;
	gestures.mirror = touch_lefthanded;
}

static void PostKey(int type, int key)
{
	event_t ev = {};
	ev.type = type;
	ev.data1 = key;
	D_PostEvent(&ev);
}

static void PostGui(int subtype, double x, double y)
{
	event_t ev = {};
	ev.type = EV_GUI_Event;
	ev.subtype = subtype;
	ev.data1 = int16_t(x);
	ev.data2 = int16_t(y);
	D_PostEvent(&ev);
}

// what holding a control holds down, as the action a key bound to it would hold
static const char* ButtonName(int control)
{
	switch (control)
	{
	case TC_Fire: return "Fire";
	case TC_Use: return "Open";
	case TC_Jump: return "Jump";
	case TC_Crouch: return "Crouch";
	case TC_Stick: return "Run";
	default: return nullptr;
	}
}

// presses and releases the buttons so that they match the fingers on the screen
static void SyncButtons(bool frame = false)
{
	for (int control : { TC_Fire, TC_Use, TC_Jump, TC_Crouch, TC_Stick })
	{
		// the menu resets the buttons when it opens: nothing stays held under it
		bool want = visible && gestures.Held(control) && !System_WantGuiCapture();
		if (control == TC_Stick)
		{
			// pushing the stick to its edge runs, unless the game always runs anyway
			double forward, side;
			bool run;
			gestures.Stick(forward, side, run);
			want = want && run && !cl_autorun;
		}
		if (frame) fresh[control] = false;
		if (want == pressed[control] || (!want && fresh[control])) continue;
		pressed[control] = want;
		fresh[control] = want;
		auto button = buttonMap.FindButton(ButtonName(control));
		if (!button) continue;
		if (want)
		{
			button->PressKey(TOUCH_KEY);
			if (button->PressHandler) button->PressHandler();
		}
		else
		{
			button->ReleaseKey(TOUCH_KEY);
			if (button->ReleaseHandler) button->ReleaseHandler();
		}
	}
}

// what touching a control does once
static void Tap(int control, double x, double y)
{
	switch (control)
	{
	case TC_Menu:
		PostKey(EV_KeyDown, KEY_ESCAPE);
		PostKey(EV_KeyUp, KEY_ESCAPE);
		break;
	case TC_Map: AddCommandString("togglemap"); break;
	case TC_WeapPrev: AddCommandString("weapprev"); break;
	case TC_WeapNext: AddCommandString("weapnext"); break;
	case TC_InvUse: AddCommandString("invuse"); break;
	case TC_InvNext: AddCommandString("invnext"); break;
	case TC_Pointer:
		PostGui(EV_GUI_MouseMove, x, y);
		PostGui(EV_GUI_LButtonDown, x, y);
		break;
	case TC_Tap:
		// the title screen opens the menu with Escape (a mouse click there works only while the menu is open);
		// cutscenes and intermissions go on at any key
		PostKey(EV_KeyDown, gamestate == GS_MENUSCREEN ? KEY_ESCAPE : KEY_MOUSE1);
		PostKey(EV_KeyUp, gamestate == GS_MENUSCREEN ? KEY_ESCAPE : KEY_MOUSE1);
		break;
	}
}

void Touch_Finger(int type, int64_t finger, float fx, float fy)
{
	SetUp();
	// the one place that turns a finger into a point on the screen
	const double x = fx * gestures.width, y = fy * gestures.height;

	if (type == TOUCH_DOWN)
	{
		int control = TC_None;
		if (System_WantGuiCapture()) control = TC_Pointer;
		else if (gamestate != GS_LEVEL) control = TC_Tap;
		else if (!touch_enable) return;
		else visible = true;
		control = gestures.Down(finger, x, y, control);
		if (touch_debug) Printf("touch %d at %.0f, %.0f of %.0f x %.0f (%.3f, %.3f): control %d\n", int(finger), x, y,
			gestures.width, gestures.height, fx, fy, control);
		Tap(control, x, y);
	}
	else if (type == TOUCH_MOVE)
	{
		const double lookx = gestures.lookX, looky = gestures.lookY;
		const int control = gestures.Move(finger, x, y);
		if (control == TC_Pointer) PostGui(EV_GUI_MouseMove, x, y);

		// drags to look become mouse moves, as PostMouseMove makes them
		event_t ev = {};
		ev.x = float((gestures.lookX - lookx) * touch_lookspeed * m_sensitivity_x);
		ev.y = float(-(gestures.lookY - looky) * touch_lookspeed * m_sensitivity_y);
		gestures.lookX = gestures.lookY = 0;
		if (invertmousex) ev.x = -ev.x;
		if (invertmouse) ev.y = -ev.y;
		if ((ev.x || ev.y) && gamestate == GS_LEVEL && !System_WantGuiCapture())
		{
			ev.type = EV_Mouse;
			D_PostEvent(&ev);
		}
	}
	else
	{
		const int control = gestures.Up(finger);
		if (control == TC_Pointer) PostGui(EV_GUI_LButtonUp, x, y);
	}
	SyncButtons();
}

void Touch_Release()
{
	gestures.Clear();
	SyncButtons();
}

void Touch_Hide()
{
	visible = false;
	Touch_Release();
}

void Touch_AddAxes(float* axes)
{
	double forward, side;
	bool run;
	gestures.Stick(forward, side, run);
	axes[JOYAXIS_Forward] += float(forward);
	axes[JOYAXIS_Side] += float(side);
}

//---------------------------------------------------------------------------
//
// drawing: frosted glass circles and pills with smooth edges, white icons and Inter letters. The icons and letters
// come from raze.pk3 (touch/ and fonts/touch*, made by sailfish/touchassets.py) at the size they have on the
// 2272 x 1032 screen, so there they are drawn pixel for pixel.
//
//---------------------------------------------------------------------------

static double opacity, scale;

static PalEntry Color(int r, int g, int b, double a)
{
	return PalEntry(uint8_t(clamp(a * opacity, 0., 1.) * 255), r, g, b);
}

static PalEntry Clear(PalEntry color)
{
	color.a = 0;
	return color;
}

// the outline of a shape with round ends (a circle when w == h), moved inwards by inset, outwards when it is negative
static void Outline(const TouchShape& s, double inset, TArray<DVector2>& points)
{
	enum { STEPS = 48 };	// per half circle
	const double r = max(s.h - inset, 0.), half = s.w - s.h;
	for (int end = 0; end < 2; end++)
	{
		const double cx = end ? s.x - half : s.x + half;
		for (int i = 0; i <= STEPS; i++)
		{
			const double a = (end + double(i) / STEPS) * M_PI - M_PI / 2;
			points.Push(DVector2(cx + r * cos(a), s.y + r * sin(a)));
		}
	}
}

// the band between two outlines, its color going from color0 at inset0 to color1 at inset1: a band one pixel wide
// from a color to clear is a smooth edge. Untextured triangles: F2DDrawer::AddPoly needs a texture, so this builds
// the command as AddThickLine does.
static void Band(const TouchShape& s, double inset0, PalEntry color0, double inset1, PalEntry color1)
{
	TArray<DVector2> points;
	Outline(s, inset0, points);
	const int n = points.Size();
	Outline(s, inset1, points);

	F2DDrawer::RenderCommand dg;
	dg.mType = F2DDrawer::DrawTypeTriangles;
	dg.mVertCount = points.Size();
	dg.mVertIndex = (int)twod->mVertices.Reserve(points.Size());
	dg.mRenderStyle = LegacyRenderStyles[STYLE_Translucent];
	for (int i = 0; i < 2 * n; i++)
	{
		twod->mVertices[dg.mVertIndex + i].Set(points[i].X, points[i].Y, 0, 0, 0, i < n ? color0 : color1);
	}
	dg.useTransform = true;
	dg.transform = twod->transform;
	dg.transform.Cells[0][2] += twod->offset.X;
	dg.transform.Cells[1][2] += twod->offset.Y;
	dg.mIndexIndex = twod->mIndices.Size();
	dg.mIndexCount = n * 6;
	for (int i = 0; i < n; i++)
	{
		const int j = (i + 1) % n;
		for (int k : { i, j, n + i, j, n + j, n + i }) twod->mIndices.Push(dg.mVertIndex + k);
	}
	twod->AddCommand(&dg);
}

static void Fill(const TouchShape& s, PalEntry color)
{
	Band(s, s.h, color, 0.5, color);
	Band(s, 0.5, color, -0.5, Clear(color));
}

// a line along the inside of the edge
static void Rim(const TouchShape& s, double thickness, PalEntry color)
{
	thickness = max(thickness, 1.);
	Band(s, -0.5, Clear(color), 0.5, color);
	Band(s, 0.5, color, thickness - 0.5, color);
	Band(s, thickness - 0.5, color, thickness + 0.5, Clear(color));
}

// light (or shade) around the shape, fading out over width pixels
static void Glow(const TouchShape& s, double width, PalEntry color)
{
	Band(s, 0, color, -width, Clear(color));
}

// frosted glass: a tinted fill and a thin light rim
static void Glass(const TouchShape& s, PalEntry fill, PalEntry edge)
{
	Fill(s, fill);
	Rim(s, 2.7 * scale, edge);
}

static TouchShape Circle(double x, double y, double r)
{
	return { x, y, r, r };
}

// touch/<name>.png from raze.pk3, centered on x, y
static void Picture(const char* name, double x, double y, double alpha = 1)
{
	const FTextureID id = TexMan.CheckForTexture(FStringf("touch/%s.png", name).GetChars(), ETextureType::MiscPatch);
	if (!id.isValid()) return;
	FGameTexture* tex = TexMan.GetGameTexture(id);
	const double w = tex->GetDisplayWidth() * scale, h = tex->GetDisplayHeight() * scale;
	DrawTexture(twod, tex, round(x - w / 2), round(y - h / 2), DTA_DestWidthF, w, DTA_DestHeightF, h,
		DTA_Alpha, clamp(alpha * opacity, 0., 1.), TAG_DONE);
}

// a line of text centered on x, y with a shadow under it, made smaller when it is wider than width
static void Text(const char* text, double x, double y, bool small, double alpha, double width = 0)
{
	FFont* font = V_GetFont(small ? "touchsmall" : "touchfont");
	double k = scale;
	if (!font)
	{
		// raze.pk3 without the letters: the console's, as high
		font = NewConsoleFont;
		k *= (small ? 33. : 42.) / font->GetHeight();
	}
	const double textwidth = font->StringWidth(text);
	if (width > 0 && textwidth * k > width) k = width / textwidth;
	x = round(x - textwidth * k / 2);
	y = round(y - font->GetHeight() * k / 2);
	DrawText(twod, font, CR_UNTRANSLATED, x, y + max(1., round(2 * k)), text, DTA_ScaleX, k, DTA_ScaleY, k,
		DTA_Color, 0xff000000u, DTA_Alpha, clamp(alpha * opacity * 0.45, 0., 1.), TAG_DONE);
	DrawText(twod, font, CR_UNTRANSLATED, x, y, text, DTA_ScaleX, k, DTA_ScaleY, k,
		DTA_Alpha, clamp(alpha * opacity, 0., 1.), TAG_DONE);
}

// a name with a smaller figure under it, or the name alone when there is no figure
static void Label(const char* name, const FString& figure, double x, double y, double width, double alpha)
{
	if (figure.IsEmpty())
	{
		Text(name, x, y, false, alpha, width);
		return;
	}
	Text(name, x, y - 15 * scale, false, alpha, width);
	Text(figure.GetChars(), x, y + 21 * scale, true, alpha * 0.85, width);
}

void Touch_Draw()
{
	SyncButtons(true);
	if (!touch_enable || !visible || gamestate != GS_LEVEL || System_WantGuiCapture()) return;
	SetUp();
	opacity = touch_opacity;
	scale = gestures.Scale() * gestures.size;

	TouchHudInfo info;
	gi->GetTouchHudInfo(info);

	const PalEntry glass = Color(10, 12, 20, 0.34), edge = Color(255, 255, 255, 0.38);

	// the move stick, while a thumb holds it
	if (auto f = gestures.FindControl(TC_Stick))
	{
		const double r = gestures.StickSize(), k = TouchGestures::KnobRadius * scale;
		double dx = f->x - gestures.stickX, dy = f->y - gestures.stickY;
		const double d = sqrt(dx * dx + dy * dy);
		if (d > r - k) dx *= (r - k) / d, dy *= (r - k) / d;
		Glass(Circle(gestures.stickX, gestures.stickY, r), Color(10, 12, 20, 0.18), Color(255, 255, 255, 0.35));
		const TouchShape knob = Circle(gestures.stickX + dx, gestures.stickY + dy, k);
		Glow(knob, 14 * scale, Color(0, 0, 0, 0.3));
		Fill(knob, Color(255, 255, 255, 0.32));
		Rim(knob, 3.2 * scale, Color(255, 255, 255, 0.8));
	}

	// Fire: a crosshair, brighter while held
	TouchShape shape = gestures.Shape(TC_Fire);
	Glass(shape, Color(247, 118, 142, pressed[TC_Fire] ? 0.5 : 0.3), Color(255, 170, 185, 0.75));
	Picture("fire", shape.x, shape.y);

	// Use: green when there is something to use in front, faint when there is nothing
	shape = gestures.Shape(TC_Use);
	if (info.usable == 0)
	{
		Glass(shape, Color(10, 12, 20, 0.25 * 0.55), Color(255, 255, 255, 0.22 * 0.55));
		Text("Use", shape.x, shape.y, false, 0.55);
	}
	else
	{
		if (info.usable > 0) Glow(shape, 32 * scale, Color(158, 206, 106, 0.45));
		Glass(shape, info.usable > 0 ? Color(158, 206, 106, 0.32) : glass,
			info.usable > 0 ? Color(200, 240, 160, 0.85) : edge);
		Text("Use", shape.x, shape.y, false, 1);
	}

	static const struct { int control; const char* icon; } buttons[] = {
		{ TC_Jump, "jump" }, { TC_Crouch, "crouch" }, { TC_Menu, "menu" }, { TC_Map, "map" } };
	for (auto& button : buttons)
	{
		shape = gestures.Shape(button.control);
		Glass(shape, glass, edge);
		Picture(button.icon, shape.x, shape.y);
	}

	// the weapon: previous and next at the ends, its name and ammo between
	shape = gestures.Shape(TC_Weapon);
	Glass(shape, glass, edge);
	Picture("prev", shape.x - shape.w + shape.h * 0.6, shape.y, 0.9);
	Picture("next", shape.x + shape.w - shape.h * 0.6, shape.y, 0.9);
	Label(info.weapon.IsNotEmpty() ? info.weapon.GetChars() : "Weapon",
		info.ammo >= 0 ? FStringf("%d", info.ammo) : FString(),
		shape.x, shape.y, 2 * (shape.w - shape.h * 0.95), 1);

	// the inventory item: tap uses it, the arrow at the end picks the next one
	shape = gestures.Shape(TC_Inventory);
	Glass(shape, glass, edge);
	Picture("pick", shape.x + shape.w - shape.h * 0.55, shape.y, 0.9);
	Label(info.item.IsNotEmpty() ? info.item.GetChars() : "Item",
		info.itemPercent >= 0 ? FStringf("%d%%", info.itemPercent) : FString(),
		shape.x - shape.h * 0.275, shape.y, 2 * shape.w - shape.h * 1.45, info.item.IsNotEmpty() ? 1 : 0.6);
}
