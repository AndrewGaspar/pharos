#include "ports/bifrost_timing.h"
#include "ports/bifrost_dual.h"
#include "ports/bifrost_stereo.h"
#include "ports/bifrost_wide.h"
#include "ports/bifrost_present.h"
#include "ports/bifrost_scene.h"
#include "core/hook.h"
#include "core/log.h"
#include "fg/color_space.h"
#include "stereo/system_cursor.h"

namespace port {
extern const size_t execute;
}
namespace bifrost {
namespace {
using Microsoft::WRL::ComPtr;
bool wait(ID3D12Fence* fence, UINT64 v) {
  if (!v) return true;
  auto done = fence->GetCompletedValue();
  return done != UINT64_MAX && (done >= v || SUCCEEDED(fence->SetEventOnCompletion(v, nullptr)));
}
constexpr auto eye_read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
}  // namespace
StereoOutput::~StereoOutput() {
  aco::stereo_system_cursor(nullptr);
  drain();
}
bool StereoOutput::drain() { return wait(fence.Get(), last); }
bool StereoOutput::open(ID3D12Device* dev, const D3D12_RESOURCE_DESC& d) {
  if (!drain()) return false;
  valid = 0;
  if (!fence) {
    Ptr<ID3D12Fence> ready;
    std::array<Slot, 4> commands;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ready)))) return false;
    for (auto& s : commands) {
      if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))) ||
          FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), nullptr,
                                        IID_PPV_ARGS(&s.list))) ||
          FAILED(s.list->Close()))
        return false;
    }
    fence = std::move(ready);
    slots = std::move(commands);
  }
  D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  if (!srv && FAILED(dev->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&srv)))) return false;
  heap = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, UINT(slots.size()), D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
  if (!rtv && FAILED(dev->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&rtv)))) return false;
  stride = dev->GetDescriptorHandleIncrementSize(heap.Type);
  auto handle = srv->GetCPUDescriptorHandleForHeapStart();
  for (auto& view : views) {
    if (FAILED(make_texture(dev, UINT(d.Width), d.Height, d.Format, D3D12_RESOURCE_FLAG_NONE, eye_read,
                            view.ReleaseAndGetAddressOf())))
      return false;
    dev->CreateShaderResourceView(view.Get(), nullptr, handle);
    handle.ptr += dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  }
  if (!pack.open(dev, d.Format)) return false;
  width = UINT(d.Width);
  height = d.Height;
  format = d.Format;
  ACO_LOG("Bifrost: opened two %ux%u native eye images", width, height);
  return true;
}
bool StereoOutput::present(IDXGISwapChain* chain, ID3D12CommandQueue* queue, int eye, UINT64 synchronized_target) {
  dual::Internal internal;
  timing::Scope timed(timing::Site::pack);
  Ptr<IDXGISwapChain3> sc;
  Ptr<ID3D12Resource> bb;
  if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&sc))) ||
      FAILED(sc->GetBuffer(sc->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb))))
    return false;
  auto d = bb->GetDesc();
  Ptr<ID3D12Device> dev;
  if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev)))) return false;
  if ((width != d.Width || height != d.Height || format != d.Format) && !open(dev.Get(), d)) return false;
  slot = (slot + 1) % slots.size();
  auto& s = slots[slot];
  const bool free = [&] {
    timing::Scope timed_wait(timing::Site::pack_wait);
    return wait(fence.Get(), s.done);
  }();
  if (!free || FAILED(s.allocator->Reset()) || FAILED(s.list->Reset(s.allocator.Get(), nullptr)))
    return false;
  auto* cl = s.list.Get();
  s.marker_capture.finish();
  auto handle = rtv->GetCPUDescriptorHandleForHeapStart();
  handle.ptr += slot * stride;
  auto target = wide::physical(chain, sc->GetCurrentBackBufferIndex());
  if (!target) { cl->Close(); return false; }
  const UINT packed_width = UINT(target->GetDesc().Width);
  const bool full_width = target.Get() != bb.Get();
  dev->CreateRenderTargetView(target.Get(), nullptr, handle);
  transition(cl, bb.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
  auto* right = synchronized_target ? dual::other(bb.Get()) : bb.Get();
  const bool both = right != bb.Get() && reinterpret_cast<UINT64>(right) == synchronized_target;
  if (both) transition(cl, right, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
  if (eye < 0) valid = 0;
  auto copy = [&](unsigned i) {
    transition(cl, views[i].Get(), eye_read, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(views[i].Get(), both && i ? right : bb.Get());
    transition(cl, views[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, eye_read);
  };
  for (int i = 0; i < 2; ++i)
    if (i == eye || !(valid & (1u << i))) copy(i);
  if (both) {
    transition(cl, right, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    valid = 3;
  }
  if (eye >= 0) valid |= 1u << eye;
  if (full_width) transition(cl, bb.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
  transition(cl, target.Get(), full_width ? D3D12_RESOURCE_STATE_PRESENT : D3D12_RESOURCE_STATE_COPY_SOURCE,
             D3D12_RESOURCE_STATE_RENDER_TARGET);
  pack.draw(cl, srv.Get(), srv->GetGPUDescriptorHandleForHeapStart(), handle, packed_width, height,
            pack.display(chain, height, aco::fg_color::space(chain, bb->GetDesc().Format) == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
  transition(cl, target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
  s.marker_capture.record(cl, queue);
  if (FAILED(cl->Close())) return false;
  ID3D12CommandList* batch[]{cl};
  aco::orig<void WINAPI(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*)>(queue, port::execute)(queue, 1, batch);
  if (FAILED(queue->Signal(fence.Get(), last + 1))) return false;
  s.done = ++last;
  if (last == 1) ACO_LOG("Bifrost: %ux%u eyes packed into %ux%u swapchain", width, height, packed_width, height);
  if (valid == 3 && ++pairs % 300 == 0)
    ACO_LOG("Bifrost: packed %s stereo frame #%u", both ? "synchronized" : "alternating", pairs);
  return true;
}
}  // namespace bifrost
