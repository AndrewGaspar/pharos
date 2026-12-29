// MinGW-only protocol fixture. Resources have the same COM interfaces queried by the presenter.
// The HWND is real; the SDK and display callbacks record the words and target in memory.
#define CINTERFACE
#include "ports/anvil11_stereo_display.h"
#include "core/hook.h"
#include "core/quiver.h"
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace anvil11::stereo_display;
namespace {
std::string metadata, reason;
int display = 0;
bool hint = false;
HWND watched = nullptr;
struct Surface { ID3D11Texture2D api; UINT width, height; };
struct Chain { IDXGISwapChain api; HWND hwnd; Surface* front; };
void expect(bool ok, const char* why) {
  if (!ok) { std::fprintf(stderr,"FAIL %s\n",why); std::exit(1); }
}
void STDMETHODCALLTYPE describe(ID3D11Texture2D* texture,D3D11_TEXTURE2D_DESC* d) {
  const auto* t = reinterpret_cast<Surface*>(texture);
  *d = {}; d->Width = t->width; d->Height = t->height;
  d->Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  d->ArraySize = d->MipLevels = d->SampleDesc.Count = 1;
}
HRESULT STDMETHODCALLTYPE back(IDXGISwapChain* chain,UINT index,REFIID,void** result) {
  if (index) return E_INVALIDARG;
  *result = reinterpret_cast<Chain*>(chain)->front; return S_OK;
}
HRESULT STDMETHODCALLTYPE desc(IDXGISwapChain* chain,DXGI_SWAP_CHAIN_DESC* result) {
  *result={}; result->OutputWindow=reinterpret_cast<Chain*>(chain)->hwnd; return S_OK;
}
ULONG STDMETHODCALLTYPE unref(ID3D11Texture2D*) { return 1; }
}  // namespace
namespace aco {
SlotEntry g_slots[kMaxSlots][kMaxVtblsPerSlot]{};
int hypr_display_stereo() { return hint ? 1 : display; }
bool hypr_available() { return false; }
bool display_hint_sbs() { return hint; }
bool stereo_output_full(const std::string& value) { return value=="sbs" || (hint && value=="auto"); }
void hypr_watch_window(HWND hwnd) { watched=hwnd; }
void hypr_set_window_tag(const std::string&) {}
void quiver_init() {}
void quiver_stereo_layout(const char* value,const char* code,const char*) { metadata=value; reason=code?code:""; }
}  // namespace aco
int main() {
  HWND hwnd=CreateWindowExW(0,L"STATIC",L"Fixture",WS_OVERLAPPEDWINDOW | WS_VISIBLE,4,4,320,200,nullptr,nullptr,nullptr,nullptr);
  expect(hwnd,"mapped test HWND");
  ID3D11Texture2DVtbl textures{}; textures.GetDesc=describe; textures.Release=unref;
  IDXGISwapChainVtbl chains{}; chains.GetDesc=desc; chains.GetBuffer=back;
  Surface a{{&textures},1280,720},b=a,out=a,other=a;
  Chain chain{{&chains},hwnd,&out};
  auto* sc=&chain.api;
  auto start=[&] { begin(sc,0,true); };
  auto done=[&](HRESULT hr=S_OK) { finish(sc,0,hr); };
  auto pack=[&](Layout l) { packed(sc,l,&a.api,&b.api,&out.api); };
  start(); done(); expect(metadata=="mono"&&reason=="off"&&requested(sc)==Layout::mono,"default mono");
  configure("off","sbs");
  expect(desktop_full_configured() && !desktop_full_requested(),"full output configured for a later live enable");
  configure("auto","auto");
  expect(watched==hwnd && requested(sc)==Layout::mono,"auto uses the matched window");
  display=1; start(); done(); expect(requested(sc)==Layout::hsbs && metadata=="mono" && reason=="not-ready","display without pair");
  start(); pack(Layout::hsbs); expect(metadata=="mono","no advert before Present"); done();
  expect(metadata=="hsbs"&&reason.empty(),"presented native pair");
  begin(sc,DXGI_PRESENT_TEST,true); finish(sc,DXGI_PRESENT_TEST,S_OK); expect(metadata=="hsbs","test Present");
  start(); done(DXGI_ERROR_WAS_STILL_DRAWING); expect(metadata=="hsbs","preceding image retained");
  start();done();expect(metadata=="mono","next native mono");
  start();packed(sc,Layout::hsbs,&a.api,&a.api,&out.api);done();expect(metadata=="mono","duplicate eye");
  start();packed(sc,Layout::hsbs,&a.api,&b.api,&other.api);done();expect(metadata=="mono","offscreen output");
  start();pack(Layout::hsbs);invalidate(sc);done();expect(metadata=="mono","resized during composition");
  start();pack(Layout::hsbs);done(DXGI_STATUS_OCCLUDED);expect(metadata=="mono","occluded Present");
  start();pack(Layout::hsbs);display=0;done();expect(metadata=="mono"&&reason.empty(),"window moved to mono");
  out.width=2560; start();mirrored_stream(sc,&a.api,&out.api);done();expect(metadata=="mono","mirrored desktop stays mono");
  out.width=1280;
  hint=true; configure("auto","auto");start();expect(requested(sc)==Layout::sbs,"stereo stream requests full width");
  pack(Layout::sbs);done();expect(metadata=="mono","native width is not full SBS");
  start();mirrored_stream(sc,&a.api,&out.api);done();expect(metadata=="mono","mirror requires a two-eye carrier");
  out.width=2560; other.width=2560;
  start();mirrored_stream(sc,&a.api,&other.api);done();expect(metadata=="mono","mirror requires the actual swapchain buffer");
  start();mirrored_stream(sc,&a.api,&out.api);expect(metadata=="mono","mirror waits for Present");
  done(DXGI_ERROR_WAS_STILL_DRAWING);expect(metadata=="mono","unsubmitted mirror has no declaration");
  start();mirrored_stream(sc,&a.api,&out.api);done();expect(metadata=="sbs","mirrored menu keeps the negotiated stream layout");
  out.width=2560;start();pack(Layout::sbs);done();expect(metadata=="sbs","real full SBS");
  configure("off","auto");expect(requested(sc)==Layout::mono && metadata=="sbs","stream off stops parallax with the same carrier");
  start();mirrored_stream(sc,&a.api,&out.api);done(DXGI_STATUS_OCCLUDED);
  expect(metadata=="sbs","occluded stream keeps the preceding carrier metadata");
  invalidate(sc);expect(metadata=="sbs","resize leaves preceding stream layout until a new frame");
  start();mirrored_stream(sc,&a.api,&out.api);done();expect(metadata=="sbs","flat off-mode frame stays packed");
  out.width=1280;start();mirrored_stream(sc,&a.api,&out.api);done();expect(metadata=="mono","successful one-pane replacement clears packing");
  out.width=2560;
  configure("sbs","sbs");start();pack(Layout::sbs);done();created(sc);
  expect(metadata=="sbs" && !watched && requested(sc)==Layout::mono,"recycled stream chain clears ownership while retaining the old frame");
  start();pack(Layout::sbs);done();expect(metadata=="sbs","recreated chain acquired on present");
  DestroyWindow(hwnd);puts("Passed stereo receipt, display, resize, presentation and fallback controls.");
}
