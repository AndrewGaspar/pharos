// What a command list records, one line per call, in a form tools/lab/probe-report reads.
#include <algorithm>

#include "ports/anvil12_hook.h"
#include "ports/anvil12_newer.h"

namespace anvil12 {
using L = ID3D12GraphicsCommandList;
#define FOLLOW(m, ...) \
  template <>          \
  constexpr auto followed<&L::m> = [](const Follower& f, L* list, __VA_ARGS__)
FOLLOW(SetGraphicsRootSignature, ID3D12RootSignature* s) { f.root(list, false, root_of(s)); };
FOLLOW(SetComputeRootSignature, ID3D12RootSignature* s) { f.root(list, true, root_of(s)); };
FOLLOW(SetGraphicsRootDescriptorTable, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { f.bind(list, false, i, h.ptr); };
FOLLOW(SetComputeRootDescriptorTable, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { f.bind(list, true, i, h.ptr); };
FOLLOW(SetGraphicsRootConstantBufferView, UINT i, UINT64 va) { f.bind(list, false, i, va); };
FOLLOW(SetComputeRootConstantBufferView, UINT i, UINT64 va) { f.bind(list, true, i, va); };
#ifdef ANVIL12_VIEW
FOLLOW(SetPipelineState, ID3D12PipelineState* p) { f.pipeline(list, pipeline_of(p)); };
FOLLOW(ClearState, ID3D12PipelineState* p) { f.begin(list), f.pipeline(list, pipeline_of(p)); };
#define WORK(I, m) \
  template <>      \
  constexpr auto followed<&I::m> = [](const Follower& f, I* list, auto&&...) { f.work(list); }
WORK(L, Dispatch);
WORK(L, DrawInstanced);
WORK(L, DrawIndexedInstanced);
WORK(L, ExecuteIndirect);
WORK(ID3D12GraphicsCommandList6, DispatchMesh);
#undef WORK
#endif
#undef FOLLOW
#ifdef ANVIL12_VIEW
void did(ID3D12CommandList* list, times::Work what) {
  times::work(list, what);
  if (steps::g_on) steps::work(list, what);
}
void set(L* list, ID3D12PipelineState* p) {
  times::pipeline(list, p);
  if (steps::g_on) steps::pipeline(list, pipeline_of(p));
}
#define TIMED(I, m, ...) \
  template <>            \
  constexpr auto timed<&I::m> = [](I* list __VA_OPT__(, ) __VA_ARGS__)
#define WORK(I, m, kind) \
  template <>            \
  constexpr auto timed<&I::m> = [](I* list, auto&&...) { did(list, times::Work::kind); }
TIMED(L, SetPipelineState, ID3D12PipelineState* p) { set(list, p); };
TIMED(L, ClearState, ID3D12PipelineState* p) { set(list, p); };
TIMED(L, Close) {
  times::close(list);
  if (steps::g_on) steps::close(list);
};
TIMED(L, OMSetRenderTargets, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rt, WINBOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
  if (!times::g_phase.load(std::memory_order_relaxed)) return;
  std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> views;
  for (UINT i = 0; rt && i < (single ? std::min(n, 1u) : n); ++i) views.push_back(rt[i]);
  if (ds) views.push_back(*ds);
  times::targets(list, views);
};
TIMED(L, ExecuteIndirect, auto&&...) {
  times::indirect(list);
  if (steps::g_on) steps::indirect(list);
};
WORK(L, Dispatch, compute);
WORK(L, DrawInstanced, graphics);
WORK(L, DrawIndexedInstanced, graphics);
WORK(L, CopyBufferRegion, copy);
WORK(L, CopyTextureRegion, copy);
WORK(L, CopyResource, copy);
WORK(L, CopyTiles, copy);
WORK(L, ResolveSubresource, copy);
WORK(L, ClearDepthStencilView, copy);
WORK(L, ClearRenderTargetView, copy);
WORK(L, ClearUnorderedAccessViewUint, copy);
WORK(L, ClearUnorderedAccessViewFloat, copy);
WORK(ID3D12GraphicsCommandList1, ResolveSubresourceRegion, copy);
TIMED(ID3D12GraphicsCommandList4, SetPipelineState1, ID3D12StateObject*) { set(list, nullptr); };
WORK(ID3D12GraphicsCommandList4, DispatchRays, compute);
TIMED(ID3D12GraphicsCommandList4, BeginRenderPass, UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rt,
      const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS) {
  if (steps::g_on) steps::work(list, times::Work::graphics);
  if (!times::g_phase.load(std::memory_order_relaxed)) return;
  std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> views;
  for (UINT i = 0; rt && i < n; ++i) views.push_back(rt[i].cpuDescriptor);
  if (ds) views.push_back(ds->cpuDescriptor);
  times::targets(list, views);
  times::work(list, times::Work::graphics);  // here, because no stamp may come inside one
};
WORK(ID3D12GraphicsCommandList4, BuildRaytracingAccelerationStructure, structure);
WORK(ID3D12GraphicsCommandList4, CopyRaytracingAccelerationStructure, structure);
WORK(ID3D12GraphicsCommandList6, DispatchMesh, graphics);
#undef TIMED
#undef WORK
#endif
namespace {
using R = Recording;
using L1 = ID3D12GraphicsCommandList1;
using L2 = ID3D12GraphicsCommandList2;
using L3 = ID3D12GraphicsCommandList3;
using L4 = ID3D12GraphicsCommandList4;
using L5 = ID3D12GraphicsCommandList5;
using L6 = ID3D12GraphicsCommandList6;
using L7 = ID3D12GraphicsCommandList7;

void set_root(R& r, Stage& stage, char which, ID3D12RootSignature* signature) {
  auto* root = root_of(signature);
  if (root != stage.root) {  // the same signature keeps its bindings
    stage.root = root;
    stage.params.assign(root ? root->params.size() : 0, {});
  }
  r.line("root %c S%u", which, root ? root->id : 0);
}
void bind(Stage& stage, UINT index, UINT64 value) {
  if (index < stage.params.size()) stage.params[index] = {value, true, true};
}
void constants(R& r, char which, UINT index, UINT offset, const void* data, UINT count) {
  std::string text;
  for (UINT i = 0; i < count && i < 16; ++i) text += format(" %08x", static_cast<const UINT*>(data)[i]);
  r.line("const %c p%u+%u n%u%s", which, index, offset, count, text.c_str());
}
std::string table(R& r, const Param& p, UINT64 handle) {
  UINT base{};
  auto* heap = heap_at({handle}, base);
  if (!heap) return " (not a view heap)";
  auto text = format(" H%u+%u", heap->id, base);
  for (const auto& range : p.ranges) {
    if (range.type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER || range.offset == UINT_MAX) continue;
    const UINT64 first = UINT64(base) + range.offset;
    if (first >= heap->desc.NumDescriptors) continue;
    const UINT n = UINT(std::min<UINT64>(range.count, heap->desc.NumDescriptors - first));
    text += format(" %c%u/%u", "tubs"[range.type], range.base, range.space);
    const auto* views = heap->views + first;
    if (n <= 64) {
      text += "=[";
      for (UINT i = 0; i < n; ++i) {
        text += (i ? "," : "") + name(views[i]);
        if (views[i].kind == 'b') r.constants.push_back({views[i].va, views[i].size, range.base + i, range.space});
      }
      text += "]";
    } else {
      // Bindless-style: how much is filled, and how much of that the GPU writes (a twin would differ).
      UINT filled{}, writable{};
      const UINT look = std::min(n, 65536u);
      for (UINT i = 0; i < look; ++i) filled += views[i].kind != 0, writable += views[i].res && views[i].res->writable();
      text += format("=[%s looked%u filled%u gpu-written%u]", range.count == UINT_MAX ? "all" : format("%u", n).c_str(),
                     look, filled, writable);
    }
  }
  return text;
}
void bindings(R& r, Stage& stage, char which) {
  if (!stage.root) return;
  for (UINT i = 0; i < stage.params.size(); ++i) {
    auto& b = stage.params[i];
    if (!b.dirty) continue;
    b.dirty = false;
    const auto& p = stage.root->params[i];
    if (p.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
      r.line("table %c p%u%s", which, i, table(r, p, b.value).c_str());
    } else {
      if (p.type == D3D12_ROOT_PARAMETER_TYPE_CBV) r.constants.push_back({b.value, 0, p.base, p.space});
      r.line("view %c p%u %c%u/%u=%s", which, i,
             p.type == D3D12_ROOT_PARAMETER_TYPE_CBV   ? 'b'
             : p.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? 't'
                                                       : 'u',
             p.base, p.space, address(b.value).c_str());
    }
  }
}
std::string target(D3D12_CPU_DESCRIPTOR_HANDLE handle) {
  auto* v = view_at(handle);
  return v ? name(*v) : "?";
}
void barrier(R& r, const D3D12_RESOURCE_BARRIER& b) {
  const char* split = b.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY ? " begin"
                      : b.Flags == D3D12_RESOURCE_BARRIER_FLAG_END_ONLY ? " end"
                                                                        : "";
  if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
    r.line("barrier %s sub%d 0x%x>0x%x%s", name(b.Transition.pResource).c_str(), int(b.Transition.Subresource),
           UINT(b.Transition.StateBefore), UINT(b.Transition.StateAfter), split);
  else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV)
    r.line("barrier uav %s", name(b.UAV.pResource).c_str());
  else
    r.line("barrier alias %s>%s", name(b.Aliasing.pResourceBefore).c_str(), name(b.Aliasing.pResourceAfter).c_str());
}
template <class B>
std::string edge(const B& b) {
  return format("sync 0x%x>0x%x access 0x%x>0x%x", UINT(b.SyncBefore), UINT(b.SyncAfter), UINT(b.AccessBefore),
                UINT(b.AccessAfter));
}
void groups(R& r, UINT32 n, const D3D12_BARRIER_GROUP* g) {
  for (UINT32 i = 0; i < n; ++i)
    for (UINT32 k = 0; k < g[i].NumBarriers; ++k)
      if (g[i].Type == D3D12_BARRIER_TYPE_TEXTURE) {
        const auto& b = g[i].pTextureBarriers[k];
        r.line("barrier2 %s layout %u>%u %s flags%u", name(b.pResource).c_str(), UINT(b.LayoutBefore),
               UINT(b.LayoutAfter), edge(b).c_str(), UINT(b.Flags));
      } else if (g[i].Type == D3D12_BARRIER_TYPE_BUFFER) {
        const auto& b = g[i].pBufferBarriers[k];
        r.line("barrier2 %s %s", name(b.pResource).c_str(), edge(b).c_str());
      } else {
        r.line("barrier2 global %s", edge(g[i].pGlobalBarriers[k]).c_str());
      }
}
std::string location(const D3D12_TEXTURE_COPY_LOCATION& l) {
  return name(l.pResource) + (l.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX
                                  ? format(".%u", l.SubresourceIndex)
                                  : format("+0x%llx", (unsigned long long)l.PlacedFootprint.Offset));
}
void structure(R& r, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* d) {
  const auto& in = d->Inputs;
  auto text = format("accel %s flags0x%x n%u to %s scratch %s",
                     in.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL ? "top" : "bottom",
                     UINT(in.Flags), in.NumDescs, address(d->DestAccelerationStructureData).c_str(),
                     address(d->ScratchAccelerationStructureData).c_str());
  if (d->SourceAccelerationStructureData) text += " update " + address(d->SourceAccelerationStructureData);
  if (in.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
    text += " instances " + address(in.InstanceDescs);
  } else {
    for (UINT i = 0; i < in.NumDescs && i < 4; ++i) {
      const auto& g = in.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY ? in.pGeometryDescs[i] : *in.ppGeometryDescs[i];
      if (g.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES)
        text += format(" tri v%u ", g.Triangles.VertexCount) + address(g.Triangles.VertexBuffer.StartAddress);
      else
        text += format(" other-geometry%u", UINT(g.Type));
    }
  }
  r.line("%s", text.c_str());
}
void marker(R& r, const char* what, UINT meta, const void* data, UINT size) {
  // Metadata 0 is UTF-16 text and 1 is ANSI; PIX's own encoding is left out.
  std::string text;
  if (data && meta <= 1)
    for (UINT i = 0; i < size && text.size() < 120; i += meta ? 1 : 2) {
      const char c = static_cast<const char*>(data)[i];
      if (!c) break;
      text += c >= 32 && c < 127 ? c : '?';
    }
  r.line("%s %s", what, meta <= 1 ? text.c_str() : format("(metadata %u, %u bytes)", meta, size).c_str());
}
HRESULT WINAPI reset(L* self, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pipeline) {
  auto hr = aco::orig<decltype(reset)>(self, slot_of<&L::Reset>())(self, allocator, pipeline);
  if (SUCCEEDED(hr) && !t_inside && g_follower) g_follower->begin(self);
#ifdef ANVIL12_VIEW
  if (SUCCEEDED(hr) && !t_inside && g_follower) g_follower->pipeline(self, pipeline_of(pipeline));
  if (SUCCEEDED(hr) && !t_inside && times::g_on) times::begin(self, pipeline);
  if (SUCCEEDED(hr) && !t_inside && steps::g_on) steps::begin(self), steps::pipeline(self, pipeline_of(pipeline));
#endif
  if (SUCCEEDED(hr) && !t_inside && recording()) {
    start(self);
    if (auto* r = recorded(self))
      if (auto* p = pipeline_of(pipeline)) r->line("pso P%u", p->id);
  }
  return hr;
}
}  // namespace

void hook_list(ID3D12GraphicsCommandList* list) {
  if ((*reinterpret_cast<void***>(list))[slot_of<&L::Reset>()] == reinterpret_cast<void*>(reset)) return;
  Inside inside;
  aco::hook_vtable(list, slot_of<&L::Reset>(), reinterpret_cast<void*>(reset));
#define ON(I, m, ...) ANVIL12_LIST(list, I, m, __VA_ARGS__)
  ON(L, Close, [](R&) {});
  ON(L, ClearState, [](R& r, ID3D12PipelineState* p) {
    r.graphics = r.compute = {};
    auto* s = pipeline_of(p);
    r.line("clear-state P%u", s ? s->id : 0);
  });
  ON(L, DrawInstanced, [](R& r, UINT v, UINT n, UINT, UINT) {
    bindings(r, r.graphics, 'g');
    r.line("draw v%u n%u", v, n);
  });
  ON(L, DrawIndexedInstanced, [](R& r, UINT v, UINT n, UINT, INT, UINT) {
    bindings(r, r.graphics, 'g');
    r.line("draw i%u n%u", v, n);
  });
  ON(L, Dispatch, [](R& r, UINT x, UINT y, UINT z) {
    bindings(r, r.compute, 'c');
    r.line("dispatch %u %u %u", x, y, z);
  });
  ON(L, ExecuteIndirect, [](R& r, ID3D12CommandSignature* s, UINT max, ID3D12Resource* args, UINT64 at,
                            ID3D12Resource* count, UINT64 count_at) {
    bindings(r, r.graphics, 'g');
    bindings(r, r.compute, 'c');
    auto* c = signature_of(s);
    auto* a = resource_of(args);
    r.line("indirect C%u max%u args %s+0x%llx%s count %s+0x%llx%s", c ? c->id : 0, max, name(a).c_str(),
           (unsigned long long)at, a && a->writable() ? " gpu-written" : "", name(count).c_str(),
           (unsigned long long)count_at, c && c->addresses ? " ADDRESSES" : "");
  });
  ON(L, CopyBufferRegion, [](R& r, ID3D12Resource* d, UINT64 at, ID3D12Resource* s, UINT64 from, UINT64 n) {
    r.line("copy-buffer %s+0x%llx < %s+0x%llx n%llu", name(d).c_str(), (unsigned long long)at, name(s).c_str(),
           (unsigned long long)from, (unsigned long long)n);
  });
  ON(L, CopyTextureRegion,
     [](R& r, const D3D12_TEXTURE_COPY_LOCATION* d, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION* s,
        const D3D12_BOX* box) {
       r.line("copy-texture %s < %s%s", location(*d).c_str(), location(*s).c_str(), box ? " part" : "");
     });
  ON(L, CopyResource, [](R& r, ID3D12Resource* d, ID3D12Resource* s) {
    r.line("copy %s < %s", name(d).c_str(), name(s).c_str());
  });
  ON(L, CopyTiles, [](R& r, ID3D12Resource* t, const D3D12_TILED_RESOURCE_COORDINATE*, const D3D12_TILE_REGION_SIZE*,
                      ID3D12Resource* b, UINT64, D3D12_TILE_COPY_FLAGS f) {
    r.line("copy-tiles %s %s flags%u", name(t).c_str(), name(b).c_str(), UINT(f));
  });
  ON(L, ResolveSubresource, [](R& r, ID3D12Resource* d, UINT, ID3D12Resource* s, UINT, DXGI_FORMAT f) {
    r.line("resolve %s < %s f%u", name(d).c_str(), name(s).c_str(), UINT(f));
  });
  ON(L, IASetPrimitiveTopology, [](R&, D3D12_PRIMITIVE_TOPOLOGY) {});
  ON(L, RSSetViewports, [](R& r, UINT n, const D3D12_VIEWPORT* v) {
    if (n && v) r.line("viewport n%u %g,%g %gx%g z%g-%g", n, v->TopLeftX, v->TopLeftY, v->Width, v->Height, v->MinDepth, v->MaxDepth);
  });
  ON(L, RSSetScissorRects, [](R& r, UINT n, const D3D12_RECT* v) {
    if (n && v) r.line("scissor n%u %ld,%ld-%ld,%ld", n, v->left, v->top, v->right, v->bottom);
  });
  ON(L, OMSetBlendFactor, [](R&, const FLOAT*) {});
  ON(L, OMSetStencilRef, [](R&, UINT) {});
  ON(L, SetPipelineState, [](R& r, ID3D12PipelineState* p) {
    auto* s = pipeline_of(p);
    r.line("pso P%u", s ? s->id : 0);
  });
  ON(L, ResourceBarrier, [](R& r, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    for (UINT i = 0; i < n; ++i) barrier(r, b[i]);
  });
  ON(L, ExecuteBundle, [](R& r, L* bundle) { r.line("bundle l%u", id_of(bundle)); });
  ON(L, SetDescriptorHeaps, [](R& r, UINT n, ID3D12DescriptorHeap* const* heaps) {
    std::string text;
    for (UINT i = 0; i < n; ++i) {
      auto* h = descriptor_heap_of(heaps[i]);
      text += format(" H%u", h ? h->id : 0);
    }
    r.line("heaps%s", text.c_str());
  });
  ON(L, SetComputeRootSignature, [](R& r, ID3D12RootSignature* s) { set_root(r, r.compute, 'c', s); });
  ON(L, SetGraphicsRootSignature, [](R& r, ID3D12RootSignature* s) { set_root(r, r.graphics, 'g', s); });
  ON(L, SetComputeRootDescriptorTable, [](R& r, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { bind(r.compute, i, h.ptr); });
  ON(L, SetGraphicsRootDescriptorTable,
     [](R& r, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) { bind(r.graphics, i, h.ptr); });
  ON(L, SetComputeRoot32BitConstant, [](R& r, UINT i, UINT v, UINT at) { constants(r, 'c', i, at, &v, 1); });
  ON(L, SetGraphicsRoot32BitConstant, [](R& r, UINT i, UINT v, UINT at) { constants(r, 'g', i, at, &v, 1); });
  ON(L, SetComputeRoot32BitConstants,
     [](R& r, UINT i, UINT n, const void* v, UINT at) { constants(r, 'c', i, at, v, n); });
  ON(L, SetGraphicsRoot32BitConstants,
     [](R& r, UINT i, UINT n, const void* v, UINT at) { constants(r, 'g', i, at, v, n); });
  ON(L, SetComputeRootConstantBufferView, [](R& r, UINT i, UINT64 va) { bind(r.compute, i, va); });
  ON(L, SetGraphicsRootConstantBufferView, [](R& r, UINT i, UINT64 va) { bind(r.graphics, i, va); });
  ON(L, SetComputeRootShaderResourceView, [](R& r, UINT i, UINT64 va) { bind(r.compute, i, va); });
  ON(L, SetGraphicsRootShaderResourceView, [](R& r, UINT i, UINT64 va) { bind(r.graphics, i, va); });
  ON(L, SetComputeRootUnorderedAccessView, [](R& r, UINT i, UINT64 va) { bind(r.compute, i, va); });
  ON(L, SetGraphicsRootUnorderedAccessView, [](R& r, UINT i, UINT64 va) { bind(r.graphics, i, va); });
  ON(L, IASetIndexBuffer, [](R& r, const D3D12_INDEX_BUFFER_VIEW* v) {
    r.line("index %s", v ? address(v->BufferLocation).c_str() : "0");
  });
  ON(L, IASetVertexBuffers, [](R& r, UINT first, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
    std::string text;
    for (UINT i = 0; v && i < n; ++i) text += " " + address(v[i].BufferLocation);
    r.line("vertex %u%s", first, text.c_str());
  });
  ON(L, SOSetTargets, [](R& r, UINT, UINT n, const D3D12_STREAM_OUTPUT_BUFFER_VIEW* v) {
    r.line("stream-output n%u %s", n, v && n ? address(v->BufferLocation).c_str() : "0");
  });
  ON(L, OMSetRenderTargets, [](R& r, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rt, WINBOOL single,
                               const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    std::string text;
    for (UINT i = 0; rt && i < n; ++i) {
      auto handle = single ? rt[0] : rt[i];
      if (single && i) {  // one handle to consecutive descriptors
        auto* v = view_at(handle);
        text += " " + (v ? name(v[i]) : std::string("?"));
      } else {
        text += " " + target(handle);
      }
    }
    if (ds) text += " " + target(*ds);
    r.line("targets%s", text.c_str());
  });
  ON(L, ClearDepthStencilView, [](R& r, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS, FLOAT z, UINT8, UINT n,
                                  const D3D12_RECT*) { r.line("clear %s z%g rects%u", target(h).c_str(), z, n); });
  ON(L, ClearRenderTargetView, [](R& r, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT*, UINT n, const D3D12_RECT*) {
    r.line("clear %s rects%u", target(h).c_str(), n);
  });
  ON(L, ClearUnorderedAccessViewUint, [](R& r, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                         ID3D12Resource* x, const UINT*, UINT, const D3D12_RECT*) {
    r.line("clear-uav %s", name(x).c_str());
  });
  ON(L, ClearUnorderedAccessViewFloat, [](R& r, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                          ID3D12Resource* x, const FLOAT*, UINT, const D3D12_RECT*) {
    r.line("clear-uav %s", name(x).c_str());
  });
  ON(L, DiscardResource,
     [](R& r, ID3D12Resource* x, const D3D12_DISCARD_REGION*) { r.line("discard %s", name(x).c_str()); });
  ON(L, BeginQuery, [](R& r, ID3D12QueryHeap*, D3D12_QUERY_TYPE t, UINT i) { r.line("query-begin t%u %u", UINT(t), i); });
  ON(L, EndQuery, [](R& r, ID3D12QueryHeap*, D3D12_QUERY_TYPE t, UINT i) { r.line("query-end t%u %u", UINT(t), i); });
  ON(L, ResolveQueryData, [](R& r, ID3D12QueryHeap*, D3D12_QUERY_TYPE t, UINT, UINT n, ID3D12Resource* d, UINT64) {
    r.line("query-resolve t%u n%u %s", UINT(t), n, name(d).c_str());
  });
  ON(L, SetPredication, [](R& r, ID3D12Resource* x, UINT64, D3D12_PREDICATION_OP) {
    r.line("predication %s", name(x).c_str());
  });
  ON(L, SetMarker, [](R& r, UINT m, const void* d, UINT n) { marker(r, "marker", m, d, n); });
  ON(L, BeginEvent, [](R& r, UINT m, const void* d, UINT n) { marker(r, "event", m, d, n); });
  ON(L, EndEvent, [](R& r) { r.line("event-end"); });

  ComPtr<L1> l1;
  if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l1)))) {
#undef ON
#define ON(I, m, ...) ANVIL12_LIST(l1.Get(), I, m, __VA_ARGS__)
    ON(L1, AtomicCopyBufferUINT, [](R& r, ID3D12Resource* d, UINT64, ID3D12Resource* s, UINT64, UINT,
                                    ID3D12Resource* const*, const D3D12_SUBRESOURCE_RANGE_UINT64*) {
      r.line("atomic-copy %s < %s", name(d).c_str(), name(s).c_str());
    });
    ON(L1, AtomicCopyBufferUINT64, [](R& r, ID3D12Resource* d, UINT64, ID3D12Resource* s, UINT64, UINT,
                                      ID3D12Resource* const*, const D3D12_SUBRESOURCE_RANGE_UINT64*) {
      r.line("atomic-copy %s < %s", name(d).c_str(), name(s).c_str());
    });
    ON(L1, OMSetDepthBounds, [](R& r, FLOAT a, FLOAT b) { r.line("depth-bounds %g %g", a, b); });
    ON(L1, SetSamplePositions, [](R& r, UINT n, UINT, D3D12_SAMPLE_POSITION*) { r.line("sample-positions n%u", n); });
    ON(L1, ResolveSubresourceRegion, [](R& r, ID3D12Resource* d, UINT, UINT, UINT, ID3D12Resource* s, UINT, D3D12_RECT*,
                                        DXGI_FORMAT f, D3D12_RESOLVE_MODE m) {
      r.line("resolve %s < %s f%u mode%u", name(d).c_str(), name(s).c_str(), UINT(f), UINT(m));
    });
    ON(L1, SetViewInstanceMask, [](R& r, UINT m) { r.line("view-instances 0x%x", m); });
  }
  ComPtr<L2> l2;
  if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l2))))
    ANVIL12_LIST(l2.Get(), L2, WriteBufferImmediate,
                 [](R& r, UINT n, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER* p, const D3D12_WRITEBUFFERIMMEDIATE_MODE*) {
                   r.line("write-immediate n%u %s", n, n && p ? address(p->Dest).c_str() : "0");
                 });
  ComPtr<L3> l3;
  if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l3))))
    ANVIL12_LIST(l3.Get(), L3, SetProtectedResourceSession, [](R& r, ID3D12ProtectedResourceSession* s) {
      r.line("protected-session %s", s ? "set" : "none");
    });
  ComPtr<L4> l4;
  if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l4)))) {
#undef ON
#define ON(I, m, ...) ANVIL12_LIST(l4.Get(), I, m, __VA_ARGS__)
    ON(L4, BeginRenderPass, [](R& r, UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rt,
                               const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS f) {
      std::string text;
      for (UINT i = 0; i < n; ++i)
        text += " " + target(rt[i].cpuDescriptor) +
                format("(%u>%u)", UINT(rt[i].BeginningAccess.Type), UINT(rt[i].EndingAccess.Type));
      if (ds) text += " " + target(ds->cpuDescriptor);
      r.line("render-pass flags%u%s", UINT(f), text.c_str());
    });
    ON(L4, EndRenderPass, [](R& r) { r.line("render-pass-end"); });
    ON(L4, InitializeMetaCommand, [](R& r, ID3D12MetaCommand*, const void*, SIZE_T) { r.line("meta-init"); });
    ON(L4, ExecuteMetaCommand, [](R& r, ID3D12MetaCommand*, const void*, SIZE_T) { r.line("meta-execute"); });
    ON(L4, BuildRaytracingAccelerationStructure,
       [](R& r, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* d, UINT n,
          const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC*) {
         structure(r, d);
         if (n) r.line("accel-postbuild n%u", n);
       });
    ON(L4, EmitRaytracingAccelerationStructurePostbuildInfo,
       [](R& r, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* d, UINT n, const UINT64*) {
         r.line("accel-info n%u to %s", n, d ? address(d->DestBuffer).c_str() : "0");
       });
    ON(L4, CopyRaytracingAccelerationStructure,
       [](R& r, UINT64 d, UINT64 s, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE m) {
         r.line("accel-copy %s < %s mode%u", address(d).c_str(), address(s).c_str(), UINT(m));
       });
    ON(L4, SetPipelineState1, [](R& r, ID3D12StateObject* s) { r.line("state-object #%u", id_of(s)); });
    ON(L4, DispatchRays, [](R& r, const D3D12_DISPATCH_RAYS_DESC* d) {
      bindings(r, r.compute, 'c');
      r.line("dispatch-rays %u %u %u", d->Width, d->Height, d->Depth);
    });
  }
  ComPtr<L5> l5;
  if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l5)))) {
    ANVIL12_LIST(l5.Get(), L5, RSSetShadingRate,
                 [](R& r, D3D12_SHADING_RATE v, const D3D12_SHADING_RATE_COMBINER*) { r.line("shading-rate %u", UINT(v)); });
    ANVIL12_LIST(l5.Get(), L5, RSSetShadingRateImage,
                 [](R& r, ID3D12Resource* x) { r.line("shading-rate-image %s", name(x).c_str()); });
  }
  ComPtr<L6> l6;
  if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l6))))
    ANVIL12_LIST(l6.Get(), L6, DispatchMesh, [](R& r, UINT x, UINT y, UINT z) {
      bindings(r, r.graphics, 'g');
      r.line("dispatch-mesh %u %u %u", x, y, z);
    });
  ComPtr<L7> l7;
  if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l7))))
    ANVIL12_LIST(l7.Get(), L7, Barrier, [](R& r, UINT32 n, const D3D12_BARRIER_GROUP* g) { groups(r, n, g); });
  ComPtr<List8> l8;
  if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l8))))
    ANVIL12_LIST(l8.Get(), List8, OMSetFrontAndBackStencilRef, [](R&, UINT, UINT) {});
  ComPtr<List9> l9;
  if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l9)))) {
    ANVIL12_LIST(l9.Get(), List9, RSSetDepthBias, [](R&, FLOAT, FLOAT, FLOAT) {});
    ANVIL12_LIST(l9.Get(), List9, IASetIndexBufferStripCutValue, [](R&, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE) {});
  }
  ComPtr<List10> l10;
  if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l10)))) {
    ANVIL12_LIST(l10.Get(), List10, SetProgram, [](R& r, const void*) { r.line("program"); });
    ANVIL12_LIST(l10.Get(), List10, DispatchGraph, [](R& r, const void*) { r.line("dispatch-graph"); });
  }
#undef ON
}
}  // namespace anvil12
