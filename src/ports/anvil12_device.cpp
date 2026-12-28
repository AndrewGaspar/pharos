// What the game creates on the device, and what it submits to its queues.
#include <algorithm>
#include <mutex>
#include <set>

#include "ports/anvil12_hook.h"
#include "ports/anvil12_newer.h"
#include "ports/anvil12_out.h"

namespace anvil12 {
namespace {
using D = ID3D12Device;
using D1 = ID3D12Device1;
using D2 = ID3D12Device2;
using D3 = ID3D12Device3;
using D4 = ID3D12Device4;
using D5 = ID3D12Device5;
using D6 = ID3D12Device6;
using D7 = ID3D12Device7;
using D8 = ID3D12Device8;
using D9 = ID3D12Device9;
using D10 = ID3D12Device10;
using Q = ID3D12CommandQueue;

std::string shader(const char* stage, const D3D12_SHADER_BYTECODE& code) {
  return code.pShaderBytecode && code.BytecodeLength ? format(" %s=", stage) + digest(code) : std::string();
}
UINT root_id(ID3D12RootSignature* root) {
  auto* r = root_of(root);
  return r ? r->id : 0;
}
std::string describe(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) {
  auto text = format("graphics S%u", root_id(d.pRootSignature)) + shader("vs", d.VS) + shader("ps", d.PS) +
              shader("ds", d.DS) + shader("hs", d.HS) + shader("gs", d.GS) + " rt=";
  for (UINT i = 0; i < d.NumRenderTargets && i < 8; ++i) text += format("%s%u", i ? "," : "", UINT(d.RTVFormats[i]));
  return text + format(" ds=%u depth=%d write=%d func=%u", UINT(d.DSVFormat), d.DepthStencilState.DepthEnable,
                       UINT(d.DepthStencilState.DepthWriteMask), UINT(d.DepthStencilState.DepthFunc));
}
std::string describe(const D3D12_COMPUTE_PIPELINE_STATE_DESC& d) {
  return format("compute S%u", root_id(d.pRootSignature)) + shader("cs", d.CS);
}
// A pipeline state stream: {type, payload} pairs aligned to pointers. The payload sizes of the types this
// header knows; an unknown type ends the walk and is named in the text.
std::string describe(const D3D12_PIPELINE_STATE_STREAM_DESC& d) {
  const auto* at = static_cast<const char*>(d.pPipelineStateSubobjectStream);
  if (!at) return "stream empty";
  const char* const end = at + d.SizeInBytes;
  std::string text = "stream";
  auto up = [](size_t v, size_t a) { return (v + a - 1) / a * a; };
  while (at + sizeof(UINT) <= end) {
    const UINT type = *reinterpret_cast<const UINT*>(at);
    size_t size{}, align = 4;
    switch (type) {
      case 0x0: size = sizeof(void*), align = 8; break;
      case 0x1: case 0x2: case 0x3: case 0x4: case 0x5: case 0x6: case 0x18: case 0x19:
        size = sizeof(D3D12_SHADER_BYTECODE), align = 8; break;
      case 0x7: size = sizeof(D3D12_STREAM_OUTPUT_DESC), align = 8; break;
      case 0x8: size = sizeof(D3D12_BLEND_DESC); break;
      case 0xa: size = sizeof(D3D12_RASTERIZER_DESC); break;
      case 0xb: size = sizeof(D3D12_DEPTH_STENCIL_DESC); break;
      case 0xc: size = sizeof(D3D12_INPUT_LAYOUT_DESC), align = 8; break;
      case 0x9: case 0xd: case 0xe: case 0x10: case 0x12: case 0x14: size = 4; break;
      case 0xf: size = sizeof(D3D12_RT_FORMAT_ARRAY); break;
      case 0x11: size = sizeof(DXGI_SAMPLE_DESC); break;
      case 0x13: size = sizeof(D3D12_CACHED_PIPELINE_STATE), align = 8; break;
      case 0x15: size = sizeof(D3D12_DEPTH_STENCIL_DESC1); break;
      case 0x16: size = sizeof(D3D12_VIEW_INSTANCING_DESC), align = 8; break;
      default: return text + format(" unknown-subobject-0x%x", type);
    }
    const char* data = at + up(4, align);
    if (data + size > end) break;
    if (align == 8 && size == sizeof(void*)) text += format(" S%u", root_id(*reinterpret_cast<ID3D12RootSignature* const*>(data)));
    static const char* const stages[] = {"", "vs", "ps", "ds", "hs", "gs", "cs"};
    if (type >= 1 && type <= 6) text += shader(stages[type], *reinterpret_cast<const D3D12_SHADER_BYTECODE*>(data));
    if (type == 0x18) text += shader("as", *reinterpret_cast<const D3D12_SHADER_BYTECODE*>(data));
    if (type == 0x19) text += shader("ms", *reinterpret_cast<const D3D12_SHADER_BYTECODE*>(data));
    if (type == 0xf) {
      const auto& rt = *reinterpret_cast<const D3D12_RT_FORMAT_ARRAY*>(data);
      text += " rt=";
      for (UINT i = 0; i < rt.NumRenderTargets && i < 8; ++i) text += format("%s%u", i ? "," : "", UINT(rt.RTFormats[i]));
    }
    if (type == 0x10) text += format(" ds=%u", *reinterpret_cast<const UINT*>(data));
    if (type == 0x16)
      if (const UINT n = reinterpret_cast<const D3D12_VIEW_INSTANCING_DESC*>(data)->ViewInstanceCount)
        text += format(" VIEW-INSTANCES=%u", n);
    at += up(up(4, align) + size, sizeof(void*));
  }
  return text;
}

template <class T>
T* made(HRESULT hr, void** out) {
  return SUCCEEDED(hr) && out && *out ? static_cast<T*>(*out) : nullptr;
}
void created_list(HRESULT hr, void** out, bool open, ID3D12PipelineState* pipeline = nullptr) {
  auto* object = made<IUnknown>(hr, out);
  ComPtr<ID3D12GraphicsCommandList> list;
  if (!object || FAILED(object->QueryInterface(IID_PPV_ARGS(&list)))) return;
  hook_list(list.Get());
  if (open && g_follower) g_follower->begin(list.Get());
#ifdef ANVIL12_VIEW
  if (open && g_follower) g_follower->pipeline(list.Get(), pipeline_of(pipeline));
  if (open && times::g_on) times::begin(list.Get(), pipeline);
  if (open && steps::g_on) steps::begin(list.Get()), steps::pipeline(list.Get(), pipeline_of(pipeline));
#endif
  if (!open || !recording()) return;
  start(list.Get());
  if (auto* r = recorded(list.Get()))
    if (auto* p = pipeline_of(pipeline)) r->line("pso P%u", p->id);
}
void created_queue(HRESULT hr, const D3D12_COMMAND_QUEUE_DESC* desc, void** out) {
  auto* object = made<IUnknown>(hr, out);
  ComPtr<Q> queue;
  if (!object || !desc || FAILED(object->QueryInterface(IID_PPV_ARGS(&queue)))) return;
  hook_queue(queue.Get());
  out::line("queue q%u type%u priority%d flags%u", id_of(queue.Get()), UINT(desc->Type), int(desc->Priority),
            UINT(desc->Flags));
}
std::string guid(REFIID id) {
  return format("%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", id.Data1, id.Data2, id.Data3, id.Data4[0],
                id.Data4[1], id.Data4[2], id.Data4[3], id.Data4[4], id.Data4[5], id.Data4[6], id.Data4[7]);
}
View resource_view(char kind, ID3D12Resource* resource, UINT format) {
  View v;
  v.kind = kind;
  v.res = resource_of(resource);
  v.format = USHORT(format ? format : v.res ? UINT(v.res->desc.Format) : 0);
  return v;
}
void observe_library(IUnknown* object) {
  ComPtr<ID3D12PipelineLibrary> library;
  if (!object || FAILED(object->QueryInterface(IID_PPV_ARGS(&library)))) return;
  ANVIL12_HOOK(library.Get(), 'd', ID3D12PipelineLibrary, LoadGraphicsPipeline,
               [](auto*, HRESULT hr, LPCWSTR, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID, void** out) {
                 if (auto* p = made<IUnknown>(hr, out); p && d) add_pipeline(p, describe(*d) + " library");
               });
  ANVIL12_HOOK(library.Get(), 'd', ID3D12PipelineLibrary, LoadComputePipeline,
               [](auto*, HRESULT hr, LPCWSTR, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID, void** out) {
                 if (auto* p = made<IUnknown>(hr, out); p && d) add_pipeline(p, describe(*d) + " library");
               });
  ComPtr<ID3D12PipelineLibrary1> library1;
  if (SUCCEEDED(library.As(&library1)))
    ANVIL12_HOOK(library1.Get(), 'd', ID3D12PipelineLibrary1, LoadPipeline,
                 [](auto*, HRESULT hr, LPCWSTR, const D3D12_PIPELINE_STATE_STREAM_DESC* d, REFIID, void** out) {
                   if (auto* p = made<IUnknown>(hr, out); p && d) add_pipeline(p, describe(*d) + " library");
                 });
}
// Which versions of the device the game, and the libraries it loads, ask for.
HRESULT WINAPI query(D* self, REFIID id, void** out) {
  const auto hr = aco::orig<decltype(query)>(self, 0)(self, id, out);
  if (!t_inside) {
    static std::mutex lock;
    static std::set<std::string> seen;
    auto text = guid(id);
    std::lock_guard guard(lock);
    if (seen.insert(text).second) out::line("device interface asked %s: 0x%08lx", text.c_str(), hr);
  }
  return hr;
}
// Logged before it is forwarded: the constants in upload memory are certain to be this frame's.
Method execute_method;
void WINAPI execute(Q* queue, UINT n, ID3D12CommandList* const* lists) {
  if (!t_inside) {
    used(execute_method);
    if (g_capturing.load(std::memory_order_relaxed)) ++execute_method.frame;
#ifdef ANVIL12_VIEW
    if (steps::g_on) steps::submitting(queue, n, lists);
#endif
    if (g_follower) g_follower->submit(queue, n, lists);
    submit(queue, n, lists);  // a capture shows what the GPU gets
  }
  aco::orig<decltype(execute)>(queue, slot_of<&Q::ExecuteCommandLists>())(queue, n, lists);
#ifdef ANVIL12_VIEW
  if (!t_inside && times::g_on) times::submitted(queue, n, lists);
#endif
}
}  // namespace

void hook_queue(Q* queue) {
  Inside inside;
  ANVIL12_HOOK(queue, 'q', Q, Signal, [](Q* q, HRESULT, ID3D12Fence* f, UINT64 v) {
    event("SIGNAL q%u fence%u %llu", id_of(q), id_of(f), (unsigned long long)v);
  });
  ANVIL12_HOOK(queue, 'q', Q, Wait, [](Q* q, HRESULT, ID3D12Fence* f, UINT64 v) {
    event("WAIT q%u fence%u %llu", id_of(q), id_of(f), (unsigned long long)v);
  });
  add_method(execute_method, "ExecuteCommandLists", 'q');
  aco::hook_vtable(queue, slot_of<&Q::ExecuteCommandLists>(), reinterpret_cast<void*>(execute));
  ANVIL12_HOOK(queue, 'q', Q, UpdateTileMappings,
               [](Q* q, ID3D12Resource* r, UINT n, const D3D12_TILED_RESOURCE_COORDINATE*, const D3D12_TILE_REGION_SIZE*,
                  ID3D12Heap* h, UINT, const D3D12_TILE_RANGE_FLAGS*, const UINT*, const UINT*, D3D12_TILE_MAPPING_FLAGS) {
                 auto* m = heap_of(h);
                 event("TILES q%u %s regions%u M%u", id_of(q), name(r).c_str(), n, m ? m->id : 0);
               });
  ANVIL12_HOOK(queue, 'q', Q, CopyTileMappings,
               [](Q* q, ID3D12Resource* d, const D3D12_TILED_RESOURCE_COORDINATE*, ID3D12Resource* s,
                  const D3D12_TILED_RESOURCE_COORDINATE*, const D3D12_TILE_REGION_SIZE*, D3D12_TILE_MAPPING_FLAGS) {
                 event("TILES q%u %s < %s", id_of(q), name(d).c_str(), name(s).c_str());
               });
}

void hook_device(D* device) {
  static std::mutex lock;
  std::lock_guard guard(lock);
  Inside inside;
  D* dev = device;
#define ON(I, m, ...) ANVIL12_HOOK(dev, 'd', I, m, __VA_ARGS__)
  aco::hook_vtable(dev, 0, reinterpret_cast<void*>(query));
  ON(D, CreateCommandQueue,
     [](D*, HRESULT hr, const D3D12_COMMAND_QUEUE_DESC* d, REFIID, void** out) { created_queue(hr, d, out); });
  ON(D, CreateCommandList, [](D*, HRESULT hr, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*,
                              ID3D12PipelineState* p, REFIID, void** out) { created_list(hr, out, true, p); });
  ON(D, CreateGraphicsPipelineState,
     [](D*, HRESULT hr, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID, void** out) {
       if (auto* p = made<IUnknown>(hr, out); p && d) add_pipeline(p, describe(*d));
     });
  ON(D, CreateComputePipelineState,
     [](D*, HRESULT hr, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID, void** out) {
       if (auto* p = made<IUnknown>(hr, out); p && d) add_pipeline(p, describe(*d));
     });
  ON(D, CreateRootSignature, [](D*, HRESULT hr, UINT, const void* bytes, SIZE_T n, REFIID, void** out) {
    if (auto* r = made<IUnknown>(hr, out)) add_root(r, bytes, n);
  });
  ON(D, CreateCommandSignature,
     [](D*, HRESULT hr, const D3D12_COMMAND_SIGNATURE_DESC* d, ID3D12RootSignature* root, REFIID, void** out) {
       if (auto* s = made<IUnknown>(hr, out); s && d) add_signature(s, *d, root);
     });
  ON(D, CreateDescriptorHeap, [](D* self, HRESULT hr, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void** out) {
    if (auto* h = made<IUnknown>(hr, out)) add_descriptor_heap(self, h);
  });
  ON(D, CreateHeap, [](D*, HRESULT hr, const D3D12_HEAP_DESC*, REFIID, void** out) {
    if (auto* h = made<IUnknown>(hr, out)) add_heap(h);
  });
  ON(D, CreateCommittedResource,
     [](D*, HRESULT hr, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void** out) {
       if (auto* r = made<IUnknown>(hr, out)) add_resource(r, 'c');
     });
  ON(D, CreatePlacedResource, [](D*, HRESULT hr, ID3D12Heap* h, UINT64 at, const D3D12_RESOURCE_DESC*,
                                 D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void** out) {
    if (auto* r = made<IUnknown>(hr, out)) add_resource(r, 'p', h, at);
  });
  ON(D, CreateReservedResource, [](D*, HRESULT hr, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                   const D3D12_CLEAR_VALUE*, REFIID, void** out) {
    if (auto* r = made<IUnknown>(hr, out)) add_resource(r, 'r');
  });
  ON(D, CreateConstantBufferView, [](D*, const D3D12_CONSTANT_BUFFER_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    View v;
    v.kind = 'b';
    if (d) v.va = d->BufferLocation, v.size = d->SizeInBytes;
    write_view(h, v);
  });
  ON(D, CreateShaderResourceView,
     [](D*, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
       auto v = resource_view('t', r, d ? d->Format : 0);
       if (d) {
         v.dimension = UCHAR(d->ViewDimension);
         if (d->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) v.mip = d->Texture2D.MostDetailedMip;
         if (d->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE)
           v.va = d->RaytracingAccelerationStructure.Location;
       }
       write_view(h, v);
     });
  ON(D, CreateUnorderedAccessView, [](D*, ID3D12Resource* r, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC* d,
                                      D3D12_CPU_DESCRIPTOR_HANDLE h) {
    auto v = resource_view('u', r, d ? d->Format : 0);
    if (d) {
      v.dimension = UCHAR(d->ViewDimension);
      if (d->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D) v.mip = d->Texture2D.MipSlice;
    }
    write_view(h, v);
  });
  ON(D, CreateRenderTargetView,
     [](D*, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
       auto v = resource_view('r', r, d ? d->Format : 0);
       if (d && d->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D) v.mip = d->Texture2D.MipSlice;
       write_view(h, v);
     });
  ON(D, CreateDepthStencilView,
     [](D*, ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
       auto v = resource_view('d', r, d ? d->Format : 0);
       if (d && d->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D) v.mip = d->Texture2D.MipSlice;
       write_view(h, v);
     });
  ON(D, CopyDescriptorsSimple, [](D*, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE to, D3D12_CPU_DESCRIPTOR_HANDLE from,
                                  D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) copy_views(to, from, n);
  });
  ON(D, CopyDescriptors, [](D* self, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* to, const UINT* to_n, UINT ns,
                            const D3D12_CPU_DESCRIPTOR_HANDLE* from, const UINT* from_n, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) return;
    const SIZE_T stride = self->GetDescriptorHandleIncrementSize(type);
    UINT d{}, s{}, di{}, si{};
    while (d < nd && s < ns) {
      const UINT dn = to_n ? to_n[d] : 1, sn = from_n ? from_n[s] : 1;
      const UINT n = std::min(dn - di, sn - si);
      if (n) copy_views({to[d].ptr + di * stride}, {from[s].ptr + si * stride}, n);
      di += n, si += n;
      if (di >= dn) ++d, di = 0;
      if (si >= sn) ++s, si = 0;
    }
  });
