#include "neural/bridge.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>

#include "core/log.h"
#include "dlss/kernels.h"
#include "fg/device_gate.h"

namespace aco::neural {
namespace {
constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, kWrite = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRest = D3D12_RESOURCE_STATE_COMMON;

double now_ms() {
  LARGE_INTEGER t, f;
  QueryPerformanceCounter(&t), QueryPerformanceFrequency(&f);
  return 1000. * double(t.QuadPart) / double(f.QuadPart);
}
// What a shared copy of a texture is made as: the depth formats can't be shared, their colour relatives can, and CopyResource goes between them.
DXGI_FORMAT plain(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    default: return f;
  }
}
bool usable(DXGI_FORMAT f) { return f == DXGI_FORMAT_R32_FLOAT || f == DXGI_FORMAT_R16G16_FLOAT || f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R16G16B16A16_FLOAT; }
constexpr char kConvert[] = R"(
Texture2D<float4> from : register(t0);
RWTexture2D<float4> to : register(u0);
[numthreads(8, 8, 1)]
void main(uint2 p : SV_DispatchThreadID) {
  float4 v = from.Load(int3(p, 0));
#if HOW == 1
  v.rgb = v.rgb <= .04045 ? v.rgb / 12.92 : pow(max((v.rgb + .055) / 1.055, 0), 2.4);
#elif HOW == 2
  v.rgb = saturate(v.rgb);
  v.rgb = v.rgb <= .0031308 ? v.rgb * 12.92 : 1.055 * pow(max(v.rgb, 1e-6), 1 / 2.4) - .055;
#endif
  to[p] = v;
}
)";
}  // namespace

bool Bridge::refuse(const char* step, NVSDK_NGX_Result r) {
  if (!refused_) refused_ = step, why_ = r, ACO_LOG("neural: refused at %s: %s (0x%08x); off from here on", step, ngx::result_str(r), unsigned(r));
  return false;
}

bool Bridge::start(ID3D11Device* d11, ID3D12Device* d12, HMODULE core) {
  if (refused_) return false;
  if (queue_) return true;
  const auto broken = [&](const char* what, HRESULT hr) { ACO_LOG("neural: %s: 0x%08lx", what, hr); queue_.Reset(); return refuse("the bridge", NVSDK_NGX_Result_Fail); };
  HRESULT hr;
  ComPtr<ID3D11DeviceContext> ctx;
  d11->GetImmediateContext(&ctx);
  if (FAILED(hr = d11->QueryInterface(IID_PPV_ARGS(&d11_))) || FAILED(hr = ctx.As(&ctx_))) return broken("no ID3D11Device5", hr);
  d12_ = d12;
  const auto find = [&](auto& f, const char* name) { return (f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(reinterpret_cast<void*>(GetProcAddress(core, name)))) != nullptr; };
  if (!find(capabilities_, "NVSDK_NGX_D3D12_GetCapabilityParameters") || !find(create_, "NVSDK_NGX_D3D12_CreateFeature") || !find(evaluate_, "NVSDK_NGX_D3D12_EvaluateFeature") ||
      !find(release_, "NVSDK_NGX_D3D12_ReleaseFeature"))
    return broken("the NGX core has no Direct3D 12", E_NOINTERFACE);
  const D3D12_COMMAND_QUEUE_DESC q{D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_HIGH, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
  if (FAILED(hr = d12->CreateCommandQueue(&q, IID_PPV_ARGS(&queue_))) || FAILED(hr = queue_->GetTimestampFrequency(&frequency_))) return broken("queue", hr);
  const D3D11_QUERY_DESC span{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, stamp{D3D11_QUERY_TIMESTAMP, 0};
  for (auto& s : slot_) {
    if (FAILED(hr = d12->CreateCommandAllocator(q.Type, IID_PPV_ARGS(&s.allocator))) || FAILED(hr = d11->CreateQuery(&span, &s.span))) return broken("allocator or query", hr);
    for (auto& a : s.at) if (FAILED(hr = d11->CreateQuery(&stamp, &a))) return broken("query", hr);
  }
  if (FAILED(hr = d12->CreateCommandList(0, q.Type, slot_[0].allocator.Get(), nullptr, IID_PPV_ARGS(&list_))) || FAILED(hr = list_->Close())) return broken("list", hr);
#ifdef NEURAL_TEST
  if (!fences_) {
    ACO_LOG("neural: TEST ONLY: the two shared fences are REPLACED by waiting on the processor; this is no test of the real bridge's fences or of its times");
    if (FAILED(hr = d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&out12_)))) return broken("the replacement's fence", hr);
  } else
#endif
  {
    HANDLE h{};
    if (FAILED(hr = d11_->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&in11_))) || FAILED(hr = in11_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h))) return broken("the fence there", hr);
    hr = d12->OpenSharedHandle(h, IID_PPV_ARGS(&in12_)), CloseHandle(h);
    if (FAILED(hr)) return broken("the fence there, opened", hr);
    if (FAILED(hr = d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&out12_))) || FAILED(hr = d12->CreateSharedHandle(out12_.Get(), nullptr, GENERIC_ALL, nullptr, &h))) return broken("the fence back", hr);
    hr = d11_->OpenSharedFence(h, IID_PPV_ARGS(&out11_)), CloseHandle(h);
    if (FAILED(hr)) return broken("the fence back, opened", hr);
  }
  const D3D12_QUERY_HEAP_DESC clocks{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, ring * 2, 0};
  D3D12_RESOURCE_DESC b{};
  b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, b.Width = ring * 2 * sizeof(UINT64), b.Height = b.DepthOrArraySize = b.MipLevels = 1, b.SampleDesc.Count = 1, b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  const D3D12_HEAP_PROPERTIES back{D3D12_HEAP_TYPE_READBACK};
  void* m{};
  if (FAILED(hr = d12->CreateQueryHeap(&clocks, IID_PPV_ARGS(&clocks_))) ||
      FAILED(hr = d12->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&stamps_))) || FAILED(hr = stamps_->Map(0, nullptr, &m)))
    return broken("clocks", hr);
  stamp_ = static_cast<const UINT64*>(m);
  std::thread([this] { watch(); }).detach();  // the bridge lives as long as the process
  ACO_LOG("neural: the bridge to Direct3D 12 is ready");
  return true;
}

