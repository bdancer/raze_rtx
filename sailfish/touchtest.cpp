// Tests the touch controls' layout and gestures (source/core/touchgestures.h) without the game; build.py runs it:
// g++ -std=c++17 -Wall -Wextra -Werror -I source/core sailfish/touchtest.cpp -o touchtest && ./touchtest
#include <stdio.h>
#include <stdlib.h>
#include <initializer_list>
#include "touchgestures.h"

static int failures = 0;
#define CHECK(x) do { if (!(x)) { printf("%s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)

static bool Near(double a, double b)
{
	return fabs(a - b) < 1e-6;
}

// no control within 43 pixels of the cutout, on the left or the right short edge
static void CheckCutout(const TouchGestures &g)
{
	const double s = g.Scale(), margin = TouchGestures::CutoutMargin * s - 1e-6;
	const double cw = TouchGestures::CutoutWidth * g.width / TouchGestures::RefWidth;
	const double top = TouchGestures::CutoutTop * g.height / TouchGestures::RefHeight;
	const double bottom = TouchGestures::CutoutBottom * g.height / TouchGestures::RefHeight;
	for (int c = TC_Fire; c <= TC_Inventory; c++)
	{
		const TouchShape sh = g.Shape(c);
		for (double left : { 0., g.width - cw })
		{
			// distance from the control's bounding box to the cutout rectangle
			const double dx = fmax(fmax(left - (sh.x + sh.w), (sh.x - sh.w) - (left + cw)), 0.);
			const double dy = fmax(fmax(top - (sh.y + sh.h), (sh.y - sh.h) - bottom), 0.);
			if (dx * dx + dy * dy < margin * margin)
			{
				printf("control %d is %.1f px from the cutout (size %.2f, mirror %d)\n", c, sqrt(dx * dx + dy * dy), g.size, g.mirror);
				failures++;
			}
		}
		CHECK(sh.x - sh.w >= 0 && sh.x + sh.w <= g.width && sh.y - sh.h >= 0 && sh.y + sh.h <= g.height);
	}
}

int main()
{
	TouchGestures g;

	// the mockup's places
	CHECK(g.HitTest(2040, 634) == TC_Fire);
	CHECK(g.HitTest(1872, 376) == TC_Use);
	CHECK(g.HitTest(1879, 891) == TC_Jump);
	CHECK(g.HitTest(2101, 901) == TC_Crouch);
	CHECK(g.HitTest(182, 111) == TC_Menu);
	CHECK(g.HitTest(318, 111) == TC_Map);
	CHECK(g.HitTest(1700, 111) == TC_WeapPrev);
	CHECK(g.HitTest(2140, 111) == TC_WeapNext);
	CHECK(g.HitTest(450, 111) == TC_InvUse);
	CHECK(g.HitTest(630, 111) == TC_InvNext);
	CHECK(g.HitTest(500, 700) == TC_Stick);
	CHECK(g.HitTest(1400, 600) == TC_Look);

	// left-handed: everything swaps sides
	g.mirror = true;
	CHECK(g.HitTest(2272 - 2040, 634) == TC_Fire);
	CHECK(g.HitTest(2272 - 500, 700) == TC_Stick);
	CHECK(g.HitTest(500, 700) == TC_Look);
	CHECK(g.HitTest(2272 - 182, 111) == TC_Menu);
	g.mirror = false;

	// the stick: appears under the thumb, axes follow it, the edge runs, past the edge it follows the thumb
	double forward, side;
	bool run;
	CHECK(g.Down(1, 500, 700) == TC_Stick);
	g.Stick(forward, side, run);
	CHECK(forward == 0 && side == 0 && !run);
	const double r = g.StickSize();
	g.Move(1, 500, 700 - r / 2);
	g.Stick(forward, side, run);
	CHECK(Near(forward, 0.5) && Near(side, 0) && !run);
	g.Move(1, 500 + r, 700);
	g.Stick(forward, side, run);
	CHECK(Near(forward, 0) && Near(side, -1) && run);
	g.Move(1, 500 + 3 * r, 700);
	CHECK(Near(g.stickX, 500 + 2 * r) && Near(g.stickY, 700));
	g.Stick(forward, side, run);
	CHECK(Near(side, -1) && run);
	g.Move(1, 500 + 2 * r + 2, 700);	// inside the dead zone of the moved stick
	g.Stick(forward, side, run);
	CHECK(forward == 0 && side == 0 && !run);

	// a second thumb on the stick side looks instead
	CHECK(g.Down(2, 300, 600) == TC_Look);
	CHECK(g.Up(2) == TC_Look);
	CHECK(g.Up(1) == TC_Stick);
	g.Stick(forward, side, run);
	CHECK(forward == 0 && side == 0 && !run && g.numfingers == 0);

	// looking, and aiming with a drag that started on Fire
	g.lookX = g.lookY = 0;
	CHECK(g.Down(3, 1400, 600) == TC_Look);
	g.Move(3, 1410, 590);
	g.Move(3, 1430, 580);
	CHECK(Near(g.lookX, 30) && Near(g.lookY, -20));
	CHECK(g.Down(4, 2040, 634) == TC_Fire);
	CHECK(g.Held(TC_Fire));
	g.Move(4, 1800, 634);	// slides off Fire: still firing, and aiming
	CHECK(g.Held(TC_Fire) && Near(g.lookX, 30 - 240));
	CHECK(g.Up(4) == TC_Fire);
	CHECK(!g.Held(TC_Fire) && g.Held(TC_Look));
	CHECK(g.Up(3) == TC_Look);

	// a finger keeps its role; unknown fingers are ignored; a repeated id replaces the old finger
	CHECK(g.Down(5, 100, 100, TC_Pointer) == TC_Pointer);
	CHECK(g.Move(5, 2040, 634) == TC_Pointer);
	CHECK(g.Down(5, 2040, 634) == TC_Fire && g.numfingers == 1);
	CHECK(g.Move(99, 1, 1) == TC_None && g.Up(99) == TC_None);
	g.Clear();
	CHECK(g.numfingers == 0);

	// at most MaxFingers
	for (int i = 0; i < TouchGestures::MaxFingers; i++) CHECK(g.Down(100 + i, 1400, 600) == TC_Look);
	CHECK(g.Down(200, 1400, 600) == TC_None);
	g.Clear();

	// the cutout margin, at every size, both ways round, on this phone and a 16:9 screen
	// the whole screen, the window Sailfish OS gives (it keeps a strip by the cutout clear), a 16:9 screen
	for (double w : { 2272., 2186., 1920. })
	{
		g.width = w;
		g.height = w == 1920 ? 1080 : 1032;
		for (double size = 0.75; size <= 1.251; size += 0.05)
		{
			for (bool mirror : { false, true })
			{
				g.size = size;
				g.mirror = mirror;
				CheckCutout(g);
			}
		}
	}

	if (failures) printf("touchtest: %d failed\n", failures);
	else printf("touchtest: all passed\n");
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
