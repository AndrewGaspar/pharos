// Both eyes side by side in the game's own picture, half the width for each (docs/STEREO_PLAN.md, "Output, screen depth and the display").
// The drawing is Fanous's (bifrost_pack.cpp). When the window shows a pair and when the game's flat picture is decided as in Origins
// (stereo/show_gate.h): a pair is right only while the compositor splits this window, and it splits the windows that carry a tag.
#include <dxgi1_4.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>

#include "core/hyprland.h"
#include "core/kept.h"
#include "core/log.h"
#include "core/quiver.h"
#include "core/quiver_mod.h"
#include "core/shown_display.h"
#include "ports/anvil12_eyes_hook.h"
#include "ports/bifrost_pack.h"
#include "ports/bifrost_present.h"
#include "ports/common.h"
#include "stereo/show_gate.h"
#include "stereo/system_cursor.h"

// What bifrost_pack.cpp takes from its port.
namespace port {
extern const size_t create_root = anvil12::slot_of<&ID3D12Device::CreateRootSignature>(), graphics_pso = anvil12::slot_of<&ID3D12Device::CreateGraphicsPipelineState>();
HMODULE system_library(const wchar_t* dll) {
  wchar_t dir[MAX_PATH]{};
  GetSystemDirectoryW(dir, MAX_PATH);
  return LoadLibraryW((std::wstring(dir) + L"\\" + dll).c_str());
}
}  // namespace port
namespace bifrost {
UINT option(const wchar_t*, const wchar_t* key, UINT) { return !wcscmp(key, L"swap") && anvil12::eyes::output::g_swap; }
std::wstring option_text(const wchar_t*, const wchar_t* key, const wchar_t* fallback) {
  if (!wcscmp(key, L"show")) return anvil12::eyes::output::g_difference ? L"diff" : L"sbs";
  if (!wcscmp(key, L"cursor")) return anvil12::eyes::output::g_pointer ? L"depth" : L"system";
  return fallback;
}
}  // namespace bifrost

