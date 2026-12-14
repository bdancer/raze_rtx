#pragma once

#include "serializer.h"
#include "coreplayer.h"
#include "d_net.h"

enum : unsigned
{
	CS_CANCROUCH = 1,
	CS_DISABLETOGGLE = 2,
};

enum : unsigned
{
	VEH_CANMOVE = 1,
	VEH_CANTURN = 2,
	VEH_SCALETURN = 4,
};

class GameInput
{
	/*
	// Turbo turn time.
	Blood:     24 * 30 = 720;
	Duke: 120 / 8 * 30 = 450;
	SW:   120 / 8 * 40 = 600;
	Exhumed: N/A;
	Average: 590.;
	*/
	enum
	{
		BUILDTICRATE = 120,
		TURBOTURNBASE = 590,
	};

	// Input received from the OS.
	float joyAxes[NUM_JOYAXIS];
	FVector2 mouseInput;

	// Internal variables when generating a packet.
	InputPacket inputBuffer;
	ESyncBits ActionsToSend;
	double turnheldtime;
	double scaleAdjust;
	bool syncinput;
	bool slowFrame = false;		// last frame took longer than a tic
	int WeaponToSend;
	int dpad_lock;
	int keymove;

	// Turn speed doubling after x amount of tics.
	void updateTurnHeldAmt()
	{
		turnheldtime += getTicrateScale(BUILDTICRATE * scaleAdjust);
	}
	bool isTurboTurnTime()
	{
		return turnheldtime >= getTicrateScale(TURBOTURNBASE);
	}

	// Prototypes for private member functions.
	void processInputBits();

public:
	// Bit sender updates.
	void SendWeapon(const int weapon)
	{
		WeaponToSend = weapon;
	}
	void SendAction(const ESyncBits action)
	{
		ActionsToSend |= action;
	}

	// Clear all values within this object.
	void Clear()
	{
		memset(this, 0, sizeof(*this));
	}

	// Receives mouse input from OS for processing.
	void MouseAddToPos(float x, float y)
	{
		mouseInput.X += x;
		mouseInput.Y += y;
	}

	// Receives the current input scale from the engine's main loop.
	void UpdateInputScale()
	{
		const double frac = I_GetInputFrac();	// frame length, in tics
		// Unsynchronised input turns the view directly once per frame, but
		// processMovement only does that while scaleAdjust < 1 - that is,
		// while a frame is shorter than a tic. Below the tic rate the branch
		// never runs and mouse look is silently dropped, while keyboard
		// turning survives because held buttons are re-read every tic.
		// Synchronised input applies angles through the tic system instead
		// and works at any frame rate, so fall back to it.
		// Hysteresis: sitting exactly on the tic boundary, a bare threshold
		// flips the input mode every single frame, which spams the log and
		// keeps swapping how the view is turned while the player is aiming.
		const bool wasSlow = slowFrame;
		slowFrame = wasSlow ? (frac >= 0.8) : (frac >= 1.0);
		if (slowFrame != wasSlow)
		{
			Printf("input: %s (frame %.2f tics)\n", slowFrame
				? "frame slower than a tic - using synchronised input so mouse look survives"
				: "frame faster than a tic - unsynchronised input", frac);
		}
		scaleAdjust = !SyncInput() ? frac : 1;
	}

	// Handling of whether to allow unsynchronised input.
	bool SyncInput()
	{
		return syncinput || cl_syncinput || cl_capfps || slowFrame;
	}
	void ForceInputSync(const int pnum)
	{
		if (pnum == myconnectindex)
		{
			syncinput = true;
		}
	}
	void ResetInputSync()
	{
		syncinput = false;
	}

	// Prototypes for large member functions.
	void processMovement(const double turnscale = 1, const bool allowstrafe = true, const int drink_amt = 0);
	void processVehicle(const double baseVel, const double velScale, const unsigned flags);
	void getInput(InputPacket* packet = nullptr);
	void resetCrouchToggle();
};

extern GameInput gameInput;
