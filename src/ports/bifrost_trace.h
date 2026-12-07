#pragma once
#include <windows.h>

#include <cstdint>
#include <functional>

namespace bifrost {
int64_t now_us();
void wait_until(int64_t t_us);

// Present-call trace for pacing measurements. `touch <out>/fgtrace-start` records the next
// 1200 presents and writes <out>/fgtrace/presents.csv in tools/fg-pacing.py's format, with the GPU
// time the present's copy finished (gpu_us, 0 if unknown) as an extra column. Kinds: G generated,
// R real, N a frame presented without generation.
namespace trace {
// Game thread, once per game Present. drain: every recorded present has been submitted and its
// copy finished; gpu: the GPU time of event i's copy in now_us() microseconds (0 if unknown).
void poll(const std::function<void()>& drain, const std::function<int64_t(int)>& gpu);
// -1 when not tracing.
int begin(char kind, UINT64 frame, int64_t arrive, int gi, int gn, int64_t step, int64_t interval);
void end(int event, int64_t call, int64_t ret);
bool active();
}  // namespace trace
}  // namespace bifrost