namespace anvil12::eyes::output {
std::atomic<bool> g_swap{}, g_difference{}, g_pointer{true};
namespace {
using D = ID3D12Device;
using L = ID3D12GraphicsCommandList;
using Q = ID3D12CommandQueue;
struct Turn {  // one frame's; the game may be this many frames ahead of the GPU before we wait for it
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<L> list;
  ComPtr<ID3D12DescriptorHeap> views, target;
  ComPtr<ID3D12Resource> left, right;  // until the GPU is done
  UINT64 value{};
};
struct Packer {
  std::array<Turn, 4> turns;
  bifrost::EyePack pack;
  ComPtr<ID3D12Fence> fence;
  UINT64 value{};
  ComPtr<ID3D12Resource> between;  // the left eye's picture, while both are drawn over it
};
auto& g_packer = aco::kept<Packer>();
aco::ShowGate g_gate;
std::string g_tag, g_status;
aco::FlatNotice g_notice;
bool g_told{}, g_shown_3d{};
HWND g_window{};
const aco::Flat* g_fault{};
aco::Shown g_seen;
double g_looked{};
bool g_wanted{}, g_broken{};
Drawn g_drawn;
double g_unwanted{-1};  // since when a pair couldn't be shown, and only another place or display would help

double seconds() { return double(GetTickCount64()) / 1000; }
void tag(const char* name) {
  if (g_tag == name) return;
  g_tag = name;
  ACO_LOG("eyes: window tag %s", *name ? name : "taken away");
  aco::hypr_set_window_tag(name);
}
// Quiver: how the picture is packed, and why it is flat when 3D was asked for (as Origins' tell_layout). Nobody asked: nothing is said,
// unless Quiver started the game for 3D.
void tell(const aco::Flat* flat) {
  if (flat && !strcmp(flat->code, "off") && !g_told && !aco::launch_display().for_3d()) return;
  g_told = true, g_shown_3d |= !flat;
  if (flat) flat = g_notice.step(flat, g_shown_3d || aco::launch_display().for_3d(), seconds());
  else g_notice.step(nullptr, true, seconds());
  aco::quiver_stereo_layout(flat ? "mono" : "hsbs", flat ? flat->code : nullptr, flat ? flat->text : nullptr);
}
void status(const std::string& text) {
  if (g_status == text) return;
  g_status = text;
  ACO_LOG("eyes: 3D on this display: %s", text.c_str());
}
// The lines on Quiver's page and in its HUD: the only place for what the player should know while the window does show a pair.
void readouts(const std::string& shown) {
  static std::string last;
  static int held = -1;
  if (!aco::quiver_sdk_opened()) return;
  if (last != shown) quiver_readout(aco::quiver_sdk(), "stereo.shown", (last = shown).c_str());
  if (g_set.generate) {
    static std::string said;
    if (const auto now = generate::status(); said != now) quiver_readout(aco::quiver_sdk(), "fg.stereo", (said = now).c_str());
  } else if (const int now = framegen::held(); g_set.hold_generator && std::exchange(held, now) != now)
    quiver_readout(aco::quiver_sdk(), "fg.stereo", now ? "off: the game's own can't make frames for two eyes, so the mod keeps it off" : "off");
}
// Whether the game's motion blur is on: its pass has run in each of the last 120 frames. A loading screen or a menu has none either, so "off" is never said.
bool blurred() {
  static unsigned frames;
  static bool on;
  const unsigned last = last_blurred();
  if ((last != ~0u && g_frame - last < 4) == on) return frames = 0, on;
  if (++frames < 120) return on;
  on = !on, frames = 0;
  ACO_LOG("eyes: frame %u: the game's motion blur %s", g_frame.load(), on ? "is on" : "doesn't run any more");
  return on;
}
bool wait(UINT64 value, DWORD ms) {
  if (!g_packer.fence) return true;
  const auto end = GetTickCount64() + ms;
  for (;;) {
    if (const UINT64 now = g_packer.fence->GetCompletedValue(); now != ~0ull && now >= value) return true;
    if (FAILED(g_device->GetDeviceRemovedReason()) || GetTickCount64() >= end) return false;
    Sleep(1);
  }
}
// All that the first pair needs, while the flat picture is still shown: compiling the shaders takes a moment.
bool ready(const D3D12_RESOURCE_DESC& d) {
  auto& p = g_packer;
  auto* dev = g_device.Get();
  if (!p.pack.open(dev, d.Format)) return false;
  if (!p.fence && FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p.fence)))) return false;
  if (!p.between || p.between->GetDesc().Width != d.Width || p.between->GetDesc().Height != d.Height || p.between->GetDesc().Format != d.Format) {
    if (!wait(p.value, 3000)) return false;
    D3D12_RESOURCE_DESC t{};
    t.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, t.Width = d.Width, t.Height = d.Height, t.DepthOrArraySize = t.MipLevels = 1, t.Format = d.Format, t.SampleDesc.Count = 1;
    const D3D12_HEAP_PROPERTIES where{D3D12_HEAP_TYPE_DEFAULT};
    if (FAILED(real<&D::CreateCommittedResource>(dev, &where, D3D12_HEAP_FLAG_NONE, &t, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(p.between.ReleaseAndGetAddressOf())))) return false;
  }
  for (auto& t : p.turns) {
    if (t.target) continue;
    const D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE}, target{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    if (FAILED(real<&D::CreateCommandAllocator>(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&t.allocator))) ||
        FAILED(real<&D::CreateCommandList>(dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, t.allocator.Get(), nullptr, IID_PPV_ARGS(&t.list))) || FAILED(real<&L::Close>(t.list.Get())) ||
        FAILED(real<&D::CreateDescriptorHeap>(dev, &views, IID_PPV_ARGS(&t.views))) || FAILED(real<&D::CreateDescriptorHeap>(dev, &target, IID_PPV_ARGS(&t.target))))
      return t = {}, false;
  }
  return true;
}
bool draw(IDXGISwapChain* chain, Q* queue, ID3D12Resource* left, ID3D12Resource* right) {  // without `right` both halves get the left eye's
  auto& p = g_packer;
  auto& t = p.turns[p.value % p.turns.size()];
  const auto d = left->GetDesc();
  if (!wait(t.value, 5000) || FAILED(real<&ID3D12CommandAllocator::Reset>(t.allocator.Get())) || FAILED(real<&L::Reset>(t.list.Get(), t.allocator.Get(), nullptr))) return false;
  auto* dev = g_device.Get();
  auto* l = t.list.Get();
  const auto step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  const auto cpu = t.views->GetCPUDescriptorHandleForHeapStart();
  real<&D::CreateShaderResourceView>(dev, p.between.Get(), nullptr, cpu);
  real<&D::CreateShaderResourceView>(dev, right ? right : p.between.Get(), nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{cpu.ptr + step});
  const auto target = t.target->GetCPUDescriptorHandleForHeapStart();
  real<&D::CreateRenderTargetView>(dev, left, nullptr, target);
  const auto change = [&](std::initializer_list<std::tuple<ID3D12Resource*, D3D12_RESOURCE_STATES, D3D12_RESOURCE_STATES>> all) {
    D3D12_RESOURCE_BARRIER b[3]{};
    UINT n = 0;
    for (auto [r, from, to] : all)
      if (r) b[n++].Transition = {r, 0, from, to};
    real<&L::ResourceBarrier>(l, n, b);
  };
  constexpr auto rest = D3D12_RESOURCE_STATE_PRESENT, from = D3D12_RESOURCE_STATE_COPY_SOURCE, to = D3D12_RESOURCE_STATE_COPY_DEST, read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                 written = D3D12_RESOURCE_STATE_RENDER_TARGET;
  change({{left, rest, from}});
  real<&L::CopyResource>(l, p.between.Get(), left);
  change({{left, from, written}, {p.between.Get(), to, read}, {right, rest, read}});
  const auto how = p.pack.display(chain, d.Height, false);
  p.pack.draw(l, t.views.Get(), t.views->GetGPUDescriptorHandleForHeapStart(), target, UINT(d.Width), d.Height, how);
  change({{left, written, rest}, {p.between.Get(), read, to}, {right, read, rest}});
  if (FAILED(real<&L::Close>(l))) return false;
  t.left = left, t.right = right;
  ID3D12CommandList* one[] = {l};
  real<&Q::ExecuteCommandLists>(queue, 1u, one);
  if (FAILED(queue->Signal(p.fence.Get(), p.value + 1))) return false;
  t.value = ++p.value;
  g_drawn = {g_frame, right && !how.show, how.swap != 0};
  return true;
}
// The display that the window is on, and in g_fault what is wrong with its place there.
aco::Shown where(IDXGISwapChain* chain, unsigned width, unsigned height, double now) {
  DXGI_SWAP_CHAIN_DESC s{};
  if (SUCCEEDED(chain->GetDesc(&s)) && s.OutputWindow != g_window) aco::hypr_watch_window(g_window = s.OutputWindow), g_gate.reset(), g_looked = 0, g_tag.clear();
  const auto at = aco::shown_display();
  if (!g_looked || now - g_looked > .25 || !at.same_place(g_seen)) g_looked = now, g_seen = at, g_fault = aco::window_fault(g_window, width, height, at);
  return at;
}
}  // namespace

