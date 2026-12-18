#pragma once

#include <stdint.h>

// on-screen touch controls (touchcontrols.cpp)
enum { TOUCH_DOWN, TOUCH_MOVE, TOUCH_UP };
void Touch_Finger(int type, int64_t finger, float x, float y);	// x, y: 0..1 across the window
void Touch_Hide();		// a key or a game controller was pressed: the controls go away until the next touch
void Touch_Release();	// the window lost the focus: every finger counts as lifted
void Touch_AddAxes(float* axes);	// the move stick, as a game controller's axes
void Touch_Draw();
