#pragma once
//
// On-screen touch controls: where each control sits and what each finger does. No engine code here, so
// sailfish/touchtest.cpp can test it alone; touchcontrols.cpp connects it to the game's input and draws it.
//
// The layout is made for a 2272 x 1032 landscape phone screen with a camera cutout in the middle of one short edge
// (x 0..66, y 310..724 when it is on the left). Other screen sizes scale it. No control comes within 43 pixels of the
// cutout on either short edge, so the phone may be held either way round.
//

#include <math.h>
#include <stdint.h>

enum ETouchControl
{
	TC_None,
	TC_Stick,		// the floating move stick, left part of the screen
	TC_Look,		// drag to look, right part of the screen
	TC_Fire,
	TC_Use,
	TC_Jump,
	TC_Crouch,
	TC_Menu,
	TC_Map,
	TC_Weapon,		// the weapon pill; its halves are TC_WeapPrev and TC_WeapNext
	TC_Inventory,	// the inventory pill; its arrow end is TC_InvNext, the rest TC_InvUse
	TC_WeapPrev,
	TC_WeapNext,
	TC_InvUse,
	TC_InvNext,
	TC_Pointer,		// a finger that works the menu like a mouse
	TC_Tap,			// a finger on any other screen (intermissions): a key press
	NUM_TOUCHCONTROLS
};

struct TouchShape
{
	double x, y;	// center
	double w, h;	// half width and half height; round buttons have w == h, pills have round ends of radius h
};

struct TouchGestures
{
	static constexpr double RefWidth = 2272, RefHeight = 1032;
	static constexpr double CutoutWidth = 66, CutoutTop = 310, CutoutBottom = 724, CutoutMargin = 43;
	static constexpr double StickRadius = 187.4, KnobRadius = 63.6;
	static constexpr double StickSide = 0.45;	// fingers landing left of this part of the width move
	static constexpr double DeadZone = 0.08, RunZone = 0.92;
	enum { MaxFingers = 10 };

	struct Finger
	{
		int64_t id;
		int control;
		double x, y;
	};

	// set before use
	double width = RefWidth, height = RefHeight;
	double size = 1;		// scales every control around its center
	bool mirror = false;	// left-handed: controls swap sides

	Finger fingers[MaxFingers];
	int numfingers = 0;
	double stickX = 0, stickY = 0;	// the stick's center while a finger holds it
	double lookX = 0, lookY = 0;	// drags to look since the caller last took them

	double Scale() const
	{
		return fmin(width / RefWidth, height / RefHeight);
	}

	TouchShape Shape(int control) const
	{
		// from the approved mockup: centers and half sizes on the 2272 x 1032 screen, right-handed
		static const TouchShape layout[] = {
			{ 0, 0, 0, 0 }, { 0, 0, 0, 0 }, { 0, 0, 0, 0 },
			{ 2040.3, 634.0, 118.1, 118.1 },	// Fire
			{ 1872.1, 376.5, 77.2, 77.2 },		// Use
			{ 1878.9, 890.8, 70.4, 70.4 },		// Jump
			{ 2101.6, 901.2, 70.4, 70.4 },		// Crouch
			{ 181.7, 111.3, 54.5, 54.5 },		// Menu
			{ 318.1, 111.3, 54.5, 54.5 },		// Map
			{ 1919.8, 111.0, 249.9, 54.2 },		// Weapon
			{ 524.9, 111.0, 125.0, 54.2 },		// Inventory
		};
		if (control < TC_Fire || control > TC_Inventory) return { 0, 0, 0, 0 };
		const TouchShape &ref = layout[control];
		const double s = Scale() * size;
		TouchShape shape = { ref.x * width / RefWidth, ref.y * height / RefHeight, ref.w * s, ref.h * s };
		if (mirror) shape.x = width - shape.x;

		// keep clear of the cutout, wherever it is: a larger size pushes controls away from the short edges
		const double sy = height / RefHeight, margin = CutoutMargin * Scale();
		const double cutout = CutoutWidth * width / RefWidth + margin;
		if (shape.y + shape.h > CutoutTop * sy - margin && shape.y - shape.h < CutoutBottom * sy + margin)
		{
			if (shape.x - shape.w < cutout) shape.x = cutout + shape.w;
			if (shape.x + shape.w > width - cutout) shape.x = width - cutout - shape.w;
		}
		return shape;
	}