// Direct3D 11's queue waits for a value that only Direct3D 12 gives. If that never comes, the game would hang for good: then this gives it, and DLSS 5 stays off.
void Bridge::watch() {
  UINT64 seen = 0;
  for (double since = now_ms();; Sleep(250)) {
    const UINT64 is = out12_->GetCompletedValue(), want = out_;
    if (is >= want || is != seen) { seen = is, since = now_ms(); continue; }
    if (now_ms() - since < (is < 4 ? 30000 : 3000)) continue;  // the first ones may compile the network
    lost_ = true;
    ACO_LOG("neural: Direct3D 12 doesn't finish (%llu of %llu): letting Direct3D 11 go on without it", is, want);
    out12_->Signal(want);
    return;
  }
}

bool Bridge::wait(UINT64 value) {
  for (const double end = now_ms() + 35000; out12_->GetCompletedValue() < value; Sleep(0))
    if (lost_ || now_ms() > end) return false;
  return !lost_;
}

#ifdef NEURAL_TEST
bool Bridge::wait11() {
  const D3D11_QUERY_DESC d{D3D11_QUERY_EVENT, 0};
  ComPtr<ID3D11Query> q;
  if (FAILED(d11_->CreateQuery(&d, &q))) return false;
  ctx_->End(q.Get()), ctx_->Flush();
  HRESULT hr;
  for (const double end = now_ms() + 35000; (hr = ctx_->GetData(q.Get(), nullptr, 0, 0)) == S_FALSE && now_ms() < end;) Sleep(0);
  return hr == S_OK;
}
#endif
UINT64 Bridge::submit(UINT64 after) {
  if (after) queue_->Wait(in12_.Get(), after);
  ID3D12CommandList* one[] = {list_.Get()};
  queue_->ExecuteCommandLists(1, one);
  const UINT64 v = out_ + 1;
  queue_->Signal(out12_.Get(), v);
  return out_ = v;
}

