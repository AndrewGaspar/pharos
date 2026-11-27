#include "gi_consumer.h"
#include "core/hook.h"
#include "core/shaders.h"
#include "core/vtidx.h"
#include <d3d11_1.h>
#include <wrl/client.h>
#include <array>
#include <cstring>

namespace aco::rig::gi_consumer {
namespace {
using Microsoft::WRL::ComPtr;
using Context = ID3D11DeviceContext;
using CreatePS = HRESULT STDMETHODCALLTYPE(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
using Shader = void STDMETHODCALLTYPE(Context*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT);
using Views = void STDMETHODCALLTYPE(Context*, UINT, UINT, ID3D11ShaderResourceView* const*);
using Constants = void STDMETHODCALLTYPE(Context*, UINT, UINT, ID3D11Buffer* const*);
using Ranges = void STDMETHODCALLTYPE(ID3D11DeviceContext1*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*);
using Draw = void STDMETHODCALLTYPE(Context*, ID3D11Buffer*, UINT);

constexpr unsigned char optical_code[] = {
#include "gi_pages_shader.inc"
};
constexpr GUID replacement_id{0xfce5951b,0x582e,0x42d4,{0xa2,0xfa,0x0a,0xfe,0x4c,0xb0,0x2a,0x76}};

struct Signature {
  ShaderKind kind;
  size_t size;
  uint64_t low, high;
};
constexpr Signature vertex{ShaderKind::VS,2456,0x54e2e51b6cb8fc89ULL,0xcdce18806f211c4eULL};
constexpr Signature pixel{ShaderKind::PS,36332,0xe948a59a388e3249ULL,0x1dea79f025db26a8ULL};

bool matches(ID3D11DeviceChild* shader, const Signature& expected) {
  if (!shader || shader_hash(shader) != expected.low) return false;
  const ShaderInfo* info = shader_info(shader);
  if (!info || info->kind != expected.kind || info->bytecode.size() != expected.size) return false;
  const auto* bytes = info->bytecode.data();
  const uint64_t signature[]{expected.low,expected.high};
  return !std::memcmp(bytes,"DXBC",4) && !std::memcmp(bytes + 4,signature,sizeof(signature));
}

ComPtr<ID3D11PixelShader> replacement(ID3D11Device* device, ID3D11PixelShader* native) {
  ComPtr<ID3D11PixelShader> shader;
  UINT bytes = sizeof(ID3D11PixelShader*);
  if (SUCCEEDED(native->GetPrivateData(replacement_id,&bytes,shader.GetAddressOf()))) return shader;
  if (FAILED(orig<CreatePS>(device,vt::Device_CreatePixelShader)(device,optical_code,sizeof(optical_code),
                                                                  nullptr,&shader))) return {};
  // Native shader lifetime owns the cache, including across deferred lists and device replacement.
  if (FAILED(native->SetPrivateDataInterface(replacement_id,shader.Get()))) return {};
  return shader;
}

template<class T, size_t N> struct References {
  std::array<T*,N> p{};
  ~References() { for (auto* obj : p) if (obj) obj->Release(); }
};

bool same_device(ID3D11DeviceChild* child, ID3D11Device* device) {
  ComPtr<ID3D11Device> owner;
  if (child) child->GetDevice(&owner);
  return owner.Get() == device;
}

bool buffer(ID3D11Buffer* b, ID3D11Device* device, UINT bytes) {
  if (!same_device(b,device)) return false;
  D3D11_BUFFER_DESC d{}; b->GetDesc(&d);
  return d.ByteWidth == bytes && (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER);
}

// The retail e948 tile draw reads ordinary GI coefficients from four separate full native atlases.
// Replay can place either CB in a larger allocation; check the bound logical window in that case.
bool native_inputs(ID3D11DeviceContext1* ctx, ID3D11Device* device) {
  References<ID3D11Buffer,2> constants;
  UINT starts[2]{}, counts[2]{};
  ctx->PSGetConstantBuffers1(0,2,constants.p.data(),starts,counts);
  constexpr UINT native_bytes[]{8192,2048};
  for (unsigned i=0;i<2;++i) {
    auto* constant = constants.p[i];
    if (!same_device(constant,device)) return false;
    D3D11_BUFFER_DESC d{}; constant->GetDesc(&d);
    if (!(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) return false;
    const uint64_t start = uint64_t(starts[i])*16;
    const uint64_t bytes = uint64_t(counts[i])*16;
    if (start > d.ByteWidth || d.ByteWidth-start < native_bytes[i] || bytes < native_bytes[i]) return false;
  }
  References<ID3D11ShaderResourceView,4> views;
  References<ID3D11Resource,4> resources;
  ctx->PSGetShaderResources(35,4,views.p.data());
  for (unsigned i=0;i<4;++i) {
    const auto& view = views.p[i];
    if (!same_device(view,device)) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC v{}; view->GetDesc(&v);
    if (v.ViewDimension!=D3D11_SRV_DIMENSION_TEXTURE3D || v.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT ||
        v.Texture3D.MostDetailedMip!=0 || v.Texture3D.MipLevels!=1) return false;
    view->GetResource(&resources.p[i]);
    for (unsigned j=0;j<i;++j)
      if (resources.p[i]==resources.p[j]) return false;
    ComPtr<ID3D11Texture3D> texture;
    if (!resources.p[i] || FAILED(resources.p[i]->QueryInterface(IID_PPV_ARGS(&texture)))) return false;
    D3D11_TEXTURE3D_DESC d{}; texture->GetDesc(&d);
    constexpr UINT flags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    if (d.Width!=64 || d.Height!=64 || d.Depth!=330 || d.MipLevels!=1 ||
        d.Format!=v.Format || (d.BindFlags & flags)!=flags) return false;
  }
  return true;
}

bool volume(ID3D11ShaderResourceView* view, ID3D11Device* device, DXGI_FORMAT format, UINT& bank_width) {
  if (!same_device(view,device)) return false;
  D3D11_SHADER_RESOURCE_VIEW_DESC srv{}; view->GetDesc(&srv);
  if (srv.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE3D || srv.Format != format ||
      srv.Texture3D.MostDetailedMip || srv.Texture3D.MipLevels != 1) return false;
  ComPtr<ID3D11Resource> resource; view->GetResource(&resource);
  ComPtr<ID3D11Texture3D> texture;
  if (!resource || FAILED(resource.As(&texture))) return false;
  D3D11_TEXTURE3D_DESC d{}; texture->GetDesc(&d);
  if ((d.Width != 8 && d.Width != 16) || (bank_width && bank_width != d.Width)) return false;
  bank_width = d.Width;
  return d.Height == 8 && d.Depth == 1280 && d.MipLevels == 1 &&
         d.Format == format && (d.BindFlags & D3D11_BIND_SHADER_RESOURCE);
}

struct Bindings {
  Context* ctx;
  ID3D11DeviceContext1* extended;
  References<ID3D11ShaderResourceView,5> old_views;
  References<ID3D11Buffer,2> old_buffers;
  UINT start[2]{},size[2]{};

  Bindings(Context* context, ID3D11DeviceContext1* context1) : ctx(context),extended(context1) {
    ctx->PSGetShaderResources(119,5,old_views.p.data());
    extended->PSGetConstantBuffers1(12,2,old_buffers.p.data(),start,size);
  }
  ~Bindings() {
    orig<Views>(ctx,vt::Context_PSSetShaderResources)(ctx,119,5,old_views.p.data());
    for (unsigned i=0;i<2;++i) {
      auto* slot = &old_buffers.p[i];
      if (!*slot || (!start[i] && size[i] == D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT))
        orig<Constants>(ctx,vt::Context_PSSetConstantBuffers)(ctx,12+i,1,slot);
      else
        orig<Ranges>(extended,vt::Context1_PSSetConstantBuffers1)(extended,12+i,1,slot,start+i,size+i);
    }
  }
};
} // namespace

bool issue(Context* ctx, ID3D11Buffer* arguments, UINT offset, Source source) {
  if (!ctx || !arguments || !source || offset) return false;
  ComPtr<ID3D11PixelShader> native;
  ctx->PSGetShader(&native,nullptr,nullptr);
  if (!matches(native.Get(),pixel)) return false;
  ComPtr<ID3D11VertexShader> vs; ctx->VSGetShader(&vs,nullptr,nullptr);
  if (!matches(vs.Get(),vertex)) return false;
  // The verified shader declares zero class interfaces. Reject any instrumented class linkage.
  ComPtr<ID3D11PixelShader> check;
  References<ID3D11ClassInstance,D3D11_SHADER_MAX_INTERFACES> classes;
  UINT count=UINT(classes.p.size()); ctx->PSGetShader(&check,classes.p.data(),&count);
  if (count || check.Get()!=native.Get()) return false;
  ComPtr<ID3D11RenderTargetView> target; ctx->OMGetRenderTargets(1,&target,nullptr);
  if (!target) return false;
  D3D11_RENDER_TARGET_VIEW_DESC rt{}; target->GetDesc(&rt);
  if (rt.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT) return false;

  ComPtr<ID3D11DeviceContext1> extended;
  if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&extended)))) return false;
  ComPtr<ID3D11Device> device; ctx->GetDevice(&device);
  if (!native_inputs(extended.Get(),device.Get())) return false;
  References<ID3D11Buffer,2> cbs;
  References<ID3D11ShaderResourceView,5> srvs;
  if (!source(&cbs.p[0],&srvs.p[1],&srvs.p[0],&cbs.p[1])) return false;
  if (!buffer(cbs.p[0],device.Get(),8192) || !buffer(cbs.p[1],device.Get(),16)) return false;
  UINT bank_width=0;
  for (unsigned i=0;i<5;++i)
    if (!volume(srvs.p[i],device.Get(),i ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R32_UINT,bank_width)) return false;
  auto optical = replacement(device.Get(),native.Get());
  if (!optical) return false;

  Bindings restore(ctx,extended.Get());
  orig<Views>(ctx,vt::Context_PSSetShaderResources)(ctx,119,5,srvs.p.data());
  // D3D11 drops an SRV which aliases an active output. Retain the original draw in that case.
  References<ID3D11ShaderResourceView,5> bound;
  ctx->PSGetShaderResources(119,5,bound.p.data());
  if (bound.p!=srvs.p) return false;
  orig<Constants>(ctx,vt::Context_PSSetConstantBuffers)(ctx,12,2,cbs.p.data());
  auto set=orig<Shader>(ctx,vt::Context_PSSetShader);
  set(ctx,optical.Get(),nullptr,0);
  orig<Draw>(ctx,vt::Context_DrawInstancedIndirect)(ctx,arguments,offset);
  set(ctx,native.Get(),nullptr,0);
  return true;
}
}