	bool Inside(int control, double x, double y, double slack = 1) const
	{
		const TouchShape s = Shape(control);
		const double dx = fmax(fabs(x - s.x) - (s.w - s.h), 0.), dy = y - s.y;
		return dx * dx + dy * dy <= s.h * s.h * slack * slack;
	}

	int HitTest(double x, double y) const
	{
		for (int c = TC_Fire; c <= TC_Map; c++)
		{
			if (Inside(c, x, y, 1.2)) return c;
		}
		if (Inside(TC_Weapon, x, y, 1.1))
		{
			return x < Shape(TC_Weapon).x ? TC_WeapPrev : TC_WeapNext;
		}
		if (Inside(TC_Inventory, x, y, 1.1))
		{
			const TouchShape s = Shape(TC_Inventory);
			return x > s.x + s.w * 0.4 ? TC_InvNext : TC_InvUse;
		}
		const bool left = mirror ? x > width * (1 - StickSide) : x < width * StickSide;
		return left ? TC_Stick : TC_Look;
	}

	double StickSize() const
	{
		return StickRadius * Scale() * size;
	}

	Finger *Find(int64_t id)
	{
		for (int i = 0; i < numfingers; i++)
		{
			if (fingers[i].id == id) return &fingers[i];
		}
		return nullptr;
	}

	Finger *FindControl(int control)
	{
		for (int i = 0; i < numfingers; i++)
		{
			if (fingers[i].control == control) return &fingers[i];
		}
		return nullptr;
	}

	bool Held(int control) const
	{
		for (int i = 0; i < numfingers; i++)
		{
			if (fingers[i].control == control) return true;
		}
		return false;
	}

	// A finger touches the screen: returns what it works, which stays the same until it lifts. control: TC_Pointer
	// or TC_Tap when the game is not being played, otherwise TC_None to find the control under the finger.
	int Down(int64_t id, double x, double y, int control = TC_None)
	{
		if (Find(id)) Up(id);
		if (numfingers == MaxFingers) return TC_None;
		if (control == TC_None) control = HitTest(x, y);
		if (control == TC_Stick)
		{
			if (Held(TC_Stick)) control = TC_Look;	// one stick: a second thumb there looks instead
			else stickX = x, stickY = y;
		}
		fingers[numfingers++] = { id, control, x, y };
		return control;
	}

	// returns the finger's control
	int Move(int64_t id, double x, double y)
	{
		Finger *f = Find(id);
		if (!f) return TC_None;
		if (f->control == TC_Look || f->control == TC_Fire)
		{
			lookX += x - f->x;
			lookY += y - f->y;
		}
		else if (f->control == TC_Stick)
		{
			// past the edge the stick follows the finger
			const double dx = x - stickX, dy = y - stickY, d = sqrt(dx * dx + dy * dy), r = StickSize();
			if (d > r)
			{
				stickX += dx * (1 - r / d);
				stickY += dy * (1 - r / d);
			}
		}
		f->x = x;
		f->y = y;
		return f->control;
	}

	// returns the control the finger worked
	int Up(int64_t id)
	{
		Finger *f = Find(id);
		if (!f) return TC_None;
		const int control = f->control;
		*f = fingers[--numfingers];
		return control;
	}

	void Clear()
	{
		numfingers = 0;
		lookX = lookY = 0;
	}

	// the stick as a game controller's axes: forward and side (positive = left) in -1..1; run: pushed to the edge
	void Stick(double &forward, double &side, bool &run)
	{
		forward = side = 0;
		run = false;
		const Finger *f = FindControl(TC_Stick);
		if (!f) return;
		const double r = StickSize(), dx = (f->x - stickX) / r, dy = (f->y - stickY) / r;
		const double d = sqrt(dx * dx + dy * dy);
		if (d < DeadZone) return;
		forward = -dy / fmax(d, 1.);
		side = -dx / fmax(d, 1.);
		run = d >= RunZone;
	}
};