bool Bridge::share(Shared& s, D3D11_TEXTURE2D_DESC d, bool written) {
  d.Format = plain(d.Format);
  if (d.SampleDesc.Count != 1 || d.ArraySize != 1 || !usable(d.Format)) {
    ACO_LOG("neural: a texture of format %d, %u samples, %u layers can't go over", d.Format, d.SampleDesc.Count, d.ArraySize);
    return refuse("a texture's format", NVSDK_NGX_Result_FAIL_UnsupportedInputFormat);
  }
  if (s.t12 && s.desc.Width == d.Width && s.desc.Height == d.Height && s.desc.Format == d.Format) return true;
  if (s.t12 && !wait(out_)) return refuse("waiting for a texture", NVSDK_NGX_Result_Fail);
  s = {};
  d.MipLevels = 1, d.Usage = D3D11_USAGE_DEFAULT, d.CPUAccessFlags = 0;
  d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (written ? D3D11_BIND_UNORDERED_ACCESS : 0), d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
  ComPtr<IDXGIResource1> r;
  HANDLE h{};
  HRESULT hr = d11_->CreateTexture2D(&d, nullptr, &s.t11);
  if (SUCCEEDED(hr)) hr = s.t11.As(&r);
  if (SUCCEEDED(hr)) hr = r->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h);
  if (SUCCEEDED(hr)) hr = d12_->OpenSharedHandle(h, IID_PPV_ARGS(&s.t12));
  if (h) CloseHandle(h);
  ACO_LOG("neural: shared texture %ux%u format %d -> 0x%08lx", d.Width, d.Height, d.Format, hr);
  if (FAILED(hr)) return s = {}, refuse("a shared texture", NVSDK_NGX_Result_FAIL_OutOfGPUMemory);
  s.desc = d;
  return true;
}

// `same` goes both ways between 8 bits and floats, the other two change between sRGB code and light.
bool Bridge::converters(Feed::As as) {
  const auto make = [&](ComPtr<ID3D11ComputeShader>& s, int how) {
    if (s) return true;
    const std::string text = "#define HOW " + std::to_string(how) + "\n" + kConvert;
    s.Attach(kernels::compile(d11_.Get(), text.data(), text.size(), "neural_convert"));
    return s != nullptr;
  };
  return as == Feed::bytes || (as == Feed::code ? make(same_, 0) : make(to_light_, 1) && make(to_code_, 2)) || refuse("a shader", NVSDK_NGX_Result_Fail);
}

bool Bridge::convert(ID3D11ComputeShader* how, ID3D11Texture2D* from, ID3D11Texture2D* to) {
  ComPtr<ID3D11ShaderResourceView> in;
  ComPtr<ID3D11UnorderedAccessView> out;
  if (FAILED(d11_->CreateShaderResourceView(from, nullptr, &in)) || FAILED(d11_->CreateUnorderedAccessView(to, nullptr, &out))) return false;
  D3D11_TEXTURE2D_DESC d;
  to->GetDesc(&d);
  ID3D11ShaderResourceView* no_in{};
  ID3D11UnorderedAccessView* no_out{};
  ctx_->CSSetShader(how, nullptr, 0), ctx_->CSSetShaderResources(0, 1, in.GetAddressOf()), ctx_->CSSetUnorderedAccessViews(0, 1, out.GetAddressOf(), nullptr);
  ctx_->Dispatch((d.Width + 7) / 8, (d.Height + 7) / 8, 1);
  ctx_->CSSetShaderResources(0, 1, &no_in), ctx_->CSSetUnorderedAccessViews(0, 1, &no_out, nullptr);
  return true;
}

bool Bridge::input(Shared& s, ID3D11Resource* from, bool written) {
  ComPtr<ID3D11Texture2D> t;
  D3D11_TEXTURE2D_DESC d;
  if (FAILED(from->QueryInterface(IID_PPV_ARGS(&t)))) return refuse("an input", NVSDK_NGX_Result_FAIL_InvalidParameter);
  t->GetDesc(&d);
  return share(s, d, written);
}

