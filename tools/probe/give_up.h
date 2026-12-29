#pragma once
#include <windows.h>

#include <cstdio>

// Ends the process when something failed: at once, without a destructor or a DLL's goodbye. The GPU may still be at work, and what it
// uses is the driver's to clean up then, not ours to release. Nothing is tried again.
[[noreturn]] inline void give_up() {
  fflush(stdout);
  TerminateProcess(GetCurrentProcess(), 1);
  for (;;) Sleep(1000);
}
