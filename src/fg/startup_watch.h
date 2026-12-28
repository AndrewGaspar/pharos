#pragma once

#include <cstdint>

namespace aco {

// Watches Frame Generation's start (D3D12 device + NGX, on a worker thread). NVIDIA's NGX init takes 0.4 s with
// a warm shader cache and 6-8 s without, and has been seen never to return (docs/FRAME_GENERATION.md, "A start
// that doesn't end"). The watch says so in the log and, in the lab, writes where the threads wait.
void startup_watch_begin();    // on the worker, before the first D3D12 or NGX call
void startup_watch_end();      // on the worker, when it is done
void startup_watch_present();  // on the presenting thread, once per real Present
// The start has taken longer than kStartupPatienceSeconds. It may still finish: then this is false again.
bool startup_overdue();
inline constexpr int kStartupPatienceSeconds = 20;

}  // namespace aco