bool Bridge::ensure(Eye& e, unsigned width, unsigned height, const Look& look) {
  if (e.handle && e.width == width && e.height == height && e.preset == look.preset) return true;
  if (!wait(out_)) return refuse("waiting for the GPU", NVSDK_NGX_Result_Fail);
  if (e.handle) release_(e.handle), e.handle = nullptr;
  e.ran = false;
  if (!e.params) {
    NVSDK_NGX_Parameter* p{};
    const auto r = capabilities_(&p);  // the core's own: with freshly allocated ones the library is reported not to start
    if (NVSDK_NGX_FAILED(r) || !p) return refuse("capability parameters", r);
    e.params = ngx::Params(p);
    int available = -1, old_driver = -1, first = 0;
    e.params.get("DLSSNR.Available", &available), e.params.get("DLSSNR.NeedsUpdatedDriver", &old_driver), e.params.get("DLSSNR.FeatureInitResult", &first);
    ACO_LOG("neural: available=%d, needs a newer driver=%d, first answer %s", available, old_driver, ngx::result_str(NVSDK_NGX_Result(first)));
    if (available == 0) return refuse("available", NVSDK_NGX_Result(first));
  }
  set_create(e.params, width, height, look);
  auto& s = slot_[next_];
  if (FAILED(s.allocator->Reset()) || FAILED(list_->Reset(s.allocator.Get(), nullptr))) return refuse("a list", NVSDK_NGX_Result_Fail);
  NVSDK_NGX_Result r;
  {
    const std::lock_guard gate(device_gate());  // it compiles kernels
    r = create_(list_.Get(), feature, e.params.get(), &e.handle);
    list_->Close();
    if (NVSDK_NGX_FAILED(r) || !e.handle) return e.handle = nullptr, refuse("create", r);
    s.done = submit(0);
    if (!wait(s.done)) return refuse("waiting for create", NVSDK_NGX_Result_Fail);
  }
  e.width = width, e.height = height, e.preset = look.preset;
  ACO_LOG("neural: DLSS 5 on Direct3D 12 (eye %d) %ux%u, preset %d; the library says %llu MB", int(&e - eye_), width, height, look.preset, neural::memory(e.params) >> 20);
  return true;
}

