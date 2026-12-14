
#include "core/timer.h"
#include "core/widget.h"
#include "window/window.h"

Timer::Timer(Widget* owner) : OwnerObj(owner)
{
	NextTimerObj = owner->FirstTimerObj;
	if (NextTimerObj)
		NextTimerObj->PrevTimerObj = this;
	owner->FirstTimerObj = this;
}

Timer::~Timer()
{
	Stop();		// or it fires into the deleted owner
	if (PrevTimerObj)
		PrevTimerObj->NextTimerObj = NextTimerObj;
	if (NextTimerObj)
		NextTimerObj->PrevTimerObj = PrevTimerObj;
	if (OwnerObj->FirstTimerObj == this)
		OwnerObj->FirstTimerObj = NextTimerObj;
}

void Timer::Start(int timeoutMilliseconds, bool repeat)
{
	Stop();

	TimerId = DisplayWindow::StartTimer(timeoutMilliseconds, [=]() {
		if (!repeat)
			Stop();
		if (FuncExpired)
			FuncExpired();
	});
}

void Timer::Stop()
{
	if (TimerId != 0)
	{
		DisplayWindow::StopTimer(TimerId);
		TimerId = 0;
	}
}
