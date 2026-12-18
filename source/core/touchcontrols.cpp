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
static void SyncButtons()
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
		if (want == pressed[control]) continue;
		pressed[control] = want;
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
// drawing: frosted glass circles and pills, white line icons
//
//---------------------------------------------------------------------------

static double opacity;

static PalEntry Color(int r, int g, int b, double a)
{
	return PalEntry(uint8_t(clamp(a * opacity, 0., 1.) * 255), r, g, b);
}

// untextured triangles: F2DDrawer::AddPoly needs a texture, so this builds the command as AddThickLine does
static void AddTriangles(const TArray<DVector2>& points, const TArray<int>& indices, PalEntry color)
{
	F2DDrawer::RenderCommand dg;
	dg.mType = F2DDrawer::DrawTypeTriangles;
	dg.mVertCount = points.Size();
	dg.mVertIndex = (int)twod->mVertices.Reserve(points.Size());
	dg.mRenderStyle = LegacyRenderStyles[STYLE_Translucent];
	for (unsigned i = 0; i < points.Size(); i++)
	{
		twod->mVertices[dg.mVertIndex + i].Set(points[i].X, points[i].Y, 0, 0, 0, color);
	}
	dg.useTransform = true;
	dg.transform = twod->transform;
	dg.transform.Cells[0][2] += twod->offset.X;
	dg.transform.Cells[1][2] += twod->offset.Y;
	dg.mIndexIndex = twod->mIndices.Size();
	dg.mIndexCount = indices.Size();
	for (int i : indices) twod->mIndices.Push(dg.mVertIndex + i);
	twod->AddCommand(&dg);
}