void Bridge::collect(int i) {
  auto& s = slot_[i];
  if (!s.timed) return;
  s.timed = false;
  D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d{};
  UINT64 t[4]{};
  if (ctx_->GetData(s.span.Get(), &d, sizeof(d), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK || d.Disjoint || !d.Frequency || !frequency_) return;
  for (int k = 0; k < 4; ++k) if (ctx_->GetData(s.at[k].Get(), &t[k], sizeof(t[k]), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
  const UINT64 a = stamp_[i * 2], b = stamp_[i * 2 + 1];
  const auto ms = [](UINT64 from, UINT64 to, UINT64 f) { return 1000. * double(to - from) / double(f); };
  ++sum_.frames;
  sum_.copy_in += ms(t[0], t[1], d.Frequency), sum_.network += ms(a, b, frequency_), sum_.copy_out += ms(t[2], t[3], d.Frequency), sum_.cpu += s.cpu;
  // The same card's clock for both devices: then everything is in order. Otherwise the two ways stay unknown.
  if (d.Frequency == frequency_ && t[1] <= a && a <= b && b <= t[2]) ++sum_.comparable, sum_.there += ms(t[1], a, frequency_), sum_.back += ms(b, t[2], frequency_);
}

Times Bridge::times() {
  Times t = sum_;
  sum_ = {};
  for (double* v : {&t.copy_in, &t.network, &t.copy_out, &t.cpu}) *v /= std::max(1u, t.frames);
  for (double* v : {&t.there, &t.back}) *v /= std::max(1u, t.comparable);
  return t;
}

bool Bridge::run(ID3D11DeviceContext* ctx, const Frame11& f, const Look& look) {
  if (refused_ || !queue_) return false;
  if (lost_) return refuse("the GPU", NVSDK_NGX_Result_Fail);
  const double began = now_ms();
  D3D11_TEXTURE2D_DESC d;
  f.picture->GetDesc(&d);
  Eye& e = eye_[f.eye & 1];
  const bool floats = f.feed.as != Feed::bytes;
  auto over = d;
  if (floats) over.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  if (floats && (~d.BindFlags & (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS))) return refuse("a picture that shaders can't use", NVSDK_NGX_Result_FAIL_InvalidParameter);
  if (!converters(f.feed.as) || !share(color_, over, floats) || !share(result_, over, true) || !input(depth_, f.depth, true) || !input(motion_, f.motion) || !ensure(e, d.Width, d.Height, look)) return false;
  const int i = next_;
  auto& s = slot_[i];
  if (!wait(slot_[(i + ring - ahead) % ring].done)) return refuse("waiting for the GPU", NVSDK_NGX_Result_Fail);
  collect(i);

  // First the list, without telling anybody: if the call is refused here, nothing has been submitted and nobody waits for it.
  if (FAILED(s.allocator->Reset()) || FAILED(list_->Reset(s.allocator.Get(), nullptr))) return refuse("a list", NVSDK_NGX_Result_Fail);
  const auto change = [&](bool begin) {
    D3D12_RESOURCE_BARRIER b[4]{};
    int n = 0;
    for (auto* t : {&color_, &depth_, &motion_, &result_}) {
      const auto used = t == &result_ ? kWrite : kRead;
      b[n++].Transition = {t->t12.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, begin ? kRest : used, begin ? used : kRest};
    }
    list_->ResourceBarrier(4, b);
  };
  Frame<ID3D12Resource> n;
  n.color = color_.t12.Get(), n.output = result_.t12.Get(), n.depth = depth_.t12.Get(), n.motion = motion_.t12.Get();
  n.width = d.Width, n.height = d.Height, n.guide_width = f.guide_width, n.guide_height = f.guide_height;
  n.motion_x = f.motion_x, n.motion_y = f.motion_y, n.jitter_x = f.jitter_x, n.jitter_y = f.jitter_y;
  n.depth_inverted = f.depth_inverted, n.reset = f.reset || !e.ran || !f.feed.history;
  set_frame(e.params, n, look);
  list_->EndQuery(clocks_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(i * 2));
  change(true);
  const auto r = evaluate_(list_.Get(), e.handle, e.params.get(), nullptr);
  if (NVSDK_NGX_FAILED(r)) return list_->Close(), refuse("evaluate", r);
  change(false);
  list_->EndQuery(clocks_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(i * 2 + 1));
  list_->ResolveQueryData(clocks_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(i * 2), 2, stamps_.Get(), UINT64(i) * 2 * sizeof(UINT64));
  if (FAILED(list_->Close())) return refuse("the finished list", NVSDK_NGX_Result_Fail);

  ctx->Begin(s.span.Get()), ctx->End(s.at[0].Get());
  // Nobody waits for anything yet: what fails up to Signal costs only DLSS 5.
  bool ok = true;
  if (floats) ok = convert(f.feed.as == Feed::light ? to_light_.Get() : same_.Get(), f.picture, color_.t11.Get());
  else ctx->CopyResource(color_.t11.Get(), f.picture);
  if (f.feed.depth) {
    ctx->CopyResource(depth_.t11.Get(), f.depth);
  } else {
    ComPtr<ID3D11UnorderedAccessView> all;
    constexpr float far_away[4]{};  // the depth is reversed
    if (SUCCEEDED(d11_->CreateUnorderedAccessView(depth_.t11.Get(), nullptr, &all))) ctx->ClearUnorderedAccessViewFloat(all.Get(), far_away);
    else ok = false;
  }
  ctx->CopyResource(motion_.t11.Get(), f.motion);
  ctx->End(s.at[1].Get());
  if (!ok) return ctx->End(s.span.Get()), refuse("a change of format", NVSDK_NGX_Result_Fail);
#ifdef NEURAL_TEST
  if (!fences_) {
    if (!wait11()) return refuse("waiting for Direct3D 11", NVSDK_NGX_Result_Fail);
    s.done = submit(0);
    if (!wait(s.done)) return refuse("waiting for Direct3D 12", NVSDK_NGX_Result_Fail);
  } else
#endif
  {
    ctx_->Signal(in11_.Get(), ++in_), ctx_->Flush();
    s.done = submit(in_);
    ctx_->Wait(out11_.Get(), s.done);
  }
  ctx->End(s.at[2].Get());
  if (!floats) ctx->CopyResource(f.picture, result_.t11.Get());
  else if (!convert(f.feed.as == Feed::light ? to_code_.Get() : same_.Get(), result_.t11.Get(), f.picture)) ok = refuse("the way back", NVSDK_NGX_Result_Fail);
  ctx->End(s.at[3].Get()), ctx->End(s.span.Get());
  s.timed = true, s.cpu = now_ms() - began;
  next_ = (i + 1) % ring;
  e.ran = true;
  return ok;
}

}  // namespace aco::neural
