#pragma once
#include <windows.h>

// Logs what the game hands to NVIDIA's Streamline, by wrapping the exports of sl.interposer.dll in memory.
// The probe calls these only while it is on ([probe] enabled=1).
namespace anvil12::streamline {
// Once, when sl.interposer.dll is loaded and before the game can look up its functions. Runs under the
// loader lock: patch memory only, no file access, no library loads.
void attach(HMODULE interposer);
// Around the captured frame, on the presenting thread.
void frame_begin(unsigned long long frame);
void frame_end();
}  // namespace anvil12::streamline