// the outline of a shape with round ends (a circle when w == h), inset by the given amount
static void Outline(const TouchShape& s, double inset, TArray<DVector2>& points)
{
	enum { STEPS = 24 };	// per half circle
	const double r = s.h - inset, half = s.w - s.h;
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

static void Fill(const TouchShape& s, PalEntry color)
{
	TArray<DVector2> points;
	TArray<int> indices;
	points.Push(DVector2(s.x, s.y));
	Outline(s, 0, points);
	const int n = points.Size() - 1;
	for (int i = 0; i < n; i++)
	{
		indices.Push(0);
		indices.Push(1 + i);
		indices.Push(1 + (i + 1) % n);
	}
	AddTriangles(points, indices, color);
}

static void Ring(const TouchShape& s, double thickness, PalEntry color)
{
	TArray<DVector2> points;
	TArray<int> indices;
	Outline(s, 0, points);
	Outline(s, thickness, points);
	const int n = points.Size() / 2;
	for (int i = 0; i < n; i++)
	{
		const int j = (i + 1) % n;
		for (int k : { i, j, n + i, j, n + j, n + i }) indices.Push(k);
	}
	AddTriangles(points, indices, color);
}

static TouchShape Circle(double x, double y, double r)
{
	return { x, y, r, r };
}

// a glass shape: tinted fill and a light edge
static void Glass(const TouchShape& s, PalEntry fill, PalEntry edge)
{
	Fill(s, fill);
	Ring(s, max(2., s.h * 0.025), edge);
}

// line icons drawn in a 24 x 24 box, as an SVG icon would be, filling 42% of a round button
struct IconLine
{
	double alpha;
	int count;
	double points[16];
};

static void Icon(const TouchShape& s, const IconLine* lines, int numlines)
{
	const double box = s.h * 2 * 0.42, unit = box / 24, thickness = 2 * unit;
	auto at = [&](double ix, double iy) { return DVector2(s.x + (ix - 12) * unit, s.y + (iy - 12) * unit); };
	for (int l = 0; l < numlines; l++)
	{
		const IconLine& line = lines[l];
		const PalEntry color = Color(255, 255, 255, line.alpha);
		for (int i = 0; i < line.count; i++)
		{
			const DVector2 p = at(line.points[i * 2], line.points[i * 2 + 1]);
			Fill(Circle(p.X, p.Y, thickness / 2), color);	// round joints and ends
			if (i > 0) twod->AddThickLine(at(line.points[i * 2 - 2], line.points[i * 2 - 1]), p, thickness, color, color.a);
		}
	}
}

static void Text(const char* text, double x, double y, double height, double alpha)
{
	FFont* font = NewConsoleFont;
	const double scale = height / font->GetHeight();
	x -= font->StringWidth(text) * scale / 2;
	y -= font->GetHeight() * scale / 2;
	for (int shadow = 1; shadow >= 0; shadow--)
	{
		const double offset = shadow * max(1., height / 12);
		DrawText(twod, font, shadow ? CR_BLACK : CR_UNTRANSLATED, x + offset, y + offset, text, DTA_ScaleX, scale, DTA_ScaleY, scale,
			DTA_Alpha, clamp(alpha * opacity * (shadow ? 0.5 : 1), 0., 1.), TAG_DONE);
	}
}

static void Chevron(double x, double y, double size, int dir, double thickness)
{
	// dir: -1 points left, 1 right, 2 down
	const PalEntry color = Color(255, 255, 255, 0.9);
	const DVector2 a = dir == 2 ? DVector2(x - size, y - size / 2) : DVector2(x - dir * size / 2, y - size);
	const DVector2 b = dir == 2 ? DVector2(x, y + size / 2) : DVector2(x + dir * size / 2, y);
	const DVector2 c = dir == 2 ? DVector2(x + size, y - size / 2) : DVector2(x - dir * size / 2, y + size);
	for (auto p : { a, b, c }) Fill(Circle(p.X, p.Y, thickness / 2), color);
	twod->AddThickLine(a, b, thickness, color, color.a);
	twod->AddThickLine(b, c, thickness, color, color.a);
}

void Touch_Draw()
{
	SyncButtons();
	if (!touch_enable || !visible || gamestate != GS_LEVEL || System_WantGuiCapture()) return;
	SetUp();
	opacity = touch_opacity;

	TouchHudInfo info;
	gi->GetTouchHudInfo(info);

	const double s = gestures.Scale() * gestures.size, text = 24 * s, small = 18 * s;
	const PalEntry glass = Color(10, 12, 20, 0.34), edge = Color(255, 255, 255, 0.38);

	// the move stick, while a thumb holds it
	if (auto f = gestures.FindControl(TC_Stick))
	{
		const double r = gestures.StickSize(), k = TouchGestures::KnobRadius * s;
		double dx = f->x - gestures.stickX, dy = f->y - gestures.stickY;
		const double d = sqrt(dx * dx + dy * dy);
		if (d > r - k) dx *= (r - k) / d, dy *= (r - k) / d;
		Glass(Circle(gestures.stickX, gestures.stickY, r), Color(10, 12, 20, 0.18), Color(255, 255, 255, 0.35));
		Glass(Circle(gestures.stickX + dx, gestures.stickY + dy, k), Color(255, 255, 255, 0.32), Color(255, 255, 255, 0.8));
	}

	static const IconLine fire[] = {
		{ 1, 2, { 12, 1, 12, 6 } }, { 1, 2, { 12, 18, 12, 23 } }, { 1, 2, { 1, 12, 6, 12 } }, { 1, 2, { 18, 12, 23, 12 } } };
	static const IconLine jump[] = { { 1, 3, { 6, 14, 12, 8, 18, 14 } }, { 0.55, 3, { 6, 20, 12, 14, 18, 20 } } };
	static const IconLine crouch[] = { { 1, 3, { 6, 6, 12, 12, 18, 6 } }, { 1, 2, { 4, 19, 20, 19 } } };
	static const IconLine menu[] = { { 1, 2, { 5, 7, 19, 7 } }, { 1, 2, { 5, 12, 19, 12 } }, { 1, 2, { 5, 17, 19, 17 } } };
	static const IconLine map[] = {
		{ 1, 8, { 3, 6, 9, 4, 15, 6, 21, 4, 21, 18, 15, 20, 9, 18, 3, 20 } }, { 1, 2, { 3, 20, 3, 6 } },
		{ 1, 2, { 9, 4, 9, 18 } }, { 1, 2, { 15, 6, 15, 20 } } };

	// Fire: a crosshair, the circle as a ring
	TouchShape shape = gestures.Shape(TC_Fire);
	Glass(shape, Color(247, 118, 142, pressed[TC_Fire] ? 0.5 : 0.3), Color(255, 170, 185, 0.75));
	const double unit = shape.h * 2 * 0.42 / 24;
	Ring(Circle(shape.x, shape.y, 9 * unit), 2 * unit, Color(255, 255, 255, 1));
	Icon(shape, fire, 4);

	// Use: green when there is something to use in front, faint when there is nothing
	shape = gestures.Shape(TC_Use);
	if (info.usable == 0)
	{
		Glass(shape, Color(10, 12, 20, 0.25 * 0.55), Color(255, 255, 255, 0.22 * 0.55));
		Text("Use", shape.x, shape.y, text, 0.55);
	}
	else
	{
		if (info.usable > 0) Ring(Circle(shape.x, shape.y, shape.h + 14 * s), 16 * s, Color(158, 206, 106, 0.3));
		Glass(shape, info.usable > 0 ? Color(158, 206, 106, 0.32) : glass, info.usable > 0 ? Color(200, 240, 160, 0.85) : edge);
		Text("Use", shape.x, shape.y, text, 1);
	}

	shape = gestures.Shape(TC_Jump);
	Glass(shape, glass, edge);
	Icon(shape, jump, 2);
	shape = gestures.Shape(TC_Crouch);
	Glass(shape, glass, edge);
	Icon(shape, crouch, 2);
	shape = gestures.Shape(TC_Menu);
	Glass(shape, glass, edge);
	Icon(shape, menu, 3);
	shape = gestures.Shape(TC_Map);
	Glass(shape, glass, edge);
	Icon(shape, map, 4);

	// the weapon: previous and next at the ends, its name and ammo between
	shape = gestures.Shape(TC_Weapon);
	Glass(shape, glass, edge);
	const double arrow = shape.h * 0.28, thick = max(2., 3 * s);
	Chevron(shape.x - shape.w + shape.h * 0.6, shape.y, arrow, -1, thick);
	Chevron(shape.x + shape.w - shape.h * 0.6, shape.y, arrow, 1, thick);
	const char* weapon = info.weapon.IsNotEmpty() ? info.weapon.GetChars() : "Weapon";
	if (info.ammo >= 0)
	{
		Text(weapon, shape.x, shape.y - small * 0.55, text, 1);
		Text(FStringf("%d", info.ammo).GetChars(), shape.x, shape.y + text * 0.6, small, 0.85);
	}
	else Text(weapon, shape.x, shape.y, text, 1);

	// the inventory item: tap uses it, the arrow at the end picks the next one
	shape = gestures.Shape(TC_Inventory);
	Glass(shape, glass, edge);
	Chevron(shape.x + shape.w - shape.h * 0.55, shape.y, arrow * 0.8, 2, thick);
	const double itemx = shape.x - shape.h * 0.3;
	const char* item = info.item.IsNotEmpty() ? info.item.GetChars() : "Item";
	if (info.itemPercent >= 0)
	{
		Text(item, itemx, shape.y - small * 0.55, text, 1);
		Text(FStringf("%d%%", info.itemPercent).GetChars(), itemx, shape.y + text * 0.6, small, 0.85);
	}
	else Text(item, itemx, shape.y, text, info.item.IsNotEmpty() ? 1 : 0.6);
}
