// PSVR2 Clarity - GPL-3.0-or-later
// What the window writes into its log for finding faults: the computer, the games that come and go, and every five
// seconds while one runs, how hard the graphics card and the processor work.
#pragma once
#include <windows.h>
namespace nvr { DWORD WINAPI TraceThread(void* quit_event); }