bool told_3d() { return aco::launch_display().auto_stereo() == 1; }
void begin() {
  static std::once_flag once;
  std::call_once(once, [] {
    aco::display_hint_log("auto", "hsbs");
    if (aco::display_hint_sbs()) ACO_LOG("eyes: a stream with the full width for each eye gets half of it");
    aco::hypr_start();
  });
}
bool paired() { return g_gate.state() == aco::ShowGate::State::pair; }
void present(IDXGISwapChain* chain, Q* queue, ID3D12Resource* left, ID3D12Resource* right) {
  Alone alone(nullptr);
  begin();
  const auto d = left->GetDesc();
  const double now = seconds();
  const auto at = where(chain, unsigned(d.Width), d.Height, now);
  static constexpr aco::Flat broken{"the pair can't be drawn", "failed", "The pictures for two eyes couldn't be made."};
  const bool can = ready(d);
  g_broken = !can;
  const auto state = g_gate.step(at, can ? g_fault : &broken, can, now);
  if (can && g_gate.wants_frames()) g_unwanted = -1;
  else if (g_unwanted < 0) g_unwanted = now;
  tag(g_gate.tagged() && at.tags ? "stereo-hsbs" : "");
  const bool pair = can && state == aco::ShowGate::State::pair;
  char text[256];
  if (pair)
    snprintf(text, sizeof(text), "on, %ux%u for each eye in a picture of %ux%u, on %s (%dx%d)", UINT(d.Width) / 2, d.Height, UINT(d.Width), d.Height, *at.name ? at.name : "a display nobody names", at.width,
             at.height);
  else snprintf(text, sizeof(text), "flat: %s", g_gate.why() ? g_gate.why()->why : broken.why);
  status(text);
  if (pair) {
    std::string shown = std::to_string(UINT(d.Width) / 2) + "x" + std::to_string(d.Height) + " for each eye";
    if (at.width && at.height && (d.Width < UINT(at.width) || d.Height < UINT(at.height)))
      shown += ". Sharper with " + std::to_string(at.width) + "x" + std::to_string(at.height) + " in the game's options";
    if (blurred()) shown += ". Motion blur is on: try it off if edges look smeared";
    readouts(shown);
  } else {
    const auto* why = g_gate.why() ? g_gate.why() : &broken;
    readouts(std::string("flat: ") + (why->text ? why->text : why->why));
  }
  if (static bool said; pair && !right && !std::exchange(said, true)) ACO_LOG("eyes: the window stays split while the right eye starts again, with one picture in both halves");
  tell(pair ? nullptr : g_gate.why() ? g_gate.why() : &broken);
  if (!pair) aco::stereo_system_cursor(nullptr);
  else if (!draw(chain, queue, left, right)) EYES_NOTE("a pair couldn't be drawn: that frame is flat");
}
void rest(const aco::Flat& why) {  // no pair is shown for now
  Alone alone(nullptr);
  tell(&why);
  if (!g_told) return;
  status(std::string("flat: ") + why.why);
  readouts(std::string("flat: ") + (why.text ? why.text : why.why));
  if (!g_looked) return;
  tag(""), g_gate.reset(), g_looked = 0;
  aco::stereo_system_cursor(nullptr);
}
// 3D is wanted and not on: nothing is drawn, only looked whether this window could show a pair.
void look(IDXGISwapChain* chain) {
  Alone alone(nullptr);
  begin();
  DXGI_SWAP_CHAIN_DESC s{};
  if (FAILED(chain->GetDesc(&s))) return;
  const double now = seconds();
  const auto at = where(chain, s.BufferDesc.Width, s.BufferDesc.Height, now);
  if (g_gate.tagged()) g_gate.reset();
  g_gate.step(at, g_fault, false, now);
  g_wanted = g_gate.wants_frames(), g_unwanted = -1;
  static constexpr aco::Flat starting{"starting", "not-ready"};
  const auto* why = g_wanted || !g_gate.why() ? &starting : g_gate.why();
  if (g_gate.tagged()) g_gate.reset();  // nobody splits windows here: the first pair is shown at once
  tag(""), tell(why);
  status(std::string("flat: ") + why->why);
  readouts(std::string("flat: ") + (why->text ? why->text : why->why));
  aco::stereo_system_cursor(nullptr);
}
Drawn drawn() { return g_drawn; }
bool wanted() { return g_wanted; }
bool broken() { return g_broken; }
bool unwanted() { return g_unwanted >= 0 && seconds() - g_unwanted > 3; }
bool done() {  // before the swapchain's buffers go
  if (!wait(g_packer.value, 3000)) return false;
  for (auto& t : g_packer.turns) t.left.Reset(), t.right.Reset();
  return true;
}
}  // namespace anvil12::eyes::output