#undef ON
#define NEWER(I, var) \
  ComPtr<I> var;      \
  if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&var))))
#define ON(var, I, m, ...) ANVIL12_HOOK(var.Get(), 'd', I, m, __VA_ARGS__)
  NEWER(D1, d1) ON(d1, D1, CreatePipelineLibrary, [](D1*, HRESULT hr, const void*, SIZE_T, REFIID, void** out) {
    observe_library(made<IUnknown>(hr, out));
  });
  NEWER(D2, d2)
  ON(d2, D2, CreatePipelineState, [](D2*, HRESULT hr, const D3D12_PIPELINE_STATE_STREAM_DESC* d, REFIID, void** out) {
    if (auto* p = made<IUnknown>(hr, out); p && d) add_pipeline(p, describe(*d));
  });
  NEWER(D3, d3) {
    ON(d3, D3, OpenExistingHeapFromAddress, [](D3*, HRESULT hr, const void*, REFIID, void** out) {
      if (auto* h = made<IUnknown>(hr, out)) add_heap(h);
    });
    ON(d3, D3, EnqueueMakeResident,
       [](D3*, HRESULT, D3D12_RESIDENCY_FLAGS, UINT, ID3D12Pageable* const*, ID3D12Fence*, UINT64) {});
  }
  NEWER(D4, d4) {
    ON(d4, D4, CreateCommandList1, [](D4*, HRESULT hr, UINT, D3D12_COMMAND_LIST_TYPE, D3D12_COMMAND_LIST_FLAGS, REFIID,
                                      void** out) { created_list(hr, out, false); });
    ON(d4, D4, CreateCommittedResource1,
       [](D4*, HRESULT hr, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
          D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID, void** out) {
         if (auto* r = made<IUnknown>(hr, out)) add_resource(r, 'c');
       });
    ON(d4, D4, CreateHeap1, [](D4*, HRESULT hr, const D3D12_HEAP_DESC*, ID3D12ProtectedResourceSession*, REFIID,
                               void** out) {
      if (auto* h = made<IUnknown>(hr, out)) add_heap(h);
    });
    ON(d4, D4, CreateReservedResource1,
       [](D4*, HRESULT hr, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*,
          ID3D12ProtectedResourceSession*, REFIID, void** out) {
         if (auto* r = made<IUnknown>(hr, out)) add_resource(r, 'r');
       });
  }
  NEWER(D5, d5) {
    ON(d5, D5, CreateMetaCommand,
       [](D5*, HRESULT hr, REFGUID id, UINT, const void*, SIZE_T, REFIID, void**) {
         out::line("meta command %s: 0x%08lx", guid(id).c_str(), hr);
       });
    ON(d5, D5, CreateStateObject, [](D5*, HRESULT hr, const D3D12_STATE_OBJECT_DESC* d, REFIID, void**) {
      out::line("state object type%u subobjects%u: 0x%08lx", d ? UINT(d->Type) : 0, d ? d->NumSubobjects : 0, hr);
    });
    ON(d5, D5, GetRaytracingAccelerationStructurePrebuildInfo,
       [](D5*, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS*,
          D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO*) {});
  }
  NEWER(D6, d6)
  ON(d6, D6, SetBackgroundProcessingMode,
     [](D6*, HRESULT, D3D12_BACKGROUND_PROCESSING_MODE, D3D12_MEASUREMENTS_ACTION, HANDLE, WINBOOL*) {});
  NEWER(D7, d7)
  ON(d7, D7, AddToStateObject,
     [](D7*, HRESULT, const D3D12_STATE_OBJECT_DESC*, ID3D12StateObject*, REFIID, void**) {});
  NEWER(D8, d8) {
    ON(d8, D8, CreateCommittedResource2,
       [](D8*, HRESULT hr, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC1*,
          D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, REFIID, void** out) {
         if (auto* r = made<IUnknown>(hr, out)) add_resource(r, 'c');
       });
    ON(d8, D8, CreatePlacedResource1, [](D8*, HRESULT hr, ID3D12Heap* h, UINT64 at, const D3D12_RESOURCE_DESC1*,
                                         D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void** out) {
      if (auto* r = made<IUnknown>(hr, out)) add_resource(r, 'p', h, at);
    });
    ON(d8, D8, CreateSamplerFeedbackUnorderedAccessView,
       [](D8*, ID3D12Resource*, ID3D12Resource* feedback, D3D12_CPU_DESCRIPTOR_HANDLE h) {
         write_view(h, resource_view('u', feedback, 0));
       });
  }
  NEWER(D9, d9) {
    ON(d9, D9, CreateShaderCacheSession,
       [](D9*, HRESULT, const D3D12_SHADER_CACHE_SESSION_DESC*, REFIID, void**) {});
    ON(d9, D9, CreateCommandQueue1, [](D9*, HRESULT hr, const D3D12_COMMAND_QUEUE_DESC* d, REFIID, REFIID, void** out) {
      created_queue(hr, d, out);
    });
  }
  NEWER(D10, d10) {
    ON(d10, D10, CreateCommittedResource3,
       [](D10*, HRESULT hr, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC1*,
          D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, UINT32, const DXGI_FORMAT*,
          REFIID, void** out) {
         if (auto* r = made<IUnknown>(hr, out)) add_resource(r, 'c');
       });
    ON(d10, D10, CreatePlacedResource2,
       [](D10*, HRESULT hr, ID3D12Heap* h, UINT64 at, const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT,
          const D3D12_CLEAR_VALUE*, UINT32, const DXGI_FORMAT*, REFIID, void** out) {
         if (auto* r = made<IUnknown>(hr, out)) add_resource(r, 'p', h, at);
       });
    ON(d10, D10, CreateReservedResource2,
       [](D10*, HRESULT hr, const D3D12_RESOURCE_DESC*, D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*,
          ID3D12ProtectedResourceSession*, UINT32, const DXGI_FORMAT*, REFIID, void** out) {
         if (auto* r = made<IUnknown>(hr, out)) add_resource(r, 'r');
       });
  }
  NEWER(Device11, d11) ON(d11, Device11, CreateSampler2, [](Device11*, const void*, D3D12_CPU_DESCRIPTOR_HANDLE) {});
#undef ON
#undef NEWER
}
}  // namespace anvil12
