// A stand-in for NVIDIA's sl.interposer.dll in the probe's offline test: the four functions the probe
// wraps, with nothing behind them. Each remembers what it was called with, and returns a value of its
// own, so the test program can tell that calls arrive unchanged and results come back.
// In the second eye's test it also is the generator: slDLSSGSetOptions remembers the options it gets. And under the name of AMD's library it makes a
// queue, as that one does.
#include <d3d12.h>

#include "ports/anvil12_streamline_types.h"

using namespace anvil12;
namespace {
const void* g_seen[5];
unsigned g_calls;
int seen(int result, const void* a, const void* b, const void* c, const void* d, const void* e) {
  const void* now[5] = {a, b, c, d, e};
  memcpy(g_seen, now, sizeof(now));
  ++g_calls;
  return result;
}
const void* number(size_t n) { return reinterpret_cast<const void*>(n); }
char g_options[120];
unsigned g_reflex_limit;
int set_reflex(const void* options) { return memcpy(&g_reflex_limit, static_cast<const char*>(options) + 36, 4), 104; }
// As Reflex waits: until the limit has passed since the last time.
int reflex_sleep(const void*) {
  static LARGE_INTEGER last, hz;
  if (!hz.QuadPart) QueryPerformanceFrequency(&hz);
  const long long until = last.QuadPart + g_reflex_limit * hz.QuadPart / 1000000;
  while (QueryPerformanceCounter(&last), last.QuadPart < until) Sleep(1);
  return 105;
}
int set_options(const sl::Viewport*, const void* options) { return memcpy(g_options, options, sizeof(g_options)), 103; }
}  // namespace
extern "C" {
__declspec(dllexport) int slSetConstants(const sl::Constants* v, const sl::Token* t, const sl::Viewport* w) {
  return seen(101, v, t, w, nullptr, nullptr);
}
__declspec(dllexport) int slSetTag(const sl::Viewport* w, const sl::Tag* t, uint32_t n, void* list) {
  return seen(102, w, t, number(n), list, nullptr);
}
__declspec(dllexport) int slSetTagForFrame(const sl::Token* f, const sl::Viewport* w, const sl::Tag* t, uint32_t n, void* list) {
  return seen(0, f, w, t, number(n), list);
}
__declspec(dllexport) int slEvaluateFeature(uint32_t feature, const sl::Token* f, const sl::Base* const* in, uint32_t n, void* list) {
  return seen(0, number(feature), f, in, number(n), list);
}
__declspec(dllexport) int slGetFeatureFunction(uint32_t feature, const char* name, void** out) {
  if (feature == 3 && !strcmp(name, "slReflexSetOptions")) return *out = reinterpret_cast<void*>(set_reflex), 0;
  if (feature == 3 && !strcmp(name, "slReflexSleep")) return *out = reinterpret_cast<void*>(reflex_sleep), 0;
  const bool known = feature == 1000 && !strcmp(name, "slDLSSGSetOptions");
  if (known) *out = reinterpret_cast<void*>(set_options);
  return known ? 0 : 7;
}
__declspec(dllexport) unsigned standin_reflex() { return g_reflex_limit; }
__declspec(dllexport) const void* standin_options() { return g_options; }
__declspec(dllexport) ID3D12CommandQueue* standin_queue(ID3D12Device* device) {
  const D3D12_COMMAND_QUEUE_DESC d{};
  ID3D12CommandQueue* queue{};
  device->CreateCommandQueue(&d, IID_PPV_ARGS(&queue));
  return queue;
}
// Code of the game's that runs under the generator's.
__declspec(dllexport) void standin_around(void (*inside)()) { inside(), ++g_calls; }
__declspec(dllexport) unsigned standin_calls(const void** out) {
  memcpy(out, g_seen, sizeof(g_seen));
  return g_calls;
}
}
