// A stand-in for NVIDIA's sl.interposer.dll in the probe's offline test: the four functions the probe
// wraps, with nothing behind them. Each remembers what it was called with, and returns a value of its
// own, so the test program can tell that calls arrive unchanged and results come back.
#include <windows.h>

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
__declspec(dllexport) unsigned standin_calls(const void** out) {
  memcpy(out, g_seen, sizeof(g_seen));
  return g_calls;
}
}
